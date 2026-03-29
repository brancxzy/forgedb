# ──────────────────────────────────────────────────────────────────────────────
# ForgeDB — Makefile
# ──────────────────────────────────────────────────────────────────────────────

CC       = cc
CFLAGS   = -Wall -Wextra -std=c11 -g -O2 -Iinclude
LDFLAGS  =

# Try to link readline if available
READLINE := $(shell echo 'int main(){return 0;}' | $(CC) -x c - -lreadline -o /dev/null 2>/dev/null && echo yes || echo no)
ifeq ($(READLINE),yes)
  LDFLAGS += -lreadline
endif

# ─── Source files ─────────────────────────────────────────────────────────────

SRCS = src/main.c \
       src/common.c \
       src/storage/page.c \
       src/storage/buffer_pool.c \
       src/storage/btree.c \
       src/sql/lexer.c \
       src/sql/parser.c \
       src/catalog/catalog.c \
       src/tx/wal.c \
       src/executor/executor.c \
       src/repl/repl.c

OBJS = $(SRCS:.c=.o)

TEST_SRCS = tests/test_main.c \
            src/common.c \
            src/storage/page.c \
            src/storage/buffer_pool.c \
            src/storage/btree.c \
            src/sql/lexer.c \
            src/sql/parser.c \
            src/catalog/catalog.c \
            src/tx/wal.c \
            src/executor/executor.c

TEST_OBJS = $(TEST_SRCS:.c=.o)

# ─── Targets ─────────────────────────────────────────────────────────────────

.PHONY: all clean test

all: forgedb

forgedb: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

test: forgedb_test
	./forgedb_test

forgedb_test: $(TEST_OBJS)
	$(CC) $(CFLAGS) -o $@ $^ $(LDFLAGS)

# ─── Implicit rules ──────────────────────────────────────────────────────────

%.o: %.c
	$(CC) $(CFLAGS) -c -o $@ $<

# ─── Clean ────────────────────────────────────────────────────────────────────

clean:
	rm -f $(OBJS) $(TEST_OBJS) forgedb forgedb_test
	rm -rf test_db_* forgedb_data
