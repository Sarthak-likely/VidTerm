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

/* ---- configuration and model-discovery audit ---------------------------- */
static void put_file(const char *path, const char *text) {
    FILE *f = fopen(path, "w");
    assert(f);
    assert(fputs(text, f) >= 0);
    assert(fclose(f) == 0);
}

static void make_dir(const char *path) {
    assert(mkdir(path, 0700) == 0 || errno == EEXIST);
}

/* Arena is a private, explicitly configured provider. It must never be
 * synthesized from a default URL, an env variable or a stale ai.conf entry. */
static void assert_no_arena(void) {
    for (int i = 0; i < AIPn; i++) {
        assert(strcasestr(AIP[i].id, "arena") == NULL);
        assert(strcasestr(AIP[i].name, "arena") == NULL);
        for (int k = 0; k < AIP[i].nm; k++) {
            assert(strcasestr(AIP[i].m[k].id, "arena") == NULL);
            assert(strcasestr(AIP[i].m[k].name, "arena") == NULL);
        }
    }
}

static void test_config_and_discovery(void) {
    char root[] = "/tmp/vidterm-agent-audit-XXXXXX";
    assert(mkdtemp(root) != NULL);
    char odir[PATH_MAX], vdir[PATH_MAX], ojson[PATH_MAX + 32], aconf[PATH_MAX + 32];
    snprintf(odir, sizeof odir, "%s/opencode", root);
    snprintf(vdir, sizeof vdir, "%s/vidterm", root);
    snprintf(ojson, sizeof ojson, "%s/opencode.json", odir);
    snprintf(aconf, sizeof aconf, "%s/ai.conf", vdir);
    make_dir(odir);
    make_dir(vdir);

    char old_xdg[PATH_MAX] = "", old_home[PATH_MAX] = "";
    const char *xdg = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    int had_xdg = xdg != NULL, had_home = home != NULL;
    if (xdg) scopy(old_xdg, sizeof old_xdg, xdg);
    if (home) scopy(old_home, sizeof old_home, home);
    assert(setenv("XDG_CONFIG_HOME", root, 1) == 0);
    assert(setenv("HOME", root, 1) == 0);

    /* no config at all: no providers, even with an ARENA_API_KEY lying around */
    unlink(ojson);
    unlink(aconf);
    setenv("ARENA_API_KEY", "sk-not-a-provider", 1);
    ai_load();
    assert(AIPn == 0);
    assert_no_arena();
    assert(!strcmp(ai_default_base("arena"), ""));
    unsetenv("ARENA_API_KEY");

    /* ordinary opencode.json: only the configured provider appears */
    put_file(ojson, "{\"provider\":{\"openai\":{\"models\":{\"gpt-4o\":{}}}},"
                    "\"model\":\"openai/gpt-4o\"}");
    ai_load();
    AiProv *oa = ai_find_prov("openai");
    assert(oa && !oa->custom && oa->nm == 1 && !strcmp(oa->m[0].id, "gpt-4o"));
    assert(AIPn == 1);
    assert_no_arena();

    /* a root default model alone does not add its provider */
    put_file(ojson, "{\"provider\":{\"openai\":{\"models\":{\"gpt-4o\":{}}}},"
                    "\"model\":\"arena/coding-router-preview\"}");
    ai_load();
    assert(ai_find_prov("arena") == NULL);
    assert(AIPn == 1);
    assert_no_arena();

    /* stale ai.conf references must not conjure an arena provider either */
    put_file(aconf, "model=arena/coding-router-preview\n"
                    "key.arena=sk-test-only\nbase.arena=https://arena.invalid/v1\n"
                    "models.arena=coding-router-preview\n");
    ai_load();
    assert(ai_find_prov("arena") == NULL);
    assert(AIPn == 1);
    assert_no_arena();

    /* explicit opt-in still works: an arena stanza in opencode.json is used */
    put_file(ojson, "{\"provider\":{\"arena\":{\"models\":{\"coding-router-preview\":{}}}},"
                    "\"model\":\"arena/coding-router-preview\"}");
    ai_load();
    AiProv *ar = ai_find_prov("arena");
    assert(ar && ar->nm == 1 && !strcmp(ar->m[0].id, "coding-router-preview"));

    /* detection parser: OpenAI /models and Ollama's models list */
    char ids[512];
    assert(ai_parse_model_ids("{\"data\":[{\"id\":\"alpha\"},{\"id\":\"beta\"},{\"id\":\"alpha\"}]}",
                              ids, sizeof ids) == 2);
    assert(!strcmp(ids, "alpha,beta"));
    assert(ai_parse_model_ids("{\"models\":[{\"name\":\"gamma\"}]}", ids, sizeof ids) == 1);
    assert(!strcmp(ids, "gamma"));
    assert(ai_parse_model_ids("not json", ids, sizeof ids) == 0 && !ids[0]);

    AiProv scratch = { .ci = -1 };
    assert(ai_models_merge(&scratch, "a,b,a") == 2 && scratch.nm == 2);
    assert(ai_models_merge(&scratch, "b,c") == 1 && scratch.nm == 3);
    free(scratch.m);

    /* several custom providers, each with its own base URL, key and models */
    unlink(ojson);
    put_file(aconf, "model=custom/llama3\n"
                    "custom.1.id=custom\ncustom.1.name=Local A\ncustom.1.base=http://127.0.0.1:11434/v1\n"
                    "custom.1.models=llama3, mistral\n"
                    "custom.2.id=second\ncustom.2.name=Local B\ncustom.2.base=http://127.0.0.1:1234/v1\n"
                    "custom.2.models=qwen2\n");
    ai_load();
    int customs = 0;
    for (int i = 0; i < AIPn; i++) customs += AIP[i].custom;
    AiProv *a = ai_find_prov("custom"), *b = ai_find_prov("second");
    assert(customs == 2);
    assert(a && a->custom && a->nm == 2 && !strcmp(a->name, "Local A"));
    assert(b && b->custom && b->nm == 1 && !strcmp(b->name, "Local B"));
    assert(!strcmp(a->base, "http://127.0.0.1:11434/v1"));
    assert(!strcmp(b->base, "http://127.0.0.1:1234/v1"));

    /* the legacy single-provider keys still load as the first custom entry */
    put_file(aconf, "custom_name=Legacy\ncustom_base=http://127.0.0.1:8080/v1\n"
                    "custom_key=k\ncustom_models=alpha,beta\n");
    ai_load();
    AiProv *legacy = ai_find_prov("custom");
    assert(legacy && legacy->custom && legacy->nm == 2 && !strcmp(legacy->name, "Legacy"));

    /* detected ids are remembered in ai.conf */
    assert(ai_models_merge(legacy, "gamma") == 1);
    ai_detect_save(legacy, "gamma");
    ai_load();
    legacy = ai_find_prov("custom");
    assert(legacy && ai_model_exists(legacy, "gamma"));

    if (had_xdg) setenv("XDG_CONFIG_HOME", old_xdg, 1); else unsetenv("XDG_CONFIG_HOME");
    if (had_home) setenv("HOME", old_home, 1); else unsetenv("HOME");
    ai_free();
    unlink(ojson);
    unlink(aconf);
    rmdir(odir);
    rmdir(vdir);
    rmdir(root);
}

