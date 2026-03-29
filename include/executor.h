/*
 * executor.h — query execution engine declarations
 *
 * The executor walks an AST statement and produces results by calling into
 * the catalog (for schema info) and the B+ tree (for data access).
 *
 * Results are returned as a result_set_t, a dynamically-growing list of rows
 * plus a column header.  The caller is responsible for calling
 * result_set_free() when done.
 */

#ifndef FORGEDB_EXECUTOR_H
#define FORGEDB_EXECUTOR_H

#include "common.h"
#include "catalog.h"
#include "sql.h"
#include "tx.h"

/* ─── Result set ────────────────────────────────────────────────────────── */

typedef struct {
    char        names[MAX_COLUMNS][MAX_COLUMN_NAME];
    data_type_t types[MAX_COLUMNS];
    int         num_cols;
} result_header_t;

typedef struct {
    result_header_t  header;
    row_t           *rows;       /* heap array of rows                  */
    int              num_rows;
    int              cap_rows;
    int              rows_affected;   /* for INSERT / UPDATE / DELETE    */
    char             message[256];    /* e.g. "Table created"            */
} result_set_t;

void result_set_init(result_set_t *rs);
void result_set_free(result_set_t *rs);
db_result_t result_set_add_row(result_set_t *rs, const row_t *row);
void result_set_print(const result_set_t *rs);

/* ─── Execution context ─────────────────────────────────────────────────── */

typedef struct {
    catalog_t    *catalog;
    txn_manager_t *txn_mgr;
    txn_id_t      current_txn;   /* 0 if no explicit transaction */
} exec_ctx_t;

/* ─── Executor API ──────────────────────────────────────────────────────── */

/*
 * Execute one parsed statement.  Results (if any) are written into *rs.
 * The caller owns the result set and must call result_set_free().
 * Returns DB_OK on success, an error code otherwise.
 */
db_result_t executor_exec(exec_ctx_t *ctx, const stmt_t *stmt, result_set_t *rs);

/* Expression evaluator — evaluates expr against a given row in a schema */
db_result_t expr_eval(const expr_t *e,
                      const table_schema_t *schema,
                      const row_t *row,
                      value_t *out);

/* Check if a WHERE clause matches a row; result put in *match */
db_result_t where_matches(const expr_t *where,
                           const table_schema_t *schema,
                           const row_t *row, bool *match);

#endif /* FORGEDB_EXECUTOR_H */
