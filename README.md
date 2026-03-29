# ForgeDB

A lightweight relational database engine built from scratch in C.

ForgeDB implements the core components of a real database — B+ tree storage, a SQL parser, buffer pool management, write-ahead logging, and ACID transaction support — all in ~4,000 lines of C with zero external dependencies (beyond libc and optional readline).

## Features

- **B+ Tree Storage Engine** — Slotted-page leaf nodes with sorted keys, internal routing nodes, automatic page splits, and leaf chaining for range scans
- **SQL Parser** — Hand-written recursive descent parser supporting `CREATE TABLE`, `DROP TABLE`, `INSERT`, `SELECT`, `UPDATE`, `DELETE`, `BEGIN`, `COMMIT`, `ROLLBACK`
- **Query Executor** — Expression evaluation, `WHERE` filtering, `ORDER BY` (ASC/DESC), `LIMIT`, `DISTINCT`, column projection, `LIKE` pattern matching
- **Buffer Pool** — LRU/clock page cache with pin/unpin semantics, shared across all tables
- **Write-Ahead Log (WAL)** — Redo logging with force-before-commit protocol for crash recovery
- **Transaction Manager** — `BEGIN`/`COMMIT`/`ROLLBACK` with transaction tracking
- **Catalog** — Persistent schema storage with table metadata, column definitions, and auto-increment counters
- **Interactive REPL** — Readline-enabled prompt with meta-commands (`\tables`, `\schema`, `\help`)

## Data Types

| Type      | Storage    | Description              |
|-----------|------------|--------------------------|
| `INTEGER` | 8 bytes    | 64-bit signed integer    |
| `FLOAT`   | 8 bytes    | IEEE 754 double          |
| `TEXT`    | variable   | Up to 255 bytes          |
| `BOOLEAN` | 8 bytes    | `TRUE` / `FALSE`         |

## Architecture

```
┌──────────────────────────────────────────────────┐
│                    REPL                           │
│            (readline, meta-commands)              │
├──────────────────────────────────────────────────┤
│               SQL Front End                       │
│          Lexer → Parser → AST                     │
├──────────────────────────────────────────────────┤
│                  Executor                         │
│    (expression eval, WHERE, ORDER BY, LIMIT)      │
├──────────────────────────────────────────────────┤
│        Catalog          │   Transaction Manager   │
│   (schema, metadata)    │    (BEGIN/COMMIT/WAL)    │
├──────────────────────────────────────────────────┤
│                 Buffer Pool                       │
│          (LRU cache, pin/unpin)                    │
├──────────────────────────────────────────────────┤
│          Page Manager + B+ Tree                   │
│    (slotted pages, splits, range scans)           │
├──────────────────────────────────────────────────┤
│                  Disk (*.tbl files)                │
└──────────────────────────────────────────────────┘
```

## Build

Requires a C11 compiler (GCC, Clang). Readline is optional but recommended for the interactive REPL.

```bash
make          # Build forgedb binary
make test     # Build and run test suite
make clean    # Remove build artifacts
```

## Usage

```bash
./forgedb                    # Start REPL with default data directory (./forgedb_data)
./forgedb /path/to/dbdir     # Use a custom data directory
```

### REPL Example

```sql
forgedb> CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER);
Table 'users' created.

forgedb> INSERT INTO users VALUES (1, 'Alice', 30);
INSERT 1

forgedb> INSERT INTO users VALUES (2, 'Bob', 25);
INSERT 1

forgedb> INSERT INTO users VALUES (3, 'Charlie', 35);
INSERT 1

forgedb> SELECT * FROM users;
id | name    | age
---+---------+----
1  | Alice   | 30
2  | Bob     | 25
3  | Charlie | 35
(3 rows)

forgedb> SELECT * FROM users WHERE age > 28 ORDER BY age DESC;
id | name    | age
---+---------+----
3  | Charlie | 35
1  | Alice   | 30
(2 rows)

forgedb> UPDATE users SET age = 26 WHERE name = 'Bob';
UPDATE 1

forgedb> DELETE FROM users WHERE id = 3;
DELETE 1

forgedb> SELECT * FROM users;
id | name  | age
---+-------+----
1  | Alice | 30
2  | Bob   | 26
(2 rows)

forgedb> \tables
  users

forgedb> \schema users
Table: users
  id       INTEGER  PRIMARY KEY
  name     TEXT     NOT NULL
  age      INTEGER

forgedb> DROP TABLE users;
Table 'users' dropped.
```

### Meta-Commands

| Command            | Description                    |
|--------------------|--------------------------------|
| `\help`            | Show available commands        |
| `\tables`          | List all tables                |
| `\schema <table>`  | Show column definitions        |
| `\quit`            | Exit the REPL                  |

## SQL Reference

### DDL

```sql
CREATE TABLE name (
    col1 TYPE [PRIMARY KEY] [NOT NULL],
    col2 TYPE,
    ...
);

DROP TABLE name;
```

### DML

```sql
INSERT INTO table VALUES (val1, val2, ...);

SELECT [DISTINCT] * | col1, col2, ...
  FROM table
  [WHERE condition]
  [ORDER BY col [ASC|DESC]]
  [LIMIT n];

UPDATE table SET col1 = val1, col2 = val2
  [WHERE condition];

DELETE FROM table [WHERE condition];
```

### Transactions

```sql
BEGIN;
-- ... statements ...
COMMIT;
-- or
ROLLBACK;
```

### Expressions

- **Comparison:** `=`, `!=`, `<`, `>`, `<=`, `>=`
- **Logical:** `AND`, `OR`, `NOT`
- **Arithmetic:** `+`, `-`, `*`, `/`
- **Pattern:** `LIKE` (supports `%` wildcards)
- **Null checks:** `IS NULL`, `IS NOT NULL`

## On-Disk Format

- **Page size:** 4096 bytes (fixed)
- **Page header:** 32 bytes (page ID, type, slot count, free space pointers, LSN)
- **Table files:** `<dbdir>/<table>.tbl` — flat array of pages
- **Catalog:** `<dbdir>/catalog` — binary file with table schemas
- **WAL:** `<dbdir>/wal.log` — append-only log with 32-byte record headers

## Project Structure

```
forgedb/
├── include/
│   ├── common.h      # Types, constants, error codes
│   ├── storage.h     # Page manager, buffer pool, B+ tree
│   ├── sql.h         # Lexer tokens, AST, parser
│   ├── catalog.h     # Schema management, row serialization
│   ├── executor.h    # Query execution, result sets
│   ├── tx.h          # WAL, transaction manager
│   └── repl.h        # Interactive REPL
├── src/
│   ├── main.c        # Entry point
│   ├── common.c      # Value operations
│   ├── storage/
│   │   ├── page.c         # Page manager (file I/O)
│   │   ├── buffer_pool.c  # LRU page cache
│   │   └── btree.c        # B+ tree implementation
│   ├── sql/
│   │   ├── lexer.c        # SQL tokenizer
│   │   └── parser.c       # Recursive descent parser
│   ├── catalog/
│   │   └── catalog.c      # Schema + row serialization
│   ├── tx/
│   │   └── wal.c          # Write-ahead log + txn manager
│   ├── executor/
│   │   └── executor.c     # Query execution engine
│   └── repl/
│       └── repl.c         # Interactive REPL
├── tests/
│   └── test_main.c   # 14-test suite covering all subsystems
├── Makefile
└── README.md
```

## License

MIT
