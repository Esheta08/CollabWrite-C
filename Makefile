CC      = cc
SRC     = SourceCode
CFLAGS  = -Wall -Wextra -pthread -g -I$(SRC) -DDICT_FILE='"$(SRC)/words.txt"'

COMMON  = $(SRC)/text_buffer.c $(SRC)/editoperation.c $(SRC)/version.c \
          $(SRC)/trie_suggest.c $(SRC)/network.c
HEADERS = $(wildcard $(SRC)/*.h)

.PHONY: all clean tsan asan

all: server client

server: $(COMMON) $(SRC)/server.c $(HEADERS)
	$(CC) $(CFLAGS) $(COMMON) $(SRC)/server.c -o $@

client: $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/client.c $(HEADERS)
	$(CC) $(CFLAGS) $(SRC)/trie_suggest.c $(SRC)/network.c $(SRC)/client.c -o $@

# Debug builds: ThreadSanitizer (data races) and AddressSanitizer (memory bugs)
tsan: CFLAGS += -fsanitize=thread
tsan: clean all

asan: CFLAGS += -fsanitize=address,undefined
asan: clean all

clean:
	rm -rf server client *.dSYM
