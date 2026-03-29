/*
 * sql.h — lexer tokens, AST node types, and parser declarations
 *
 * The SQL front end is a classic two-phase pipeline:
 *   source text  →  [lexer]  →  token stream  →  [parser]  →  AST
 *
 * Supported statements:
 *   CREATE TABLE, DROP TABLE, INSERT INTO, SELECT, UPDATE, DELETE,
 *   BEGIN, COMMIT, ROLLBACK
 *
 * Supported expressions:
 *   literals (INTEGER, FLOAT, TEXT, BOOLEAN, NULL)
 *   column references
 *   binary ops: = != < > <= >= AND OR + - * /
 *   unary ops:  NOT  -
 *   IS NULL / IS NOT NULL
 */

#ifndef FORGEDB_SQL_H
#define FORGEDB_SQL_H

#include "common.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * TOKENS
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef enum {
    /* literals */
    TOK_INT_LIT,      /* 42                */
    TOK_FLOAT_LIT,    /* 3.14              */
    TOK_STRING_LIT,   /* 'hello'           */
    TOK_TRUE,         /* TRUE              */
    TOK_FALSE,        /* FALSE             */
    TOK_NULL,         /* NULL              */

    /* identifiers */
    TOK_IDENT,        /* table_name, col   */

    /* keywords — DDL */
    TOK_CREATE,
    TOK_TABLE,
    TOK_DROP,
    TOK_INDEX,
    TOK_ON,

    /* keywords — DML */
    TOK_INSERT,
    TOK_INTO,
    TOK_VALUES,
    TOK_SELECT,
    TOK_FROM,
    TOK_WHERE,
    TOK_UPDATE,
    TOK_SET,
    TOK_DELETE,
    TOK_DISTINCT,
    TOK_ORDER,
    TOK_BY,
    TOK_ASC,
    TOK_DESC,
    TOK_LIMIT,

    /* keywords — transactions */
    TOK_BEGIN,
    TOK_COMMIT,
    TOK_ROLLBACK,
    TOK_TRANSACTION,

    /* type keywords */
    TOK_INTEGER_KW,
    TOK_FLOAT_KW,
    TOK_TEXT_KW,
    TOK_BOOLEAN_KW,

    /* constraints */
    TOK_PRIMARY,
    TOK_KEY,
    TOK_NOT,

    /* operators */
    TOK_EQ,           /* =  */
    TOK_NEQ,          /* != */
    TOK_LT,           /* <  */
    TOK_GT,           /* >  */
    TOK_LTE,          /* <= */
    TOK_GTE,          /* >= */
    TOK_PLUS,         /* +  */
    TOK_MINUS,        /* -  */
    TOK_STAR,         /* *  */
    TOK_SLASH,        /* /  */
    TOK_AND,          /* AND */
    TOK_OR,           /* OR  */
    TOK_IS,           /* IS  */
    TOK_LIKE,         /* LIKE */

    /* punctuation */
    TOK_LPAREN,       /* ( */
    TOK_RPAREN,       /* ) */
    TOK_COMMA,        /* , */
    TOK_SEMICOLON,    /* ; */
    TOK_DOT,          /* . */

    /* control */
    TOK_EOF,
    TOK_UNKNOWN,
} token_type_t;

typedef struct {
    token_type_t type;
    /* For TOK_IDENT and TOK_STRING_LIT the text is a pointer into the
     * original source buffer — it is NOT NUL-terminated; use .len. */
    const char  *start;
    int          len;
    /* For numeric literals the value is pre-parsed */
    int64_t      ival;
    double       fval;
    int          line;
} token_t;

/* ═══════════════════════════════════════════════════════════════════════════
 * LEXER
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef struct {
    const char *src;       /* source string being tokenized        */
    int         pos;       /* current position in src              */
    int         len;       /* length of src (not including NUL)    */
    int         line;      /* current line number (1-based)        */
    char        error[256];
} lexer_t;

void    lexer_init(lexer_t *lex, const char *src);
token_t lexer_next(lexer_t *lex);
token_t lexer_peek(lexer_t *lex);

/* ═══════════════════════════════════════════════════════════════════════════
 * AST — expression nodes
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef enum {
    EXPR_INT_LIT,
    EXPR_FLOAT_LIT,
    EXPR_STRING_LIT,
    EXPR_BOOL_LIT,
    EXPR_NULL_LIT,
    EXPR_COLUMN_REF,   /* a column name (possibly table.column) */
    EXPR_BINARY_OP,
    EXPR_UNARY_OP,
    EXPR_IS_NULL,      /* expr IS [NOT] NULL */
    EXPR_STAR,         /* SELECT *           */
} expr_type_t;

