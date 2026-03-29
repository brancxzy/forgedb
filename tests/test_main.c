/*
 * test_main.c — ForgeDB test suite
 *
 * Simple assert-based tests covering every major subsystem:
 *   - Value operations
 *   - SQL lexer tokenization
 *   - SQL parser (CREATE TABLE, INSERT, SELECT)
 *   - Row serialization / deserialization
 *   - Buffer pool pin / unpin
 *   - B+ tree insert / search / delete / scan
 *   - Full end-to-end: create table, insert, select with WHERE
 */

#include <assert.h>
#include <sys/stat.h>
#include <unistd.h>
#include "common.h"
#include "storage.h"
#include "catalog.h"
#include "sql.h"
#include "executor.h"
#include "tx.h"

/* ─── Helpers ───────────────────────────────────────────────────────────── */

static int tests_run    = 0;
static int tests_passed = 0;

#define TEST(name) \
    do { \
        printf("  [%2d] %-50s ", ++tests_run, name); \
        fflush(stdout); \
    } while (0)

#define PASS() \
    do { \
        tests_passed++; \
        printf("PASS\n"); \
    } while (0)

/* Clean up a test database directory */
static void cleanup_dir(const char *dir) {
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "rm -rf %s", dir);
    system(cmd);
}

/* ─── Test 1: Value operations ──────────────────────────────────────────── */

static void test_value_operations(void) {
    TEST("Value operations (copy, compare, truthy)");

    /* Integer */
    value_t a = value_int(42);
    value_t b = value_int(42);
    assert(value_compare(&a, &b) == 0);
    assert(value_is_truthy(&a));

    /* Text */
    value_t s1 = value_text("hello", 5);
    value_t s2 = value_copy(&s1);
    assert(value_compare(&s1, &s2) == 0);
    assert(s2.sval.ptr != s1.sval.ptr);  /* deep copy */
    value_free(&s1);
    value_free(&s2);

    /* NULL */
    value_t n = value_null();
    assert(!value_is_truthy(&n));

    /* Float comparison */
    value_t f1 = value_float(3.14);
    value_t f2 = value_float(2.72);
    assert(value_compare(&f1, &f2) > 0);

    PASS();
}

/* ─── Test 2: Value type coercion comparison ────────────────────────────── */

static void test_value_mixed_compare(void) {
    TEST("Value mixed-type comparison (int vs float)");

    value_t i = value_int(10);
    value_t f = value_float(10.0);
    assert(value_compare(&i, &f) == 0);

    value_t f2 = value_float(10.5);
    assert(value_compare(&i, &f2) < 0);

    PASS();
}

/* ─── Test 3: SQL lexer tokenization ────────────────────────────────────── */

static void test_lexer_basic(void) {
    TEST("SQL lexer: basic tokenization");

    lexer_t lex;
    lexer_init(&lex, "SELECT * FROM users WHERE id = 42;");

    token_t t;
    t = lexer_next(&lex); assert(t.type == TOK_SELECT);
    t = lexer_next(&lex); assert(t.type == TOK_STAR);
    t = lexer_next(&lex); assert(t.type == TOK_FROM);
    t = lexer_next(&lex); assert(t.type == TOK_IDENT);
    t = lexer_next(&lex); assert(t.type == TOK_WHERE);
    t = lexer_next(&lex); assert(t.type == TOK_IDENT);
    t = lexer_next(&lex); assert(t.type == TOK_EQ);
    t = lexer_next(&lex); assert(t.type == TOK_INT_LIT);
    assert(t.ival == 42);
    t = lexer_next(&lex); assert(t.type == TOK_SEMICOLON);
    t = lexer_next(&lex); assert(t.type == TOK_EOF);

    PASS();
}

/* ─── Test 4: Lexer string and float literals ───────────────────────────── */

static void test_lexer_literals(void) {
    TEST("SQL lexer: string and float literals");

    lexer_t lex;
    lexer_init(&lex, "'hello world' 3.14 TRUE NULL");

    token_t t;
    t = lexer_next(&lex);
    assert(t.type == TOK_STRING_LIT);
    assert(t.len == 11);

    t = lexer_next(&lex);
    assert(t.type == TOK_FLOAT_LIT);
    assert(t.fval > 3.13 && t.fval < 3.15);

    t = lexer_next(&lex);
    assert(t.type == TOK_TRUE);

    t = lexer_next(&lex);
    assert(t.type == TOK_NULL);

    PASS();
}

