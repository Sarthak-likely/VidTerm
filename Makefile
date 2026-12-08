CFLAGS ?= -O2 -Wall -Wextra
CC ?= $(shell command -v gcc || command -v tcc)
ZIG ?= zig
NCURSESPP = dependencies/ncursespp/ncursespp.h
MACOS_ARM64 = outputs/macos-arm64/vidterm

all: vidterm

vidterm: vidterm.c $(NCURSESPP)
	$(CC) -std=gnu11 $(CFLAGS) $(LDFLAGS) -o $@ $< -lm

macos-arm64: $(MACOS_ARM64)

$(MACOS_ARM64): vidterm.c $(NCURSESPP) Makefile
	mkdir -p $(@D)
	$(ZIG) cc -target aarch64-macos.26.0 -std=gnu11 $(CFLAGS) $(LDFLAGS) -o $@ $< -lm

install: vidterm
	./install.sh --no-build

uninstall:
	./install.sh --uninstall

test: tests/agent_test
	./tests/agent_test

tests/agent_test: tests/agent_test.c vidterm.c $(NCURSESPP)
	$(CC) -std=gnu11 $(CFLAGS) $(LDFLAGS) -o $@ $< -lm

# AddressSanitizer + UBSan build for debugging
asan: vidterm.c $(NCURSESPP)
	gcc -std=gnu11 -O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer -Wall -Wextra -o vidterm_asan $< -lm

# the code must also build with tcc
tcc: vidterm.c $(NCURSESPP)
	tcc -std=gnu11 -O2 -Wall -o vidterm_tcc $< -lm

clean:
	rm -f vidterm vidterm_asan vidterm_tcc tests/agent_test $(MACOS_ARM64)

.PHONY: all macos-arm64 install uninstall test asan tcc clean
