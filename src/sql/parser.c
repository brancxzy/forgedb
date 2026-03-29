/*
 * parser.c — recursive descent SQL parser
 *
 * Consumes a token stream from the lexer and produces an AST (stmt_t / expr_t).
 * Grammar coverage:
 *   CREATE TABLE name (col_def, ...)
 *   DROP TABLE name
 *   INSERT INTO name VALUES (expr, ...)
 *   SELECT [DISTINCT] cols FROM name [WHERE expr] [ORDER BY ...] [LIMIT n]
 *   UPDATE name SET col=expr, ... [WHERE expr]
 *   DELETE FROM name [WHERE expr]
 *   BEGIN [TRANSACTION]
 *   COMMIT
 *   ROLLBACK
 */

#include <ctype.h>
#include "sql.h"

/* ─── Token helpers ─────────────────────────────────────────────────────── */

/* Advance to the next token */
static token_t advance(parser_t *p) {
    if (p->has_peek) {
        p->current  = p->peek;
        p->has_peek = false;
    } else {
        p->current = lexer_next(&p->lex);
    }
    return p->current;
}

/* Peek at the next token without consuming */
/* Check if the current token matches a type */
static bool check(parser_t *p, token_type_t type) {
    return p->current.type == type;
}

/* Consume the current token if it matches, otherwise set error */
static bool expect(parser_t *p, token_type_t type) {
    if (p->current.type == type) {
        advance(p);
        return true;
    }
    snprintf(p->error, sizeof(p->error),
             "expected token type %d, got %d at line %d",
             type, p->current.type, p->current.line);
    p->had_error = true;
    return false;
}

/* Copy a token's text into a buffer (NUL-terminated) */
static void token_to_str(const token_t *t, char *buf, int buf_size) {
    int len = t->len < buf_size - 1 ? t->len : buf_size - 1;
    memcpy(buf, t->start, len);
    buf[len] = '\0';
}

/* ─── Expression allocator ──────────────────────────────────────────────── */

static expr_t *alloc_expr(expr_type_t type) {
    expr_t *e = calloc(1, sizeof(expr_t));
    if (e) e->type = type;
    return e;
}

/* ─── Expression parser — recursive descent with precedence ─────────────── */

static expr_t *parse_expr(parser_t *p);
static expr_t *parse_or_expr(parser_t *p);
static expr_t *parse_and_expr(parser_t *p);
static expr_t *parse_comparison(parser_t *p);
static expr_t *parse_addition(parser_t *p);
static expr_t *parse_multiplication(parser_t *p);
static expr_t *parse_unary(parser_t *p);
static expr_t *parse_primary(parser_t *p);

static expr_t *parse_expr(parser_t *p) {
    return parse_or_expr(p);
}

static expr_t *parse_or_expr(parser_t *p) {
    expr_t *left = parse_and_expr(p);
    if (!left || p->had_error) return left;

    while (check(p, TOK_OR)) {
        advance(p);
        expr_t *right = parse_and_expr(p);
        if (!right) { expr_free(left); return NULL; }
        expr_t *node = alloc_expr(EXPR_BINARY_OP);
        node->binary.op    = BINOP_OR;
        node->binary.left  = left;
        node->binary.right = right;
        left = node;
    }
    return left;
}

static expr_t *parse_and_expr(parser_t *p) {
    expr_t *left = parse_comparison(p);
    if (!left || p->had_error) return left;

    while (check(p, TOK_AND)) {
        advance(p);
        expr_t *right = parse_comparison(p);
        if (!right) { expr_free(left); return NULL; }
        expr_t *node = alloc_expr(EXPR_BINARY_OP);
        node->binary.op    = BINOP_AND;
        node->binary.left  = left;
        node->binary.right = right;
        left = node;
    }
    return left;
}

