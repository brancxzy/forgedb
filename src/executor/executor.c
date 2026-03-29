/*
 * executor.c — query execution engine
 *
 * Walks a parsed AST and produces results by interacting with the catalog
 * (for schema info) and the B+ tree (for data access).
 *
 * Supports: CREATE TABLE, DROP TABLE, INSERT, SELECT, UPDATE, DELETE,
 *           BEGIN, COMMIT, ROLLBACK.
 */

#include <math.h>
#include "executor.h"

/* ─── Result set management ─────────────────────────────────────────────── */

void result_set_init(result_set_t *rs) {
    memset(rs, 0, sizeof(result_set_t));
    rs->rows      = NULL;
    rs->num_rows  = 0;
    rs->cap_rows  = 0;
    rs->rows_affected = 0;
    rs->message[0] = '\0';
}

void result_set_free(result_set_t *rs) {
    if (!rs) return;
    for (int i = 0; i < rs->num_rows; i++) {
        row_free(&rs->rows[i]);
    }
    free(rs->rows);
    rs->rows     = NULL;
    rs->num_rows = 0;
    rs->cap_rows = 0;
}

db_result_t result_set_add_row(result_set_t *rs, const row_t *row) {
    if (rs->num_rows >= rs->cap_rows) {
        int new_cap = (rs->cap_rows == 0) ? 16 : rs->cap_rows * 2;
        row_t *new_rows = realloc(rs->rows, new_cap * sizeof(row_t));
        if (!new_rows) return DB_ERR_OOM;
        rs->rows     = new_rows;
        rs->cap_rows = new_cap;
    }

    /* Deep copy the row */
    row_t *dest = &rs->rows[rs->num_rows];
    dest->num_cols = row->num_cols;
    for (int i = 0; i < row->num_cols; i++) {
        dest->cols[i] = value_copy(&row->cols[i]);
    }
    rs->num_rows++;
    return DB_OK;
}

/*
 * result_set_print — pretty-print results as aligned columns.
 *
 * Example output:
 *   id   | name    | age
 *   -----+---------+-----
 *   1    | Alice   | 30
 *   2    | Bob     | 25
 *   (2 rows)
 */
void result_set_print(const result_set_t *rs) {
    if (!rs) return;

    /* If there's a message (DDL/DML feedback), print it */
    if (rs->message[0]) {
        printf("%s\n", rs->message);
        return;
    }

    if (rs->header.num_cols == 0) return;

    int ncols = rs->header.num_cols;

    /* Calculate column widths */
    int widths[MAX_COLUMNS];
    for (int c = 0; c < ncols; c++) {
        widths[c] = (int)strlen(rs->header.names[c]);
    }

    /* Measure data widths */
    for (int r = 0; r < rs->num_rows; r++) {
        for (int c = 0; c < ncols && c < rs->rows[r].num_cols; c++) {
            char tmp[512];
            const value_t *v = &rs->rows[r].cols[c];
            int len = 0;
            switch (v->type) {
                case TYPE_INTEGER: len = snprintf(tmp, sizeof(tmp), "%lld", (long long)v->ival); break;
                case TYPE_FLOAT:   len = snprintf(tmp, sizeof(tmp), "%g", v->fval); break;
                case TYPE_TEXT:    len = (int)v->sval.len; break;
                case TYPE_BOOLEAN: len = v->ival ? 4 : 5; break;
                case TYPE_NULL:    len = 4; break;
                default:           len = 3; break;
            }
            if (len > widths[c]) widths[c] = len;
        }
    }

    /* Print header */
    for (int c = 0; c < ncols; c++) {
        if (c > 0) printf(" | ");
        printf("%-*s", widths[c], rs->header.names[c]);
    }
    printf("\n");

    /* Print separator */
    for (int c = 0; c < ncols; c++) {
        if (c > 0) printf("-+-");
        for (int i = 0; i < widths[c]; i++) printf("-");
    }
    printf("\n");

    /* Print rows */
    for (int r = 0; r < rs->num_rows; r++) {
        for (int c = 0; c < ncols && c < rs->rows[r].num_cols; c++) {
            if (c > 0) printf(" | ");
            const value_t *v = &rs->rows[r].cols[c];
            char tmp[512];
            switch (v->type) {
                case TYPE_INTEGER: snprintf(tmp, sizeof(tmp), "%lld", (long long)v->ival); break;
                case TYPE_FLOAT:   snprintf(tmp, sizeof(tmp), "%g", v->fval); break;
                case TYPE_TEXT:    snprintf(tmp, sizeof(tmp), "%s", v->sval.ptr ? v->sval.ptr : ""); break;
                case TYPE_BOOLEAN: snprintf(tmp, sizeof(tmp), "%s", v->ival ? "TRUE" : "FALSE"); break;
                case TYPE_NULL:    snprintf(tmp, sizeof(tmp), "NULL"); break;
                default:           snprintf(tmp, sizeof(tmp), "???"); break;
            }
            printf("%-*s", widths[c], tmp);
        }
        printf("\n");
    }

    printf("(%d row%s)\n", rs->num_rows, rs->num_rows == 1 ? "" : "s");
}

