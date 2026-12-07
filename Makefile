CFLAGS ?= -O2 -Wall -Wextra
CC ?= $(shell command -v gcc || command -v tcc)

all: vidterm

vidterm: vidterm.c ncursespp.h
	$(CC) -std=gnu11 $(CFLAGS) $(LDFLAGS) -o $@ $< -lm

test: tests/agent_test
	./tests/agent_test

tests/agent_test: tests/agent_test.c vidterm.c ncursespp.h
	$(CC) -std=gnu11 $(CFLAGS) $(LDFLAGS) -o $@ $< -lm

# AddressSanitizer + UBSan build for debugging
asan: vidterm.c ncursespp.h
	gcc -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -o vidterm_asan $< -lm

# the code must also build with tcc
tcc: vidterm.c ncursespp.h
	tcc -std=gnu11 -O2 -Wall -o vidterm_tcc $< -lm

clean:
	rm -f vidterm vidterm_asan vidterm_tcc tests/agent_test

.PHONY: all test asan tcc clean