/* ─── Test 5: Lexer comparison operators ────────────────────────────────── */

static void test_lexer_operators(void) {
    TEST("SQL lexer: comparison operators");

    lexer_t lex;
    lexer_init(&lex, "= != < > <= >= <>");

    token_t t;
    t = lexer_next(&lex); assert(t.type == TOK_EQ);
    t = lexer_next(&lex); assert(t.type == TOK_NEQ);
    t = lexer_next(&lex); assert(t.type == TOK_LT);
    t = lexer_next(&lex); assert(t.type == TOK_GT);
    t = lexer_next(&lex); assert(t.type == TOK_LTE);
    t = lexer_next(&lex); assert(t.type == TOK_GTE);
    t = lexer_next(&lex); assert(t.type == TOK_NEQ);  /* <> is also != */

    PASS();
}

/* ─── Test 6: SQL parser — CREATE TABLE ─────────────────────────────────── */

static void test_parser_create_table(void) {
    TEST("SQL parser: CREATE TABLE");

    parser_t p;
    parser_init(&p, "CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, age INTEGER);");

    stmt_t *s = parser_parse(&p);
    assert(s != NULL);
    assert(!p.had_error);
    assert(s->type == STMT_CREATE_TABLE);
    assert(strcmp(s->create_table.name, "users") == 0);
    assert(s->create_table.num_cols == 3);
    assert(s->create_table.cols[0].type == TYPE_INTEGER);
    assert(s->create_table.cols[0].primary_key == true);
    assert(s->create_table.cols[1].type == TYPE_TEXT);
    assert(s->create_table.cols[1].not_null == true);

    stmt_free(s);
    PASS();
}

/* ─── Test 7: SQL parser — INSERT ───────────────────────────────────────── */

static void test_parser_insert(void) {
    TEST("SQL parser: INSERT INTO ... VALUES");

    parser_t p;
    parser_init(&p, "INSERT INTO users VALUES (1, 'Alice', 30);");

    stmt_t *s = parser_parse(&p);
    assert(s != NULL);
    assert(!p.had_error);
    assert(s->type == STMT_INSERT);
    assert(strcmp(s->insert.table, "users") == 0);
    assert(s->insert.num_values == 3);
    assert(s->insert.values[0]->type == EXPR_INT_LIT);
    assert(s->insert.values[0]->ival == 1);
    assert(s->insert.values[1]->type == EXPR_STRING_LIT);
    assert(strcmp(s->insert.values[1]->sval.str, "Alice") == 0);

    stmt_free(s);
    PASS();
}

/* ─── Test 8: SQL parser — SELECT with WHERE ────────────────────────────── */

static void test_parser_select(void) {
    TEST("SQL parser: SELECT ... WHERE ... ORDER BY");

    parser_t p;
    parser_init(&p, "SELECT name, age FROM users WHERE age > 25 ORDER BY name ASC LIMIT 10;");

    stmt_t *s = parser_parse(&p);
    assert(s != NULL);
    assert(!p.had_error);
    assert(s->type == STMT_SELECT);
    assert(strcmp(s->select.table, "users") == 0);
    assert(s->select.num_cols == 2);
    assert(s->select.where != NULL);
    assert(s->select.num_order_by == 1);
    assert(s->select.limit == 10);

    stmt_free(s);
    PASS();
}

/* ─── Test 9: Row serialization / deserialization ───────────────────────── */

static void test_row_serialization(void) {
    TEST("Row serialization / deserialization");

    table_schema_t schema;
    memset(&schema, 0, sizeof(schema));
    schema.num_cols = 3;
    strcpy(schema.cols[0].name, "id");
    schema.cols[0].type = TYPE_INTEGER;
    strcpy(schema.cols[1].name, "name");
    schema.cols[1].type = TYPE_TEXT;
    strcpy(schema.cols[2].name, "score");
    schema.cols[2].type = TYPE_FLOAT;

    row_t original;
    original.num_cols = 3;
    original.cols[0] = value_int(42);
    original.cols[1] = value_text("Alice", 5);
    original.cols[2] = value_float(95.5);

    uint8_t buf[1024];
    uint16_t len;
    db_result_t rc = row_serialize(&schema, &original, buf, sizeof(buf), &len);
    assert(rc == DB_OK);
    assert(len > 0);

    row_t decoded;
    rc = row_deserialize(&schema, buf, len, &decoded);
    assert(rc == DB_OK);
    assert(decoded.num_cols == 3);
    assert(decoded.cols[0].ival == 42);
    assert(strcmp(decoded.cols[1].sval.ptr, "Alice") == 0);
    assert(decoded.cols[2].fval > 95.4 && decoded.cols[2].fval < 95.6);

    row_free(&original);
    row_free(&decoded);
    PASS();
}