/* ─── Expression evaluator ──────────────────────────────────────────────── */

db_result_t expr_eval(const expr_t *e,
                      const table_schema_t *schema,
                      const row_t *row,
                      value_t *out) {
    if (!e) {
        *out = value_null();
        return DB_OK;
    }

    switch (e->type) {
        case EXPR_INT_LIT:
            *out = value_int(e->ival);
            return DB_OK;

        case EXPR_FLOAT_LIT:
            *out = value_float(e->fval);
            return DB_OK;

        case EXPR_STRING_LIT:
            *out = value_text(e->sval.str, (uint32_t)e->sval.len);
            return DB_OK;

        case EXPR_BOOL_LIT:
            *out = value_bool((int)e->ival);
            return DB_OK;

        case EXPR_NULL_LIT:
            *out = value_null();
            return DB_OK;

        case EXPR_COLUMN_REF: {
            if (!schema || !row) {
                *out = value_null();
                return DB_OK;
            }
            /* Find the column by name */
            for (int i = 0; i < schema->num_cols; i++) {
                if (strcmp(schema->cols[i].name, e->col_ref.col) == 0) {
                    *out = value_copy(&row->cols[i]);
                    return DB_OK;
                }
            }
            /* Column not found */
            *out = value_null();
            return DB_ERR_SCHEMA;
        }

        case EXPR_BINARY_OP: {
            value_t left, right;
            db_result_t rc = expr_eval(e->binary.left, schema, row, &left);
            if (rc != DB_OK) return rc;
            rc = expr_eval(e->binary.right, schema, row, &right);
            if (rc != DB_OK) { value_free(&left); return rc; }

            switch (e->binary.op) {
                /* Comparison operators */
                case BINOP_EQ: {
                    int cmp = value_compare(&left, &right);
                    *out = value_bool(cmp == 0 ? 1 : 0);
                    break;
                }
                case BINOP_NEQ: {
                    int cmp = value_compare(&left, &right);
                    *out = value_bool(cmp != 0 ? 1 : 0);
                    break;
                }
                case BINOP_LT: {
                    int cmp = value_compare(&left, &right);
                    *out = value_bool(cmp < 0 ? 1 : 0);
                    break;
                }
                case BINOP_GT: {
                    int cmp = value_compare(&left, &right);
                    *out = value_bool(cmp > 0 ? 1 : 0);
                    break;
                }
                case BINOP_LTE: {
                    int cmp = value_compare(&left, &right);
                    *out = value_bool(cmp <= 0 ? 1 : 0);
                    break;
                }
                case BINOP_GTE: {
                    int cmp = value_compare(&left, &right);
                    *out = value_bool(cmp >= 0 ? 1 : 0);
                    break;
                }

                /* Logical operators */
                case BINOP_AND:
                    *out = value_bool(value_is_truthy(&left) &&
                                      value_is_truthy(&right) ? 1 : 0);
                    break;
                case BINOP_OR:
                    *out = value_bool(value_is_truthy(&left) ||
                                      value_is_truthy(&right) ? 1 : 0);
                    break;

                /* Arithmetic operators */
                case BINOP_ADD:
                    if (left.type == TYPE_FLOAT || right.type == TYPE_FLOAT) {
                        double a = (left.type == TYPE_FLOAT) ? left.fval : (double)left.ival;
                        double b = (right.type == TYPE_FLOAT) ? right.fval : (double)right.ival;
                        *out = value_float(a + b);
                    } else {
                        *out = value_int(left.ival + right.ival);
                    }
                    break;
                case BINOP_SUB:
                    if (left.type == TYPE_FLOAT || right.type == TYPE_FLOAT) {
                        double a = (left.type == TYPE_FLOAT) ? left.fval : (double)left.ival;
                        double b = (right.type == TYPE_FLOAT) ? right.fval : (double)right.ival;
                        *out = value_float(a - b);
                    } else {
                        *out = value_int(left.ival - right.ival);
                    }
                    break;
                case BINOP_MUL:
                    if (left.type == TYPE_FLOAT || right.type == TYPE_FLOAT) {
                        double a = (left.type == TYPE_FLOAT) ? left.fval : (double)left.ival;
                        double b = (right.type == TYPE_FLOAT) ? right.fval : (double)right.ival;
                        *out = value_float(a * b);
                    } else {
                        *out = value_int(left.ival * right.ival);
                    }
                    break;
                case BINOP_DIV:
                    if (left.type == TYPE_FLOAT || right.type == TYPE_FLOAT) {
                        double a = (left.type == TYPE_FLOAT) ? left.fval : (double)left.ival;
                        double b = (right.type == TYPE_FLOAT) ? right.fval : (double)right.ival;
                        if (b == 0.0) { *out = value_null(); }
                        else { *out = value_float(a / b); }
                    } else {
                        if (right.ival == 0) { *out = value_null(); }
                        else { *out = value_int(left.ival / right.ival); }
                    }
                    break;

                case BINOP_LIKE: {
                    /* Simple LIKE: only supports % wildcard at start/end */
                    if (left.type == TYPE_TEXT && right.type == TYPE_TEXT) {
                        const char *str = left.sval.ptr;
                        const char *pat = right.sval.ptr;
                        int plen = (int)right.sval.len;
                        bool matched = false;

                        if (plen >= 2 && pat[0] == '%' && pat[plen-1] == '%') {
                            /* %pattern% — contains */
                            char sub[256];
                            int sub_len = plen - 2;
                            if (sub_len > 0 && sub_len < (int)sizeof(sub)) {
                                memcpy(sub, pat + 1, sub_len);
                                sub[sub_len] = '\0';
                                matched = (strstr(str, sub) != NULL);
                            }
                        } else if (plen >= 1 && pat[0] == '%') {
                            /* %suffix — ends with */
                            const char *suffix = pat + 1;
                            int slen = (int)strlen(str);
                            int suflen = plen - 1;
                            if (slen >= suflen)
                                matched = (strcmp(str + slen - suflen, suffix) == 0);
                        } else if (plen >= 1 && pat[plen-1] == '%') {
                            /* prefix% — starts with */
                            matched = (strncmp(str, pat, plen - 1) == 0);
                        } else {
                            /* Exact match */
                            matched = (strcmp(str, pat) == 0);
                        }
                        *out = value_bool(matched ? 1 : 0);
                    } else {
                        *out = value_bool(0);
                    }
                    break;
                }
            }

            value_free(&left);
            value_free(&right);
            return DB_OK;
        }

        case EXPR_UNARY_OP: {
            value_t operand;
            db_result_t rc = expr_eval(e->unary.operand, schema, row, &operand);
            if (rc != DB_OK) return rc;

            switch (e->unary.op) {
                case UNOP_NOT:
                    *out = value_bool(!value_is_truthy(&operand) ? 1 : 0);
                    break;
                case UNOP_NEG:
                    if (operand.type == TYPE_FLOAT)
                        *out = value_float(-operand.fval);
                    else
                        *out = value_int(-operand.ival);
                    break;
            }
            value_free(&operand);
            return DB_OK;
        }

        case EXPR_IS_NULL: {
            value_t val;
            db_result_t rc = expr_eval(e->is_null.expr, schema, row, &val);
            if (rc != DB_OK) return rc;
            bool is_n = (val.type == TYPE_NULL);
            if (e->is_null.is_not) is_n = !is_n;
            *out = value_bool(is_n ? 1 : 0);
            value_free(&val);
            return DB_OK;
        }

        case EXPR_STAR:
            *out = value_null();
            return DB_OK;
    }

    *out = value_null();
    return DB_OK;
}