typedef enum {
    BINOP_EQ, BINOP_NEQ, BINOP_LT, BINOP_GT, BINOP_LTE, BINOP_GTE,
    BINOP_AND, BINOP_OR,
    BINOP_ADD, BINOP_SUB, BINOP_MUL, BINOP_DIV,
    BINOP_LIKE,
} binop_t;

typedef enum {
    UNOP_NOT,
    UNOP_NEG,
} unop_t;

/* Forward declaration so expr_t can reference itself */
typedef struct expr_s expr_t;

struct expr_s {
    expr_type_t type;
    union {
        int64_t      ival;        /* EXPR_INT_LIT, EXPR_BOOL_LIT */
        double       fval;        /* EXPR_FLOAT_LIT              */
        struct {
            char    *str;         /* heap-allocated, NUL-term.   */
            int      len;
        } sval;                   /* EXPR_STRING_LIT             */
        struct {
            char     table[MAX_TABLE_NAME];   /* may be empty     */
            char     col[MAX_COLUMN_NAME];
        } col_ref;                /* EXPR_COLUMN_REF             */
        struct {
            binop_t  op;
            expr_t  *left;
            expr_t  *right;
        } binary;                 /* EXPR_BINARY_OP              */
        struct {
            unop_t   op;
            expr_t  *operand;
        } unary;                  /* EXPR_UNARY_OP               */
        struct {
            expr_t  *expr;
            bool     is_not;      /* TRUE → IS NOT NULL          */
        } is_null;                /* EXPR_IS_NULL                */
    };
};

/* ═══════════════════════════════════════════════════════════════════════════
 * AST — statement nodes
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef enum {
    STMT_CREATE_TABLE,
    STMT_DROP_TABLE,
    STMT_INSERT,
    STMT_SELECT,
    STMT_UPDATE,
    STMT_DELETE,
    STMT_BEGIN,
    STMT_COMMIT,
    STMT_ROLLBACK,
} stmt_type_t;

/* Column definition inside CREATE TABLE */
typedef struct {
    char        name[MAX_COLUMN_NAME];
    data_type_t type;
    bool        primary_key;
    bool        not_null;
} col_def_node_t;

/* One assignment in UPDATE SET */
typedef struct {
    char    col[MAX_COLUMN_NAME];
    expr_t *value;
} assign_t;

/* SELECT column list item */
typedef struct {
    expr_t *expr;
    char    alias[MAX_COLUMN_NAME];   /* optional AS alias */
} select_col_t;

/* ORDER BY item */
typedef struct {
    expr_t *expr;
    bool    ascending;
} order_by_t;

typedef struct {
    stmt_type_t type;
    union {
        /* CREATE TABLE */
        struct {
            char          name[MAX_TABLE_NAME];
            col_def_node_t cols[MAX_COLUMNS];
            int            num_cols;
        } create_table;

        /* DROP TABLE */
        struct {
            char name[MAX_TABLE_NAME];
        } drop_table;

        /* INSERT INTO table VALUES (...) */
        struct {
            char    table[MAX_TABLE_NAME];
            expr_t *values[MAX_COLUMNS];
            int     num_values;
        } insert;

        /* SELECT [DISTINCT] cols FROM table [WHERE expr] [ORDER BY] [LIMIT] */
        struct {
            char         table[MAX_TABLE_NAME];
            select_col_t cols[MAX_COLUMNS + 1];  /* +1 for STAR */
            int          num_cols;
            bool         star;                   /* SELECT *    */
            bool         distinct;
            expr_t      *where;
            order_by_t   order_by[MAX_COLUMNS];
            int          num_order_by;
            int          limit;                  /* -1 = no limit */
        } select;

        /* UPDATE table SET col=expr [WHERE expr] */
        struct {
            char      table[MAX_TABLE_NAME];
            assign_t  assignments[MAX_COLUMNS];
            int       num_assignments;
            expr_t   *where;
        } update;

        /* DELETE FROM table [WHERE expr] */
        struct {
            char    table[MAX_TABLE_NAME];
            expr_t *where;
        } delete_stmt;
    };
} stmt_t;

/* ═══════════════════════════════════════════════════════════════════════════
 * PARSER
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef struct {
    lexer_t  lex;
    token_t  current;    /* token at the front of the lookahead  */
    token_t  peek;       /* one-token lookahead buffer           */
    bool     has_peek;
    char     error[512];
    bool     had_error;
} parser_t;

void     parser_init(parser_t *p, const char *src);
stmt_t  *parser_parse(parser_t *p);        /* parse one statement */
void     stmt_free(stmt_t *s);
void     expr_free(expr_t *e);

/* Dump helpers (for debugging) */
void     stmt_print(const stmt_t *s);
void     expr_print(const expr_t *e);

#endif /* FORGEDB_SQL_H */