static expr_t *parse_comparison(parser_t *p) {
    expr_t *left = parse_addition(p);
    if (!left || p->had_error) return left;

    /* Handle IS [NOT] NULL */
    if (check(p, TOK_IS)) {
        advance(p);
        bool is_not = false;
        if (check(p, TOK_NOT)) {
            is_not = true;
            advance(p);
        }
        if (!expect(p, TOK_NULL)) { expr_free(left); return NULL; }
        expr_t *node = alloc_expr(EXPR_IS_NULL);
        node->is_null.expr   = left;
        node->is_null.is_not = is_not;
        return node;
    }

    binop_t op;
    bool has_op = true;
    switch (p->current.type) {
        case TOK_EQ:   op = BINOP_EQ;   break;
        case TOK_NEQ:  op = BINOP_NEQ;  break;
        case TOK_LT:   op = BINOP_LT;   break;
        case TOK_GT:   op = BINOP_GT;   break;
        case TOK_LTE:  op = BINOP_LTE;  break;
        case TOK_GTE:  op = BINOP_GTE;  break;
        case TOK_LIKE: op = BINOP_LIKE; break;
        default: has_op = false; break;
    }

    if (has_op) {
        advance(p);
        expr_t *right = parse_addition(p);
        if (!right) { expr_free(left); return NULL; }
        expr_t *node = alloc_expr(EXPR_BINARY_OP);
        node->binary.op    = op;
        node->binary.left  = left;
        node->binary.right = right;
        return node;
    }

    return left;
}

static expr_t *parse_addition(parser_t *p) {
    expr_t *left = parse_multiplication(p);
    if (!left || p->had_error) return left;

    while (check(p, TOK_PLUS) || check(p, TOK_MINUS)) {
        binop_t op = check(p, TOK_PLUS) ? BINOP_ADD : BINOP_SUB;
        advance(p);
        expr_t *right = parse_multiplication(p);
        if (!right) { expr_free(left); return NULL; }
        expr_t *node = alloc_expr(EXPR_BINARY_OP);
        node->binary.op    = op;
        node->binary.left  = left;
        node->binary.right = right;
        left = node;
    }
    return left;
}

static expr_t *parse_multiplication(parser_t *p) {
    expr_t *left = parse_unary(p);
    if (!left || p->had_error) return left;

    while (check(p, TOK_STAR) || check(p, TOK_SLASH)) {
        binop_t op = check(p, TOK_STAR) ? BINOP_MUL : BINOP_DIV;
        advance(p);
        expr_t *right = parse_unary(p);
        if (!right) { expr_free(left); return NULL; }
        expr_t *node = alloc_expr(EXPR_BINARY_OP);
        node->binary.op    = op;
        node->binary.left  = left;
        node->binary.right = right;
        left = node;
    }
    return left;
}

static expr_t *parse_unary(parser_t *p) {
    if (check(p, TOK_NOT)) {
        advance(p);
        expr_t *operand = parse_unary(p);
        if (!operand) return NULL;
        expr_t *node = alloc_expr(EXPR_UNARY_OP);
        node->unary.op      = UNOP_NOT;
        node->unary.operand = operand;
        return node;
    }
    if (check(p, TOK_MINUS)) {
        advance(p);
        expr_t *operand = parse_unary(p);
        if (!operand) return NULL;
        expr_t *node = alloc_expr(EXPR_UNARY_OP);
        node->unary.op      = UNOP_NEG;
        node->unary.operand = operand;
        return node;
    }
    return parse_primary(p);
}