db_result_t where_matches(const expr_t *where,
                           const table_schema_t *schema,
                           const row_t *row, bool *match) {
    if (!where) {
        *match = true;
        return DB_OK;
    }
    value_t result;
    db_result_t rc = expr_eval(where, schema, row, &result);
    if (rc != DB_OK) return rc;
    *match = value_is_truthy(&result);
    value_free(&result);
    return DB_OK;
}

/* ─── Scan callback context for SELECT/UPDATE/DELETE ────────────────────── */

typedef struct {
    const table_schema_t *schema;
    result_set_t         *rs;
    const expr_t         *where;
    int                   count;
    bool                  error;
} scan_ctx_t;

static bool select_scan_cb(int64_t key, const uint8_t *data, uint16_t len,
                            void *ctx_ptr) {
    (void)key;
    scan_ctx_t *ctx = (scan_ctx_t *)ctx_ptr;

    row_t row;
    if (row_deserialize(ctx->schema, data, len, &row) != DB_OK) {
        ctx->error = true;
        return false;
    }

    bool match = true;
    if (ctx->where) {
        where_matches(ctx->where, ctx->schema, &row, &match);
    }

    if (match) {
        result_set_add_row(ctx->rs, &row);
        ctx->count++;
    }

    row_free(&row);
    return true;
}

