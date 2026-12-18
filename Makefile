CC      = cc
SRC     = SourceCode
LDLIBS  = -lsqlite3
CFLAGS  = -Wall -Wextra -pthread -g -I$(SRC) -DDICT_FILE='"$(SRC)/words.txt"'

COMMON  = $(SRC)/text_buffer.c $(SRC)/editoperation.c $(SRC)/diff.c $(SRC)/ot.c \
          $(SRC)/trie_suggest.c $(SRC)/network.c
HEADERS = $(wildcard $(SRC)/*.h)

.PHONY: all clean tsan asan test test-build test-tsan test-asan

all: server client editor

server: $(COMMON) $(SRC)/storage.c $(SRC)/server.c $(HEADERS)
	$(CC) $(CFLAGS) $(COMMON) $(SRC)/storage.c $(SRC)/server.c -o $@ $(LDLIBS)

client: $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/client.c $(HEADERS)
	$(CC) $(CFLAGS) $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/client.c -o $@

EDITOR_SRC = $(SRC)/editor.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c $(SRC)/network.c

editor: $(EDITOR_SRC) $(HEADERS)
	$(CC) $(CFLAGS) $(EDITOR_SRC) -o $@ -lncurses

# Tests (see tests/run_tests.py). Unit tests and helpers go in build/tests.
TEST_BIN = build/tests
TEST_PROGRAMS = $(TEST_BIN)/test_diff $(TEST_BIN)/test_ot $(TEST_BIN)/test_doc_sync $(TEST_BIN)/sync_bot

test-build: all $(TEST_PROGRAMS)

$(TEST_BIN):
	mkdir -p $@

$(TEST_BIN)/test_diff: tests/unit/test_diff.c $(SRC)/diff.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/unit/test_diff.c $(SRC)/diff.c -o $@

$(TEST_BIN)/test_ot: tests/unit/test_ot.c $(SRC)/ot.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/unit/test_ot.c $(SRC)/ot.c -o $@

$(TEST_BIN)/test_doc_sync: tests/unit/test_doc_sync.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/unit/test_doc_sync.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c -o $@

$(TEST_BIN)/sync_bot: tests/helpers/sync_bot.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c $(SRC)/network.c $(HEADERS) | $(TEST_BIN)
	$(CC) $(CFLAGS) tests/helpers/sync_bot.c $(SRC)/doc_sync.c $(SRC)/ot.c $(SRC)/diff.c $(SRC)/network.c -o $@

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