static expr_t *parse_primary(parser_t *p) {
    token_t tok = p->current;

    switch (tok.type) {
        case TOK_INT_LIT: {
            expr_t *e = alloc_expr(EXPR_INT_LIT);
            e->ival = tok.ival;
            advance(p);
            return e;
        }
        case TOK_FLOAT_LIT: {
            expr_t *e = alloc_expr(EXPR_FLOAT_LIT);
            e->fval = tok.fval;
            advance(p);
            return e;
        }
        case TOK_STRING_LIT: {
            expr_t *e = alloc_expr(EXPR_STRING_LIT);
            e->sval.str = malloc(tok.len + 1);
            memcpy(e->sval.str, tok.start, tok.len);
            e->sval.str[tok.len] = '\0';
            e->sval.len = tok.len;
            advance(p);
            return e;
        }
        case TOK_TRUE: {
            expr_t *e = alloc_expr(EXPR_BOOL_LIT);
            e->ival = 1;
            advance(p);
            return e;
        }
        case TOK_FALSE: {
            expr_t *e = alloc_expr(EXPR_BOOL_LIT);
            e->ival = 0;
            advance(p);
            return e;
        }
        case TOK_NULL: {
            expr_t *e = alloc_expr(EXPR_NULL_LIT);
            advance(p);
            return e;
        }
        case TOK_STAR: {
            expr_t *e = alloc_expr(EXPR_STAR);
            advance(p);
            return e;
        }
        case TOK_LPAREN: {
            advance(p);  /* skip '(' */
            expr_t *e = parse_expr(p);
            if (!e) return NULL;
            if (!expect(p, TOK_RPAREN)) { expr_free(e); return NULL; }
            return e;
        }
        case TOK_IDENT: {
            expr_t *e = alloc_expr(EXPR_COLUMN_REF);
            token_to_str(&tok, e->col_ref.col, MAX_COLUMN_NAME);
            e->col_ref.table[0] = '\0';
            advance(p);
            /* Check for table.column */
            if (check(p, TOK_DOT)) {
                advance(p);
                /* Move col to table, read new col */
                strncpy(e->col_ref.table, e->col_ref.col, MAX_TABLE_NAME - 1);
                if (check(p, TOK_IDENT)) {
                    token_to_str(&p->current, e->col_ref.col, MAX_COLUMN_NAME);
                    advance(p);
                }
            }
            return e;
        }
        default:
            snprintf(p->error, sizeof(p->error),
                     "unexpected token type %d at line %d",
                     tok.type, tok.line);
            p->had_error = true;
            return NULL;
    }
}

/* ─── Statement parsers ─────────────────────────────────────────────────── */

static stmt_t *alloc_stmt(stmt_type_t type) {
    stmt_t *s = calloc(1, sizeof(stmt_t));
    if (s) s->type = type;
    return s;
}

/* Parse: CREATE TABLE name (col_def, ...) */
static stmt_t *parse_create_table(parser_t *p) {
    advance(p);  /* consume TABLE */
    stmt_t *s = alloc_stmt(STMT_CREATE_TABLE);

    if (!check(p, TOK_IDENT)) {
        snprintf(p->error, sizeof(p->error), "expected table name");
        p->had_error = true;
        free(s);
        return NULL;
    }
    token_to_str(&p->current, s->create_table.name, MAX_TABLE_NAME);
    advance(p);

    if (!expect(p, TOK_LPAREN)) { free(s); return NULL; }

    int ncols = 0;
    while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
        if (ncols >= MAX_COLUMNS) {
            snprintf(p->error, sizeof(p->error), "too many columns");
            p->had_error = true;
            free(s);
            return NULL;
        }

        col_def_node_t *col = &s->create_table.cols[ncols];

        /* Column name */
        if (!check(p, TOK_IDENT)) {
            snprintf(p->error, sizeof(p->error), "expected column name");
            p->had_error = true;
            free(s);
            return NULL;
        }
        token_to_str(&p->current, col->name, MAX_COLUMN_NAME);
        advance(p);

        /* Column type */
        switch (p->current.type) {
            case TOK_INTEGER_KW: col->type = TYPE_INTEGER; break;
            case TOK_FLOAT_KW:   col->type = TYPE_FLOAT;   break;
            case TOK_TEXT_KW:    col->type = TYPE_TEXT;    break;
            case TOK_BOOLEAN_KW: col->type = TYPE_BOOLEAN; break;
            default:
                snprintf(p->error, sizeof(p->error),
                         "expected type keyword, got token %d", p->current.type);
                p->had_error = true;
                free(s);
                return NULL;
        }
        advance(p);

        /* Optional constraints: PRIMARY KEY, NOT NULL */
        col->primary_key = false;
        col->not_null    = false;
        while (check(p, TOK_PRIMARY) || check(p, TOK_NOT)) {
            if (check(p, TOK_PRIMARY)) {
                advance(p);
                if (check(p, TOK_KEY)) advance(p);
                col->primary_key = true;
                col->not_null    = true;
            } else if (check(p, TOK_NOT)) {
                advance(p);
                if (check(p, TOK_NULL)) advance(p);
                col->not_null = true;
            }
        }

        ncols++;
        if (check(p, TOK_COMMA)) advance(p);
    }

    s->create_table.num_cols = ncols;
    if (!expect(p, TOK_RPAREN)) { free(s); return NULL; }
    return s;
}