/* ─── Execute: CREATE TABLE ─────────────────────────────────────────────── */

static db_result_t exec_create_table(exec_ctx_t *ctx, const stmt_t *stmt,
                                      result_set_t *rs) {
    table_schema_t schema;
    memset(&schema, 0, sizeof(schema));
    strncpy(schema.name, stmt->create_table.name, MAX_TABLE_NAME - 1);
    schema.num_cols = stmt->create_table.num_cols;
    schema.pk_col   = -1;

    for (int i = 0; i < stmt->create_table.num_cols; i++) {
        strncpy(schema.cols[i].name, stmt->create_table.cols[i].name, MAX_COLUMN_NAME - 1);
        schema.cols[i].type           = stmt->create_table.cols[i].type;
        schema.cols[i].is_primary_key = stmt->create_table.cols[i].primary_key;
        schema.cols[i].not_null       = stmt->create_table.cols[i].not_null;
        if (stmt->create_table.cols[i].primary_key) schema.pk_col = i;
    }

    db_result_t rc = catalog_create_table(ctx->catalog, &schema);
    if (rc != DB_OK) return rc;

    snprintf(rs->message, sizeof(rs->message), "Table '%s' created.", stmt->create_table.name);
    return DB_OK;
}

/* ─── Execute: DROP TABLE ───────────────────────────────────────────────── */

