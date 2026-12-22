CC      = cc
SRC     = SourceCode
LDLIBS  = -lsqlite3
CFLAGS  = -Wall -Wextra -pthread -g -I$(SRC) -DDICT_FILE='"$(SRC)/words.txt"' $(SSL_CFLAGS)

# OpenSSL for encrypted connections. On macOS it comes from Homebrew
# (brew install openssl); elsewhere from the system (libssl-dev).
OPENSSL_PREFIX ?= $(shell brew --prefix openssl 2>/dev/null)
ifneq ($(OPENSSL_PREFIX),)
SSL_CFLAGS = -I$(OPENSSL_PREFIX)/include
SSL_LIBS   = -L$(OPENSSL_PREFIX)/lib
endif
SSL_LIBS  += -lssl -lcrypto

COMMON  = $(SRC)/text_buffer.c $(SRC)/editoperation.c $(SRC)/diff.c $(SRC)/ot.c \
          $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/tls.c
HEADERS = $(wildcard $(SRC)/*.h)

.PHONY: all clean tsan asan test test-build test-tsan test-asan

all: server client editor

SERVER_SRC = $(SRC)/server.c $(SRC)/commands.c $(SRC)/clients.c $(SRC)/documents.c $(SRC)/access.c $(SRC)/edits.c \
             $(SRC)/users.c $(SRC)/versions.c $(SRC)/undo.c $(SRC)/dictionary.c $(SRC)/storage.c

server: $(COMMON) $(SERVER_SRC) build/password.o $(HEADERS)
	$(CC) $(CFLAGS) $(COMMON) $(SERVER_SRC) build/password.o -o $@ $(LDLIBS) $(SSL_LIBS)

# Password hashing is slow on purpose, but should cost the server no more than
# it costs someone guessing: optimise it, also in debug and sanitizer builds.
build/password.o: $(SRC)/password.c $(SRC)/password.h
	mkdir -p build
	$(CC) -Wall -Wextra -O2 -c $(SRC)/password.c -o $@

client: $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/tls.c $(SRC)/client.c $(HEADERS)
	$(CC) $(CFLAGS) $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/tls.c $(SRC)/client.c -o $@ $(SSL_LIBS)

EDITOR_SRC = $(SRC)/editor.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c $(SRC)/network.c $(SRC)/tls.c

editor: $(EDITOR_SRC) build/password.o $(HEADERS)
	$(CC) $(CFLAGS) $(EDITOR_SRC) build/password.o -o $@ -lncurses $(SSL_LIBS)

# Tests (see tests/run_tests.py). Unit tests and helpers go in build/tests.
TEST_BIN = build/tests
TEST_PROGRAMS = $(TEST_BIN)/test_diff $(TEST_BIN)/test_password $(TEST_BIN)/test_ot $(TEST_BIN)/test_doc_sync $(TEST_BIN)/sync_bot

test-build: all $(TEST_PROGRAMS)

$(TEST_BIN):
	mkdir -p $@

$(TEST_BIN)/test_diff: tests/unit/test_diff.c $(SRC)/diff.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/unit/test_diff.c $(SRC)/diff.c -o $@

$(TEST_BIN)/test_password: tests/unit/test_password.c $(SRC)/password.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/unit/test_password.c $(SRC)/password.c -o $@

$(TEST_BIN)/test_ot: tests/unit/test_ot.c $(SRC)/ot.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/unit/test_ot.c $(SRC)/ot.c -o $@

$(TEST_BIN)/test_doc_sync: tests/unit/test_doc_sync.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/unit/test_doc_sync.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c -o $@

$(TEST_BIN)/sync_bot: tests/helpers/sync_bot.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c $(SRC)/network.c $(SRC)/tls.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/helpers/sync_bot.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c $(SRC)/network.c $(SRC)/tls.c -o $@ $(SSL_LIBS)

test: test-build
	python3 tests/run_tests.py

# The same tests on ThreadSanitizer / AddressSanitizer builds (rebuilds everything).
test-tsan: CFLAGS += -fsanitize=thread
test-tsan: clean test

test-asan: CFLAGS += -fsanitize=address,undefined
test-asan: clean test

# Debug builds: ThreadSanitizer (data races) and AddressSanitizer (memory bugs)
tsan: CFLAGS += -fsanitize=thread
tsan: clean all

asan: CFLAGS += -fsanitize=address,undefined
asan: clean all

clean:
	rm -rf server client editor *.dSYM build