/* Parse: DROP TABLE name */
static stmt_t *parse_drop_table(parser_t *p) {
    advance(p);  /* consume TABLE */
    stmt_t *s = alloc_stmt(STMT_DROP_TABLE);

    if (!check(p, TOK_IDENT)) {
        snprintf(p->error, sizeof(p->error), "expected table name");
        p->had_error = true;
        free(s);
        return NULL;
    }
    token_to_str(&p->current, s->drop_table.name, MAX_TABLE_NAME);
    advance(p);
    return s;
}

/* Parse: INSERT INTO table VALUES (expr, ...) */
static stmt_t *parse_insert(parser_t *p) {
    if (check(p, TOK_INTO)) advance(p);
    stmt_t *s = alloc_stmt(STMT_INSERT);

    if (!check(p, TOK_IDENT)) {
        snprintf(p->error, sizeof(p->error), "expected table name");
        p->had_error = true;
        free(s);
        return NULL;
    }
    token_to_str(&p->current, s->insert.table, MAX_TABLE_NAME);
    advance(p);

    if (!expect(p, TOK_VALUES)) { stmt_free(s); return NULL; }
    if (!expect(p, TOK_LPAREN)) { stmt_free(s); return NULL; }

    int nvals = 0;
    while (!check(p, TOK_RPAREN) && !check(p, TOK_EOF)) {
        if (nvals >= MAX_COLUMNS) {
            snprintf(p->error, sizeof(p->error), "too many values");
            p->had_error = true;
            stmt_free(s);
            return NULL;
        }
        s->insert.values[nvals] = parse_expr(p);
        if (p->had_error) { stmt_free(s); return NULL; }
        nvals++;
        if (check(p, TOK_COMMA)) advance(p);
    }

    s->insert.num_values = nvals;
    if (!expect(p, TOK_RPAREN)) { stmt_free(s); return NULL; }
    return s;
}