/* ─── Test 10: Buffer pool pin / unpin ──────────────────────────────────── */

static void test_buffer_pool(void) {
    TEST("Buffer pool: pin / unpin");

    const char *dir = "test_db_bp";
    cleanup_dir(dir);
    mkdir(dir, 0755);

    char path[256];
    snprintf(path, sizeof(path), "%s/test.tbl", dir);

    page_manager_t *pm = calloc(1, sizeof(page_manager_t));
    assert(pm_open(pm, path) == DB_OK);

    buffer_pool_t *bp = bp_create();
    assert(bp != NULL);
    assert(bp_register_table(bp, "test", pm) == DB_OK);

    /* Pin page 0 (meta page) */
    page_t *p;
    assert(bp_pin(bp, "test", 0, &p) == DB_OK);
    assert(p != NULL);
    assert(p->pin_count == 1);

    /* Unpin */
    assert(bp_unpin(bp, "test", 0, false) == DB_OK);

    bp_destroy(bp);
    cleanup_dir(dir);
    PASS();
}

/* ─── Test 11: B+ tree insert / search / delete ─────────────────────────── */

static void test_btree_operations(void) {
    TEST("B+ tree: insert / search / delete");

    const char *dir = "test_db_bt";
    cleanup_dir(dir);
    mkdir(dir, 0755);

    char path[256];
    snprintf(path, sizeof(path), "%s/btree.tbl", dir);

    page_manager_t *pm = calloc(1, sizeof(page_manager_t));
    assert(pm_open(pm, path) == DB_OK);

    buffer_pool_t *bp = bp_create();
    assert(bp_register_table(bp, "btree_test", pm) == DB_OK);

    /* Allocate root leaf page */
    page_id_t root_pid;
    page_t *root_page;
    assert(bp_alloc_page(bp, "btree_test", &root_pid, &root_page) == DB_OK);

    /* Initialize as leaf */
    memset(root_page->data, 0, PAGE_SIZE);
    page_hdr(root_page)->page_id   = root_pid;
    page_hdr(root_page)->page_type = PAGE_LEAF;
    page_hdr(root_page)->num_slots = 0;
    page_hdr(root_page)->free_start = (uint16_t)PAGE_HEADER_SIZE;
    page_hdr(root_page)->free_end   = (uint16_t)PAGE_SIZE;
    page_hdr(root_page)->next_page  = INVALID_PAGE_ID;
    root_page->dirty = true;
    bp_unpin(bp, "btree_test", root_pid, true);

    btree_t bt;
    btree_init(&bt, bp, "btree_test", root_pid);

    /* Insert 20 records */
    for (int i = 1; i <= 20; i++) {
        uint8_t data[32];
        snprintf((char *)data, sizeof(data), "value_%d", i);
        uint16_t data_len = (uint16_t)(strlen((char *)data) + 1);
        db_result_t rc = btree_insert(&bt, i, data, data_len);
        assert(rc == DB_OK);
    }

    /* Search for a key */
    uint8_t buf[256];
    uint16_t out_len;
    assert(btree_search(&bt, 10, buf, sizeof(buf), &out_len) == DB_OK);
    assert(strcmp((char *)buf, "value_10") == 0);

    /* Search for non-existent key */
    assert(btree_search(&bt, 999, buf, sizeof(buf), &out_len) == DB_ERR_NOT_FOUND);

    /* Delete a key */
    assert(btree_delete(&bt, 10) == DB_OK);
    assert(btree_search(&bt, 10, buf, sizeof(buf), &out_len) == DB_ERR_NOT_FOUND);

    /* Other keys still exist */
    assert(btree_search(&bt, 5, buf, sizeof(buf), &out_len) == DB_OK);
    assert(strcmp((char *)buf, "value_5") == 0);

    bp_destroy(bp);
    cleanup_dir(dir);
    PASS();
}

/* ─── Test 12: B+ tree scan ─────────────────────────────────────────────── */

typedef struct {
    int count;
    int64_t last_key;
} scan_test_ctx_t;