static db_result_t exec_drop_table(exec_ctx_t *ctx, const stmt_t *stmt,
                                    result_set_t *rs) {
    db_result_t rc = catalog_drop_table(ctx->catalog, stmt->drop_table.name);
    if (rc != DB_OK) return rc;

    snprintf(rs->message, sizeof(rs->message),
             "Table '%s' dropped.", stmt->drop_table.name);
    return DB_OK;
}

/* ─── Execute: INSERT ───────────────────────────────────────────────────── */

static db_result_t exec_insert(exec_ctx_t *ctx, const stmt_t *stmt,
                                result_set_t *rs) {
    table_schema_t *schema = catalog_find_table(ctx->catalog, stmt->insert.table);
    if (!schema) return DB_ERR_NOT_FOUND;

    if (stmt->insert.num_values != schema->num_cols) return DB_ERR_SCHEMA;

    /* Build the row from expression values */
    row_t row;
    row.num_cols = schema->num_cols;
    for (int i = 0; i < stmt->insert.num_values; i++) {
        db_result_t rc = expr_eval(stmt->insert.values[i], NULL, NULL, &row.cols[i]);
        if (rc != DB_OK) {
            row_free(&row);
            return rc;
        }
    }

    /* Determine the primary key */
    int64_t pk;
    if (schema->pk_col >= 0) {
        pk = row.cols[schema->pk_col].ival;
    } else {
        pk = schema->next_rowid++;
    }

    /* Serialize the row */
    uint8_t buf[PAGE_SIZE];
    uint16_t row_len;
    db_result_t rc = row_serialize(schema, &row, buf, sizeof(buf), &row_len);
    if (rc != DB_OK) { row_free(&row); return rc; }

    /* Get the B+ tree and insert */
    btree_t bt;
    rc = catalog_get_btree(ctx->catalog, stmt->insert.table, &bt);
    if (rc != DB_OK) { row_free(&row); return rc; }

    rc = btree_insert(&bt, pk, buf, row_len);
    if (rc != DB_OK) { row_free(&row); return rc; }

    /* Sync root page if it changed (due to splits) */
    if (btree_root(&bt) != schema->root_page) {
        catalog_sync_root(ctx->catalog, stmt->insert.table, btree_root(&bt));
    }

    /* Flush to disk */
    bp_flush_table(ctx->catalog->bp, stmt->insert.table);

    row_free(&row);
    rs->rows_affected = 1;
    snprintf(rs->message, sizeof(rs->message), "INSERT 1");
    return DB_OK;
}

/* ─── Execute: SELECT ───────────────────────────────────────────────────── */