/* Parse: SELECT [DISTINCT] cols FROM table [WHERE ...] [ORDER BY ...] [LIMIT n] */
static stmt_t *parse_select(parser_t *p) {
    stmt_t *s = alloc_stmt(STMT_SELECT);
    s->select.limit = -1;

    /* DISTINCT */
    if (check(p, TOK_DISTINCT)) {
        s->select.distinct = true;
        advance(p);
    }

    /* Column list */
    int ncols = 0;
    if (check(p, TOK_STAR)) {
        s->select.star = true;
        s->select.cols[0].expr = parse_expr(p);
        ncols = 1;
    } else {
        while (!check(p, TOK_FROM) && !check(p, TOK_EOF)) {
            if (ncols >= MAX_COLUMNS) break;
            s->select.cols[ncols].expr = parse_expr(p);
            if (p->had_error) { stmt_free(s); return NULL; }
            s->select.cols[ncols].alias[0] = '\0';
            ncols++;
            if (check(p, TOK_COMMA)) advance(p);
            else break;
        }
    }
    s->select.num_cols = ncols;

    /* FROM */
    if (!expect(p, TOK_FROM)) { stmt_free(s); return NULL; }
    if (!check(p, TOK_IDENT)) {
        snprintf(p->error, sizeof(p->error), "expected table name");
        p->had_error = true;
        stmt_free(s);
        return NULL;
    }
    token_to_str(&p->current, s->select.table, MAX_TABLE_NAME);
    advance(p);

    /* WHERE */
    if (check(p, TOK_WHERE)) {
        advance(p);
        s->select.where = parse_expr(p);
        if (p->had_error) { stmt_free(s); return NULL; }
    }

    /* ORDER BY */
    if (check(p, TOK_ORDER)) {
        advance(p);
        if (!expect(p, TOK_BY)) { stmt_free(s); return NULL; }

        int norder = 0;
        while (norder < MAX_COLUMNS) {
            s->select.order_by[norder].expr = parse_expr(p);
            if (p->had_error) { stmt_free(s); return NULL; }
            s->select.order_by[norder].ascending = true;
            if (check(p, TOK_ASC)) {
                advance(p);
            } else if (check(p, TOK_DESC)) {
                s->select.order_by[norder].ascending = false;
                advance(p);
            }
            norder++;
            if (check(p, TOK_COMMA)) advance(p);
            else break;
        }
        s->select.num_order_by = norder;
    }

    /* LIMIT */
    if (check(p, TOK_LIMIT)) {
        advance(p);
        if (!check(p, TOK_INT_LIT)) {
            snprintf(p->error, sizeof(p->error), "expected integer after LIMIT");
            p->had_error = true;
            stmt_free(s);
            return NULL;
        }
        s->select.limit = (int)p->current.ival;
        advance(p);
    }

    return s;
}

/* Parse: UPDATE table SET col=expr, ... [WHERE expr] */
static stmt_t *parse_update(parser_t *p) {
    stmt_t *s = alloc_stmt(STMT_UPDATE);

    if (!check(p, TOK_IDENT)) {
        snprintf(p->error, sizeof(p->error), "expected table name");
        p->had_error = true;
        free(s);
        return NULL;
    }
    token_to_str(&p->current, s->update.table, MAX_TABLE_NAME);
    advance(p);

    if (!expect(p, TOK_SET)) { stmt_free(s); return NULL; }

    int nassign = 0;
    while (nassign < MAX_COLUMNS) {
        if (!check(p, TOK_IDENT)) break;
        token_to_str(&p->current, s->update.assignments[nassign].col,
                     MAX_COLUMN_NAME);
        advance(p);
        if (!expect(p, TOK_EQ)) { stmt_free(s); return NULL; }
        s->update.assignments[nassign].value = parse_expr(p);
        if (p->had_error) { stmt_free(s); return NULL; }
        nassign++;
        if (check(p, TOK_COMMA)) advance(p);
        else break;
    }
    s->update.num_assignments = nassign;

    if (check(p, TOK_WHERE)) {
        advance(p);
        s->update.where = parse_expr(p);
        if (p->had_error) { stmt_free(s); return NULL; }
    }

    return s;
}

/* Parse: DELETE FROM table [WHERE expr] */
static stmt_t *parse_delete(parser_t *p) {
    if (!expect(p, TOK_FROM)) { return NULL; }
    stmt_t *s = alloc_stmt(STMT_DELETE);

    if (!check(p, TOK_IDENT)) {
        snprintf(p->error, sizeof(p->error), "expected table name");
        p->had_error = true;
        free(s);
        return NULL;
    }
    token_to_str(&p->current, s->delete_stmt.table, MAX_TABLE_NAME);
    advance(p);

    if (check(p, TOK_WHERE)) {
        advance(p);
        s->delete_stmt.where = parse_expr(p);
        if (p->had_error) { stmt_free(s); return NULL; }
    }

    return s;
}

/* ─── Public API ────────────────────────────────────────────────────────── */

void parser_init(parser_t *p, const char *src) {
    lexer_init(&p->lex, src);
    p->has_peek  = false;
    p->had_error = false;
    p->error[0]  = '\0';
    advance(p);  /* prime the first token */
}