static bool test_scan_cb(int64_t key, const uint8_t *data, uint16_t len,
                          void *ctx) {
    (void)data; (void)len;
    scan_test_ctx_t *sc = (scan_test_ctx_t *)ctx;
    assert(key >= sc->last_key);
    sc->last_key = key;
    sc->count++;
    return true;
}

static void test_btree_scan(void) {
    TEST("B+ tree: range scan");

    const char *dir = "test_db_scan";
    cleanup_dir(dir);
    mkdir(dir, 0755);

    char path[256];
    snprintf(path, sizeof(path), "%s/scan.tbl", dir);

    page_manager_t *pm = calloc(1, sizeof(page_manager_t));
    assert(pm_open(pm, path) == DB_OK);

    buffer_pool_t *bp = bp_create();
    assert(bp_register_table(bp, "scan_test", pm) == DB_OK);

    page_id_t root_pid;
    page_t *root_page;
    assert(bp_alloc_page(bp, "scan_test", &root_pid, &root_page) == DB_OK);
    memset(root_page->data, 0, PAGE_SIZE);
    page_hdr(root_page)->page_id   = root_pid;
    page_hdr(root_page)->page_type = PAGE_LEAF;
    page_hdr(root_page)->num_slots = 0;
    page_hdr(root_page)->free_start = (uint16_t)PAGE_HEADER_SIZE;
    page_hdr(root_page)->free_end   = (uint16_t)PAGE_SIZE;
    page_hdr(root_page)->next_page  = INVALID_PAGE_ID;
    root_page->dirty = true;
    bp_unpin(bp, "scan_test", root_pid, true);

    btree_t bt;
    btree_init(&bt, bp, "scan_test", root_pid);

    for (int i = 1; i <= 50; i++) {
        uint8_t data[16] = {0};
        btree_insert(&bt, i, data, 8);
    }

    /* Scan range [10, 30] */
    scan_test_ctx_t sc = {.count = 0, .last_key = 0};
    btree_scan(&bt, 10, 30, test_scan_cb, &sc);
    assert(sc.count == 21);  /* keys 10-30 inclusive */

    bp_destroy(bp);
    cleanup_dir(dir);
    PASS();
}

/* ─── Test 13: Full end-to-end integration ──────────────────────────────── */

static void test_end_to_end(void) {
    TEST("End-to-end: create, insert, select, update, delete");

    const char *dir = "test_db_e2e";
    cleanup_dir(dir);

    buffer_pool_t *bp = bp_create();
    assert(bp != NULL);

    catalog_t cat;
    assert(catalog_open(&cat, bp, dir) == DB_OK);

    wal_t wal;
    char wal_path[256];
    snprintf(wal_path, sizeof(wal_path), "%s/wal.log", dir);
    assert(wal_open(&wal, wal_path) == DB_OK);

    txn_manager_t txn_mgr;
    txn_mgr_init(&txn_mgr, &wal);

    exec_ctx_t ctx = {
        .catalog     = &cat,
        .txn_mgr     = &txn_mgr,
        .current_txn = 0,
    };

    /* CREATE TABLE */
    {
        parser_t p;
        parser_init(&p, "CREATE TABLE people (id INTEGER PRIMARY KEY, name TEXT, age INTEGER);");
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        result_set_free(&rs);
        stmt_free(s);
    }

    /* Verify table exists */
    assert(catalog_find_table(&cat, "people") != NULL);

    /* INSERT rows */
    const char *inserts[] = {
        "INSERT INTO people VALUES (1, 'Alice', 30);",
        "INSERT INTO people VALUES (2, 'Bob', 25);",
        "INSERT INTO people VALUES (3, 'Charlie', 35);",
        "INSERT INTO people VALUES (4, 'Diana', 28);",
        "INSERT INTO people VALUES (5, 'Eve', 22);",
    };
    for (int i = 0; i < 5; i++) {
        parser_t p;
        parser_init(&p, inserts[i]);
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        result_set_free(&rs);
        stmt_free(s);
    }

    /* SELECT * */
    {
        parser_t p;
        parser_init(&p, "SELECT * FROM people;");
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        assert(rs.num_rows == 5);
        result_set_free(&rs);
        stmt_free(s);
    }

    /* SELECT with WHERE */
    {
        parser_t p;
        parser_init(&p, "SELECT * FROM people WHERE age > 27;");
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        assert(rs.num_rows == 3);  /* Alice(30), Charlie(35), Diana(28) */
        result_set_free(&rs);
        stmt_free(s);
    }

    /* UPDATE */
    {
        parser_t p;
        parser_init(&p, "UPDATE people SET age = 31 WHERE name = 'Alice';");
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        assert(rs.rows_affected == 1);
        result_set_free(&rs);
        stmt_free(s);
    }

    /* Verify update */
    {
        parser_t p;
        parser_init(&p, "SELECT * FROM people WHERE name = 'Alice';");
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        assert(rs.num_rows == 1);
        /* age should be 31 now (column index 2) */
        assert(rs.rows[0].cols[2].ival == 31);
        result_set_free(&rs);
        stmt_free(s);
    }

    /* DELETE */
    {
        parser_t p;
        parser_init(&p, "DELETE FROM people WHERE age < 25;");
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        assert(rs.rows_affected == 1);  /* Eve (22) */
        result_set_free(&rs);
        stmt_free(s);
    }

    /* Verify after delete */
    {
        parser_t p;
        parser_init(&p, "SELECT * FROM people;");
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        assert(rs.num_rows == 4);
        result_set_free(&rs);
        stmt_free(s);
    }

    /* Cleanup */
    bp_flush_all(bp);
    catalog_close(&cat);
    wal_close(&wal);
    bp_destroy(bp);
    cleanup_dir(dir);
    PASS();
}

