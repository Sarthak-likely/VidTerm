/* Exercise the agent state machine and engine discovery without a TTY. */
#define main vidterm_main
#include "../vidterm.c"
#undef main
#include <assert.h>

static void test_bundled_engine(const char *arg0) {
    char cwd[PATH_MAX], root[PATH_MAX], engine[PATH_MAX];
    assert(getcwd(cwd, sizeof cwd));
    vt_init(arg0);
    assert(vt_dir[0]);
    path_dir(vt_dir, root, sizeof root);
    path_join(engine, sizeof engine, root, "dependencies/vidterminal/vidterminal.py");
    assert(unsetenv("VIDTERMINAL") == 0);
    assert(chdir(vt_dir) == 0);
    vt_locate(root);
    assert(vt_ok && !strcmp(VT, engine));

    char *argv[8], *args[] = { "check", "../storyboard.film", NULL };
    assert(vt_argv(argv, ARRAY_LEN(argv), args) == 4);
    assert(!strcmp(argv[0], "python3") && !strcmp(argv[1], engine));
    assert(chdir(cwd) == 0);
}

static unsigned effort_mask(const char *json) {
    JV model;
    assert(j_load(&model, json));
    unsigned mask = ai_effort_mask(&model);
    j_free(&model);
    return mask;
}

static void test_effort(void) {
    AiProv provider = { .id = "arena" };
    AiModel model = { .effort_mask = effort_mask(
        "{\"reasoning\":false,\"variants\":{\"low\":{\"disabled\":true}}}") };
    SB body = { 0 };
    ai_set_effort(&model, "low");
    ai_append_effort(&body, &provider, &model);
    assert(model.effort == AI_EFF_DEFAULT && !body.n);
    assert(!effort_mask("{\"reasoning\":true}"));
    assert(effort_mask("{\"reasoning\":true,\"variants\":{\"low\":{},\"high\":{\"disabled\":true}}}") ==
           (1u << AI_EFF_LOW));

    model.effort_mask = effort_mask(
        "{\"capabilities\":{\"reasoning\":{\"supported\":true,\"toggle\":true,\"effort\":[\"low\",\"high\"]}},"
        "\"variants\":[{\"id\":\"high\",\"disabled\":true}]}");
    assert(model.effort_mask == ((1u << AI_EFF_LOW) | (1u << AI_EFF_NONE)));
    ai_set_effort(&model, "low");
    ai_append_effort(&body, &provider, &model);
    assert(!strcmp(sb_str(&body), ",\"reasoning_effort\":\"low\""));
    sb_clear(&body);
    ai_set_effort(&model, "none");
    ai_append_effort(&body, &provider, &model);
    assert(!strcmp(sb_str(&body), ",\"reasoning_effort\":\"none\""));
    sb_free(&body);
}

static void start_request(void) {
    assert(AG.state == AG_IDLE);
    ag_hist("{\"role\":\"user\",\"content\":\"Test request\"}");
    ag_begin_stream();
}

/* Keep the transport open until the agent ends it. The test controls the clock
 * passed to agent_tick so there's no need to wait for the real deadline. */
static void hold_connection(void) {
    Job *j = &JOBS[JOB_AI];
    assert(!j->active);
    job_reset(j);
    j->on_out_line = agent_sse_line;
    j->on_done = agent_on_done;
    char *argv[] = { "sleep", "15", NULL };
    assert(job_spawn(j, argv, NULL, NULL));
}

static void reap_connection(void) {
    double stop = now_ms() + 2000;
    while (JOBS[JOB_AI].active && now_ms() < stop) {
        jobs_poll();
        if (JOBS[JOB_AI].active) poll(NULL, 0, 1);
    }
    assert(!JOBS[JOB_AI].active && AG.state == AG_IDLE && !g_agent_busy);
}

static void test_open_connection(void) {
    start_request();
    hold_connection();
    assert(!strcmp(ag_status_label(AG.t0), "waiting for provider"));
    agent_sse_line(NULL, "data: {\"choices\":[{\"delta\":{\"reasoning_text\":\"Checking\"}}]}");
    assert(!strcmp(ag_status_label(AG.last_progress), "receiving reasoning"));
    assert(!strcmp(ag_status_label(AG.last_progress + 5000), "waiting for output"));
    agent_sse_line(NULL, "data: {\"choices\":[{\"delta\":{\"content\":\"OK\"},\"finish_reason\":\"stop\"}]}");
    agent_tick(AG.finish_at);
    assert(!AG.closing_stream);  /* give the provider time to send usage */
    agent_sse_line(NULL, "data: {\"choices\":[],\"usage\":{\"completion_tokens\":1}}");
    agent_sse_line(NULL, "data: [DONE]\r");
    agent_tick(AG.finish_at);
    assert(AG.closing_stream);
    reap_connection();
    assert(AG.nhist == 2 && AG.ctok == 1 && !strcmp(AG.msg[AG.nmsg - 1].text, "OK"));

    start_request();
    hold_connection();
    agent_sse_line(NULL, "data: {\"choices\":[{\"delta\":{\"content\":\"Still OK\"},\"finish_reason\":\"stop\"}]}");
    agent_tick(AG.finish_at + AG_FINISH_GRACE_MS);
    assert(AG.closing_stream);
    reap_connection();
    assert(AG.nhist == 4 && !strcmp(AG.msg[AG.nmsg - 1].text, "Still OK"));
}

static void test_timeout_and_cancel(void) {
    int history = AG.nhist;
    start_request();
    hold_connection();
    double last_progress = AG.last_progress;
    agent_sse_line(NULL, ": heartbeat");
    agent_sse_line(NULL, "data: {\"choices\":[{\"delta\":{\"role\":\"assistant\",\"content\":\"\"}}]}");
    assert(AG.last_progress == last_progress);
    assert(write_private_tmp(AG.body, sizeof AG.body, "{}", 2));
    char path[PATH_MAX];
    scopy(path, sizeof path, AG.body);
    agent_tick(last_progress + AG_IDLE_SECONDS * 1000.0);
    assert(AG.closing_stream);
    reap_connection();
    assert(!AG.body[0] && access(path, F_OK) != 0);
    assert(AG.nhist == history && strstr(AG.msg[AG.nmsg - 1].text, "No model output"));

    start_request();
    hold_connection();
    agent_stop();
    reap_connection();
    assert(AG.nhist == history && !strcmp(AG.msg[AG.nmsg - 1].text, "Stopped"));
}

static void test_incomplete_tools(void) {
    int history = AG.nhist;
    for (int i = 0; i < 2; i++) {
        start_request();
        agent_sse_line(NULL, "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_1\","
                             "\"function\":{\"name\":\"replace_document\",\"arguments\":\"{\\\"text\\\":\"}}]}}]}");
        assert(AG.ntc == 1);
        if (i) agent_sse_line(NULL, "data: [DONE]");
        Job eof = { .ok = 1 };
        agent_on_done(&eof);
        assert(AG.state == AG_IDLE && AG.ntc == 0 && AG.nhist == history);
        assert(strstr(AG.msg[AG.nmsg - 1].text, i ? "incomplete tool call" : "disconnected"));
    }
}

int main(int argc, char **argv) {
    (void)argc;
    test_bundled_engine(argv[0]);
    test_effort();
    test_open_connection();
    test_timeout_and_cancel();
    test_incomplete_tools();
    job_reset(&JOBS[JOB_AI]);
    agent_shutdown();
    puts("Agent tests passed");
    return 0;
}