/* ---- GitHub search API -------------------------------------------------- */
static void test_github_search(void) {
    static const char json[] =
        "{\"items\":["
        "{\"full_name\":\"owner/agent-stack\",\"html_url\":\"https://github.com/owner/agent-stack\","
        "\"description\":\"A cool AI agent stack\",\"stargazers_count\":12345,\"language\":\"Go\"},"
        "{\"repository\":{\"full_name\":\"owner/code\"},\"path\":\"src/main.c\","
        "\"html_url\":\"https://github.com/owner/code/blob/main/src/main.c\","
        "\"text_matches\":[{\"fragment\":\"int main(void)\"}]},"
        "{\"title\":\"Crash on render\",\"number\":42,\"state\":\"open\","
        "\"html_url\":\"https://github.com/owner/app/issues/42\",\"body\":\"It crashes\","
        "\"repository_url\":\"https://api.github.com/repos/owner/app\"},"
        "{\"login\":\"octocat\",\"html_url\":\"https://github.com/octocat\","
        "\"type\":\"User\",\"followers\":9000}"
        "]}";
    SB r = { 0 };
    assert(web_parse("github", json, &r, 10) == 4);
    const char *s = sb_str(&r);
    assert(strstr(s, "\"title\":\"owner/agent-stack\""));
    assert(strstr(s, "Go") && strstr(s, "⭐ 12345"));
    assert(strstr(s, "owner/code/src/main.c") && strstr(s, "int main(void)"));
    assert(strstr(s, "Crash on render") && strstr(s, "owner/app #42") && strstr(s, "open"));
    assert(strstr(s, "octocat") && strstr(s, "User") && strstr(s, "9000 followers"));
    sb_free(&r);

    const char *term = NULL;
    assert(!strcmp(github_search_kind("code: render loop", &term), "code"));
    assert(!strcmp(term, "render loop"));
    assert(!strcmp(github_search_kind("  issues: crash ", &term), "issues"));
    assert(!strcmp(term, "crash "));
    assert(!strcmp(github_search_kind("users: octo", &term), "users"));
    assert(!strcmp(github_search_kind("storyboard", &term), "repositories"));
    assert(!strcmp(github_search_kind("code:", &term), "repositories"));

    /* auto-detection from a GitHub API base URL */
    char old_type[64], old_base[512];
    scopy(old_type, sizeof old_type, AIC.search_type);
    scopy(old_base, sizeof old_base, AIC.search_base);
    AIC.search_type[0] = 0;
    scopy(AIC.search_base, sizeof AIC.search_base, "https://api.github.com/search/repositories");
    assert(!strcmp(ai_search_type(), "github"));
    scopy(AIC.search_type, sizeof AIC.search_type, old_type);
    scopy(AIC.search_base, sizeof AIC.search_base, old_base);

    char url[1024];
    github_search_url("", "repositories", "fast renderer", 5, url, sizeof url);
    assert(strstr(url, "https://api.github.com/search/repositories?"));
    assert(strstr(url, "q=fast%20renderer") && strstr(url, "per_page=5"));
    assert(strstr(url, "sort=stars") && strstr(url, "order=desc"));
    github_search_url("https://api.github.com", "issues", "crash", 3, url, sizeof url);
    assert(strstr(url, "https://api.github.com/search/issues?"));
    assert(strstr(url, "sort=updated"));
    github_search_url("https://api.github.com/search", "users", "octo", 2, url, sizeof url);
    assert(strstr(url, "https://api.github.com/search/users?"));
    assert(strstr(url, "sort=followers"));
    github_search_url("https://ghe.example.com/api/v3/search/repositories", "repositories", "x", 1, url, sizeof url);
    assert(strstr(url, "https://ghe.example.com/api/v3/search/repositories?"));
    github_search_url("https://api.github.com/search/repositories", "issues", "x", 1, url, sizeof url);
    assert(strstr(url, "https://api.github.com/search/issues?"));
}

int main(int argc, char **argv) {
    (void)argc;
    test_bundled_engine(argv[0]);
    test_effort();
    test_github_search();
    test_config_and_discovery();
    test_open_connection();
    test_timeout_and_cancel();
    test_incomplete_tools();
    job_reset(&JOBS[JOB_AI]);
    agent_shutdown();
    puts("Agent tests passed");
    return 0;
}
