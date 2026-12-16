CC      = cc
SRC     = SourceCode
LDLIBS  = -lsqlite3
CFLAGS  = -Wall -Wextra -pthread -g -I$(SRC) -DDICT_FILE='"$(SRC)/words.txt"'

COMMON  = $(SRC)/text_buffer.c $(SRC)/editoperation.c $(SRC)/diff.c $(SRC)/ot.c \
          $(SRC)/trie_suggest.c $(SRC)/network.c
HEADERS = $(wildcard $(SRC)/*.h)

.PHONY: all clean tsan asan

all: server client

server: $(COMMON) $(SRC)/storage.c $(SRC)/server.c $(HEADERS)
	$(CC) $(CFLAGS) $(COMMON) $(SRC)/storage.c $(SRC)/server.c -o $@ $(LDLIBS)

client: $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/client.c $(HEADERS)
	$(CC) $(CFLAGS) $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/client.c -o $@

# Debug builds: ThreadSanitizer (data races) and AddressSanitizer (memory bugs)
tsan: CFLAGS += -fsanitize=thread
tsan: clean all

asan: CFLAGS += -fsanitize=address,undefined
asan: clean all

clean:
	rm -rf server client *.dSYM