static db_result_t exec_select(exec_ctx_t *ctx, const stmt_t *stmt,
                                result_set_t *rs) {
    #define sel (&stmt->select)
    table_schema_t *schema = catalog_find_table(ctx->catalog, sel->table);
    if (!schema) return DB_ERR_NOT_FOUND;

    /* Set up result header */
    if (sel->star) {
        rs->header.num_cols = schema->num_cols;
        for (int i = 0; i < schema->num_cols; i++) {
            strncpy(rs->header.names[i], schema->cols[i].name, MAX_COLUMN_NAME - 1);
            rs->header.types[i] = schema->cols[i].type;
        }
    } else {
        rs->header.num_cols = sel->num_cols;
        for (int i = 0; i < sel->num_cols; i++) {
            const expr_t *e = sel->cols[i].expr;
            if (e && e->type == EXPR_COLUMN_REF) {
                strncpy(rs->header.names[i], e->col_ref.col, MAX_COLUMN_NAME - 1);
                /* Find column type */
                for (int j = 0; j < schema->num_cols; j++) {
                    if (strcmp(schema->cols[j].name, e->col_ref.col) == 0) {
                        rs->header.types[i] = schema->cols[j].type;
                        break;
                    }
                }
            } else {
                snprintf(rs->header.names[i], MAX_COLUMN_NAME, "expr_%d", i);
                rs->header.types[i] = TYPE_TEXT;
            }
        }
    }

    /* Scan all rows, applying WHERE filter */
    btree_t bt;
    db_result_t rc = catalog_get_btree(ctx->catalog, sel->table, &bt);
    if (rc != DB_OK) return rc;

    scan_ctx_t scan = {
        .schema = schema,
        .rs     = rs,
        .where  = sel->where,
        .count  = 0,
        .error  = false,
    };

    /* If not SELECT *, we need to project columns after collecting all rows */
    if (sel->star) {
        btree_scan(&bt, INT64_MIN, INT64_MAX, select_scan_cb, &scan);
    } else {
        /* Collect full rows first, then project */
        result_set_t full_rs;
        result_set_init(&full_rs);
        scan.rs = &full_rs;
        btree_scan(&bt, INT64_MIN, INT64_MAX, select_scan_cb, &scan);

        /* Project columns */
        for (int r = 0; r < full_rs.num_rows; r++) {
            row_t projected;
            projected.num_cols = sel->num_cols;
            for (int c = 0; c < sel->num_cols; c++) {
                expr_eval(sel->cols[c].expr, schema, &full_rs.rows[r],
                          &projected.cols[c]);
            }
            result_set_add_row(rs, &projected);
            for (int c = 0; c < sel->num_cols; c++)
                value_free(&projected.cols[c]);
        }
        result_set_free(&full_rs);
    }

    /* DISTINCT: remove duplicate rows */
    if (sel->distinct && rs->num_rows > 1) {
        for (int i = 0; i < rs->num_rows; i++) {
            for (int j = i + 1; j < rs->num_rows; j++) {
                bool dup = true;
                if (rs->rows[i].num_cols != rs->rows[j].num_cols) { dup = false; }
                else {
                    for (int c = 0; c < rs->rows[i].num_cols; c++) {
                        if (value_compare(&rs->rows[i].cols[c],
                                          &rs->rows[j].cols[c]) != 0) {
                            dup = false;
                            break;
                        }
                    }
                }
                if (dup) {
                    row_free(&rs->rows[j]);
                    rs->rows[j] = rs->rows[rs->num_rows - 1];
                    rs->num_rows--;
                    j--;
                }
            }
        }
    }

    /* ORDER BY: bubble sort */
    for (int ob = 0; ob < sel->num_order_by; ob++) {
        const order_by_t *order = &sel->order_by[ob];
        for (int i = 0; i < rs->num_rows - 1; i++) {
            for (int j = 0; j < rs->num_rows - 1 - i; j++) {
                value_t va, vb;
                expr_eval(order->expr, schema, &rs->rows[j], &va);
                expr_eval(order->expr, schema, &rs->rows[j + 1], &vb);
                int cmp = value_compare(&va, &vb);
                if (!order->ascending) cmp = -cmp;
                if (cmp > 0) {
                    /* Swap rows */
                    row_t tmp = rs->rows[j];
                    rs->rows[j]     = rs->rows[j + 1];
                    rs->rows[j + 1] = tmp;
                }
                value_free(&va);
                value_free(&vb);
            }
        }
    }

    /* LIMIT */
    if (sel->limit >= 0 && rs->num_rows > sel->limit) {
        for (int i = sel->limit; i < rs->num_rows; i++) {
            row_free(&rs->rows[i]);
        }
        rs->num_rows = sel->limit;
    }

    #undef sel
    return DB_OK;
}

/* ─── Execute: UPDATE ───────────────────────────────────────────────────── */

typedef struct {
    const table_schema_t *schema;
    const stmt_t         *stmt;
    exec_ctx_t           *ctx;
    int                   count;
    btree_t              *bt;
    /* We collect keys to update, then apply updates after the scan */
    int64_t               keys[4096];
    int                   num_keys;
} update_ctx_t;