/*
 * parser_parse — parse one SQL statement and return a heap-allocated AST.
 * Returns NULL on error; check p->error for the message.
 */
stmt_t *parser_parse(parser_t *p) {
    if (p->had_error) return NULL;

    /* Skip leading semicolons */
    while (check(p, TOK_SEMICOLON)) advance(p);
    if (check(p, TOK_EOF)) return NULL;

    stmt_t *s = NULL;

    switch (p->current.type) {
        case TOK_CREATE:
            advance(p);
            if (check(p, TOK_TABLE)) {
                s = parse_create_table(p);
            } else {
                snprintf(p->error, sizeof(p->error), "expected TABLE after CREATE");
                p->had_error = true;
            }
            break;
        case TOK_DROP:
            advance(p);
            if (check(p, TOK_TABLE)) {
                s = parse_drop_table(p);
            } else {
                snprintf(p->error, sizeof(p->error), "expected TABLE after DROP");
                p->had_error = true;
            }
            break;
        case TOK_INSERT:
            advance(p);
            s = parse_insert(p);
            break;
        case TOK_SELECT:
            advance(p);
            s = parse_select(p);
            break;
        case TOK_UPDATE:
            advance(p);
            s = parse_update(p);
            break;
        case TOK_DELETE:
            advance(p);
            s = parse_delete(p);
            break;
        case TOK_BEGIN:
            advance(p);
            s = alloc_stmt(STMT_BEGIN);
            if (check(p, TOK_TRANSACTION)) advance(p);
            break;
        case TOK_COMMIT:
            advance(p);
            s = alloc_stmt(STMT_COMMIT);
            break;
        case TOK_ROLLBACK:
            advance(p);
            s = alloc_stmt(STMT_ROLLBACK);
            break;
        default:
            snprintf(p->error, sizeof(p->error),
                     "unexpected token at start of statement: type %d",
                     p->current.type);
            p->had_error = true;
            break;
    }

    /* Consume trailing semicolon if present */
    if (s && check(p, TOK_SEMICOLON)) advance(p);

    return s;
}

/* ─── Memory management ─────────────────────────────────────────────────── */

void expr_free(expr_t *e) {
    if (!e) return;

    switch (e->type) {
        case EXPR_STRING_LIT:
            free(e->sval.str);
            break;
        case EXPR_BINARY_OP:
            expr_free(e->binary.left);
            expr_free(e->binary.right);
            break;
        case EXPR_UNARY_OP:
            expr_free(e->unary.operand);
            break;
        case EXPR_IS_NULL:
            expr_free(e->is_null.expr);
            break;
        default:
            break;
    }
    free(e);
}

void stmt_free(stmt_t *s) {
    if (!s) return;

    switch (s->type) {
        case STMT_INSERT:
            for (int i = 0; i < s->insert.num_values; i++)
                expr_free(s->insert.values[i]);
            break;
        case STMT_SELECT:
            for (int i = 0; i < s->select.num_cols; i++)
                expr_free(s->select.cols[i].expr);
            if (s->select.where) expr_free(s->select.where);
            for (int i = 0; i < s->select.num_order_by; i++)
                expr_free(s->select.order_by[i].expr);
            break;
        case STMT_UPDATE:
            for (int i = 0; i < s->update.num_assignments; i++)
                expr_free(s->update.assignments[i].value);
            if (s->update.where) expr_free(s->update.where);
            break;
        case STMT_DELETE:
            if (s->delete_stmt.where) expr_free(s->delete_stmt.where);
            break;
        default:
            break;
    }
    free(s);
}

/* ─── Debug printing ────────────────────────────────────────────────────── */