/* ─── Test 14: SELECT with ORDER BY and LIMIT ───────────────────────────── */

static void test_select_order_limit(void) {
    TEST("End-to-end: SELECT with ORDER BY and LIMIT");

    const char *dir = "test_db_order";
    cleanup_dir(dir);

    buffer_pool_t *bp = bp_create();
    catalog_t cat;
    catalog_open(&cat, bp, dir);

    wal_t wal;
    char wal_path[256];
    snprintf(wal_path, sizeof(wal_path), "%s/wal.log", dir);
    wal_open(&wal, wal_path);

    txn_manager_t txn_mgr;
    txn_mgr_init(&txn_mgr, &wal);

    exec_ctx_t ctx = { .catalog = &cat, .txn_mgr = &txn_mgr, .current_txn = 0 };

    /* Create and populate table */
    const char *stmts[] = {
        "CREATE TABLE scores (id INTEGER PRIMARY KEY, name TEXT, score INTEGER);",
        "INSERT INTO scores VALUES (1, 'Alice', 85);",
        "INSERT INTO scores VALUES (2, 'Bob', 92);",
        "INSERT INTO scores VALUES (3, 'Charlie', 78);",
        "INSERT INTO scores VALUES (4, 'Diana', 95);",
    };
    for (int i = 0; i < 5; i++) {
        parser_t p;
        parser_init(&p, stmts[i]);
        stmt_t *s = parser_parse(&p);
        result_set_t rs;
        executor_exec(&ctx, s, &rs);
        result_set_free(&rs);
        stmt_free(s);
    }

    /* SELECT with ORDER BY score DESC LIMIT 2 */
    {
        parser_t p;
        parser_init(&p, "SELECT * FROM scores ORDER BY score DESC LIMIT 2;");
        stmt_t *s = parser_parse(&p);
        assert(s != NULL);
        result_set_t rs;
        assert(executor_exec(&ctx, s, &rs) == DB_OK);
        assert(rs.num_rows == 2);
        /* First should be Diana (95), second Bob (92) */
        assert(rs.rows[0].cols[2].ival == 95);
        assert(rs.rows[1].cols[2].ival == 92);
        result_set_free(&rs);
        stmt_free(s);
    }

    bp_flush_all(bp);
    catalog_close(&cat);
    wal_close(&wal);
    bp_destroy(bp);
    cleanup_dir(dir);
    PASS();
}

/* ─── Main ──────────────────────────────────────────────────────────────── */

int main(void) {
    printf("\n=== ForgeDB Test Suite ===\n\n");

    test_value_operations();
    test_value_mixed_compare();
    test_lexer_basic();
    test_lexer_literals();
    test_lexer_operators();
    test_parser_create_table();
    test_parser_insert();
    test_parser_select();
    test_row_serialization();
    test_buffer_pool();
    test_btree_operations();
    test_btree_scan();
    test_end_to_end();
    test_select_order_limit();

    printf("\n=== Results: %d/%d passed ===\n\n", tests_passed, tests_run);
    return (tests_passed == tests_run) ? 0 : 1;
}