static bool update_scan_cb(int64_t key, const uint8_t *data, uint16_t len,
                            void *ctx_ptr) {
    update_ctx_t *uctx = (update_ctx_t *)ctx_ptr;

    row_t row;
    if (row_deserialize(uctx->schema, data, len, &row) != DB_OK) return true;

    bool match = true;
    if (uctx->stmt->update.where) {
        where_matches(uctx->stmt->update.where, uctx->schema, &row, &match);
    }

    if (match && uctx->num_keys < 4096) {
        uctx->keys[uctx->num_keys++] = key;
    }

    row_free(&row);
    return true;
}

static db_result_t exec_update(exec_ctx_t *ctx, const stmt_t *stmt,
                                result_set_t *rs) {
    #define upd (&stmt->update)
    table_schema_t *schema = catalog_find_table(ctx->catalog, upd->table);
    if (!schema) return DB_ERR_NOT_FOUND;

    btree_t bt;
    db_result_t rc = catalog_get_btree(ctx->catalog, upd->table, &bt);
    if (rc != DB_OK) return rc;

    /* First pass: collect matching keys */
    update_ctx_t uctx = {
        .schema   = schema,
        .stmt     = stmt,
        .ctx      = ctx,
        .count    = 0,
        .bt       = &bt,
        .num_keys = 0,
    };

    btree_scan(&bt, INT64_MIN, INT64_MAX, update_scan_cb, &uctx);

    /* Second pass: update each matching row */
    for (int i = 0; i < uctx.num_keys; i++) {
        uint8_t buf[PAGE_SIZE];
        uint16_t data_len;
        rc = btree_search(&bt, uctx.keys[i], buf, sizeof(buf), &data_len);
        if (rc != DB_OK) continue;

        row_t row;
        rc = row_deserialize(schema, buf, data_len, &row);
        if (rc != DB_OK) continue;

        /* Apply assignments */
        for (int a = 0; a < upd->num_assignments; a++) {
            for (int c = 0; c < schema->num_cols; c++) {
                if (strcmp(schema->cols[c].name, upd->assignments[a].col) == 0) {
                    value_free(&row.cols[c]);
                    expr_eval(upd->assignments[a].value, schema, &row,
                              &row.cols[c]);
                    break;
                }
            }
        }

        /* Re-serialize and update in B+ tree (delete + re-insert) */
        uint8_t new_buf[PAGE_SIZE];
        uint16_t new_len;
        rc = row_serialize(schema, &row, new_buf, sizeof(new_buf), &new_len);
        if (rc == DB_OK) {
            btree_delete(&bt, uctx.keys[i]);
            btree_insert(&bt, uctx.keys[i], new_buf, new_len);
            uctx.count++;
        }

        row_free(&row);
    }

    if (btree_root(&bt) != schema->root_page) {
        catalog_sync_root(ctx->catalog, upd->table, btree_root(&bt));
    }
    bp_flush_table(ctx->catalog->bp, upd->table);

    rs->rows_affected = uctx.count;
    snprintf(rs->message, sizeof(rs->message), "UPDATE %d", uctx.count);
    #undef upd
    return DB_OK;
}

/* ─── Execute: DELETE ───────────────────────────────────────────────────── */

typedef struct {
    const table_schema_t *schema;
    const expr_t         *where;
    int64_t               keys[4096];
    int                   num_keys;
} delete_ctx_t;

static bool delete_scan_cb(int64_t key, const uint8_t *data, uint16_t len,
                            void *ctx_ptr) {
    delete_ctx_t *dctx = (delete_ctx_t *)ctx_ptr;

    row_t row;
    if (row_deserialize(dctx->schema, data, len, &row) != DB_OK) return true;

    bool match = true;
    if (dctx->where) {
        where_matches(dctx->where, dctx->schema, &row, &match);
    }

    if (match && dctx->num_keys < 4096) {
        dctx->keys[dctx->num_keys++] = key;
    }

    row_free(&row);
    return true;
}