static const char *binop_str(binop_t op) {
    switch (op) {
        case BINOP_EQ:   return "=";
        case BINOP_NEQ:  return "!=";
        case BINOP_LT:   return "<";
        case BINOP_GT:   return ">";
        case BINOP_LTE:  return "<=";
        case BINOP_GTE:  return ">=";
        case BINOP_AND:  return "AND";
        case BINOP_OR:   return "OR";
        case BINOP_ADD:  return "+";
        case BINOP_SUB:  return "-";
        case BINOP_MUL:  return "*";
        case BINOP_DIV:  return "/";
        case BINOP_LIKE: return "LIKE";
    }
    return "?";
}

void expr_print(const expr_t *e) {
    if (!e) { printf("NULL"); return; }

    switch (e->type) {
        case EXPR_INT_LIT:
            printf("%lld", (long long)e->ival);
            break;
        case EXPR_FLOAT_LIT:
            printf("%g", e->fval);
            break;
        case EXPR_STRING_LIT:
            printf("'%s'", e->sval.str);
            break;
        case EXPR_BOOL_LIT:
            printf("%s", e->ival ? "TRUE" : "FALSE");
            break;
        case EXPR_NULL_LIT:
            printf("NULL");
            break;
        case EXPR_COLUMN_REF:
            if (e->col_ref.table[0])
                printf("%s.%s", e->col_ref.table, e->col_ref.col);
            else
                printf("%s", e->col_ref.col);
            break;
        case EXPR_BINARY_OP:
            printf("(");
            expr_print(e->binary.left);
            printf(" %s ", binop_str(e->binary.op));
            expr_print(e->binary.right);
            printf(")");
            break;
        case EXPR_UNARY_OP:
            printf("(%s ", e->unary.op == UNOP_NOT ? "NOT" : "-");
            expr_print(e->unary.operand);
            printf(")");
            break;
        case EXPR_IS_NULL:
            printf("(");
            expr_print(e->is_null.expr);
            printf(" IS %sNULL)", e->is_null.is_not ? "NOT " : "");
            break;
        case EXPR_STAR:
            printf("*");
            break;
    }
}

void stmt_print(const stmt_t *s) {
    if (!s) { printf("(null stmt)\n"); return; }

    switch (s->type) {
        case STMT_CREATE_TABLE:
            printf("CREATE TABLE %s (", s->create_table.name);
            for (int i = 0; i < s->create_table.num_cols; i++) {
                if (i > 0) printf(", ");
                printf("%s %s", s->create_table.cols[i].name,
                       type_name(s->create_table.cols[i].type));
                if (s->create_table.cols[i].primary_key) printf(" PRIMARY KEY");
                if (s->create_table.cols[i].not_null &&
                    !s->create_table.cols[i].primary_key) printf(" NOT NULL");
            }
            printf(")\n");
            break;
        case STMT_DROP_TABLE:
            printf("DROP TABLE %s\n", s->drop_table.name);
            break;
        case STMT_INSERT:
            printf("INSERT INTO %s VALUES (", s->insert.table);
            for (int i = 0; i < s->insert.num_values; i++) {
                if (i > 0) printf(", ");
                expr_print(s->insert.values[i]);
            }
            printf(")\n");
            break;
        case STMT_SELECT:
            printf("SELECT ");
            if (s->select.distinct) printf("DISTINCT ");
            if (s->select.star) printf("*");
            else {
                for (int i = 0; i < s->select.num_cols; i++) {
                    if (i > 0) printf(", ");
                    expr_print(s->select.cols[i].expr);
                }
            }
            printf(" FROM %s", s->select.table);
            if (s->select.where) {
                printf(" WHERE ");
                expr_print(s->select.where);
            }
            printf("\n");
            break;
        case STMT_UPDATE:
            printf("UPDATE %s SET ...\n", s->update.table);
            break;
        case STMT_DELETE:
            printf("DELETE FROM %s\n", s->delete_stmt.table);
            break;
        case STMT_BEGIN:    printf("BEGIN\n");    break;
        case STMT_COMMIT:   printf("COMMIT\n");   break;
        case STMT_ROLLBACK: printf("ROLLBACK\n"); break;
    }
}