static db_result_t exec_delete(exec_ctx_t *ctx, const stmt_t *stmt,
                                result_set_t *rs) {
    #define del (&stmt->delete_stmt)
    table_schema_t *schema = catalog_find_table(ctx->catalog, del->table);
    if (!schema) return DB_ERR_NOT_FOUND;

    btree_t bt;
    db_result_t rc = catalog_get_btree(ctx->catalog, del->table, &bt);
    if (rc != DB_OK) return rc;

    delete_ctx_t dctx = {
        .schema   = schema,
        .where    = del->where,
        .num_keys = 0,
    };

    btree_scan(&bt, INT64_MIN, INT64_MAX, delete_scan_cb, &dctx);

    int deleted = 0;
    for (int i = 0; i < dctx.num_keys; i++) {
        if (btree_delete(&bt, dctx.keys[i]) == DB_OK) deleted++;
    }

    if (btree_root(&bt) != schema->root_page) {
        catalog_sync_root(ctx->catalog, del->table, btree_root(&bt));
    }
    bp_flush_table(ctx->catalog->bp, del->table);

    rs->rows_affected = deleted;
    snprintf(rs->message, sizeof(rs->message), "DELETE %d", deleted);
    #undef del
    return DB_OK;
}

/* ─── Execute: transaction control ──────────────────────────────────────── */

static db_result_t exec_begin(exec_ctx_t *ctx, result_set_t *rs) {
    if (ctx->current_txn != 0) {
        snprintf(rs->message, sizeof(rs->message),
                 "ERROR: already in a transaction");
        return DB_ERR_TXN;
    }
    db_result_t rc = txn_begin(ctx->txn_mgr, &ctx->current_txn);
    if (rc != DB_OK) return rc;
    snprintf(rs->message, sizeof(rs->message), "BEGIN");
    return DB_OK;
}

static db_result_t exec_commit(exec_ctx_t *ctx, result_set_t *rs) {
    if (ctx->current_txn == 0) {
        snprintf(rs->message, sizeof(rs->message),
                 "ERROR: no active transaction");
        return DB_ERR_TXN;
    }
    db_result_t rc = txn_commit(ctx->txn_mgr, ctx->current_txn);
    if (rc != DB_OK) return rc;
    ctx->current_txn = 0;
    snprintf(rs->message, sizeof(rs->message), "COMMIT");
    return DB_OK;
}

static db_result_t exec_rollback(exec_ctx_t *ctx, result_set_t *rs) {
    if (ctx->current_txn == 0) {
        snprintf(rs->message, sizeof(rs->message),
                 "ERROR: no active transaction");
        return DB_ERR_TXN;
    }
    db_result_t rc = txn_rollback(ctx->txn_mgr, ctx->current_txn);
    if (rc != DB_OK) return rc;
    ctx->current_txn = 0;
    snprintf(rs->message, sizeof(rs->message), "ROLLBACK");
    return DB_OK;
}

/* ─── Main executor dispatch ────────────────────────────────────────────── */

db_result_t executor_exec(exec_ctx_t *ctx, const stmt_t *stmt, result_set_t *rs) {
    result_set_init(rs);

    switch (stmt->type) {
        case STMT_CREATE_TABLE: return exec_create_table(ctx, stmt, rs);
        case STMT_DROP_TABLE:   return exec_drop_table(ctx, stmt, rs);
        case STMT_INSERT:       return exec_insert(ctx, stmt, rs);
        case STMT_SELECT:       return exec_select(ctx, stmt, rs);
        case STMT_UPDATE:       return exec_update(ctx, stmt, rs);
        case STMT_DELETE:       return exec_delete(ctx, stmt, rs);
        case STMT_BEGIN:        return exec_begin(ctx, rs);
        case STMT_COMMIT:       return exec_commit(ctx, rs);
        case STMT_ROLLBACK:     return exec_rollback(ctx, rs);
    }

    snprintf(rs->message, sizeof(rs->message), "ERROR: unknown statement type");
    return DB_ERR_INVALID;
}
