/*
 * lexer.c — hand-written SQL tokenizer
 *
 * Scans a source string left-to-right, producing one token at a time.
 * Case-insensitive keyword matching.  Single-quoted strings.  Handles
 * integer and float literals, comparison operators, and all punctuation
 * tokens defined in sql.h.
 */

#include <ctype.h>
#include "sql.h"

/* ─── Keyword table ─────────────────────────────────────────────────────── */

typedef struct {
    const char   *word;
    token_type_t  type;
} keyword_entry_t;

static const keyword_entry_t keywords[] = {
    {"CREATE",      TOK_CREATE},
    {"TABLE",       TOK_TABLE},
    {"DROP",        TOK_DROP},
    {"INDEX",       TOK_INDEX},
    {"ON",          TOK_ON},
    {"INSERT",      TOK_INSERT},
    {"INTO",        TOK_INTO},
    {"VALUES",      TOK_VALUES},
    {"SELECT",      TOK_SELECT},
    {"FROM",        TOK_FROM},
    {"WHERE",       TOK_WHERE},
    {"UPDATE",      TOK_UPDATE},
    {"SET",         TOK_SET},
    {"DELETE",      TOK_DELETE},
    {"DISTINCT",    TOK_DISTINCT},
    {"ORDER",       TOK_ORDER},
    {"BY",          TOK_BY},
    {"ASC",         TOK_ASC},
    {"DESC",        TOK_DESC},
    {"LIMIT",       TOK_LIMIT},
    {"BEGIN",       TOK_BEGIN},
    {"COMMIT",      TOK_COMMIT},
    {"ROLLBACK",    TOK_ROLLBACK},
    {"TRANSACTION", TOK_TRANSACTION},
    {"INTEGER",     TOK_INTEGER_KW},
    {"INT",         TOK_INTEGER_KW},
    {"FLOAT",       TOK_FLOAT_KW},
    {"DOUBLE",      TOK_FLOAT_KW},
    {"REAL",        TOK_FLOAT_KW},
    {"TEXT",        TOK_TEXT_KW},
    {"VARCHAR",     TOK_TEXT_KW},
    {"BOOLEAN",     TOK_BOOLEAN_KW},
    {"BOOL",        TOK_BOOLEAN_KW},
    {"PRIMARY",     TOK_PRIMARY},
    {"KEY",         TOK_KEY},
    {"NOT",         TOK_NOT},
    {"AND",         TOK_AND},
    {"OR",          TOK_OR},
    {"IS",          TOK_IS},
    {"LIKE",        TOK_LIKE},
    {"TRUE",        TOK_TRUE},
    {"FALSE",       TOK_FALSE},
    {"NULL",        TOK_NULL},
    {NULL, TOK_UNKNOWN}
};

/* ─── Helper: case-insensitive keyword lookup ───────────────────────────── */

static token_type_t lookup_keyword(const char *start, int len) {
    for (int i = 0; keywords[i].word != NULL; i++) {
        const char *kw = keywords[i].word;
        int kw_len = (int)strlen(kw);
        if (kw_len != len) continue;

        bool match = true;
        for (int j = 0; j < len; j++) {
            if (toupper((unsigned char)start[j]) != kw[j]) {
                match = false;
                break;
            }
        }
        if (match) return keywords[i].type;
    }
    return TOK_IDENT;
}

/* ─── Lexer state ───────────────────────────────────────────────────────── */

void lexer_init(lexer_t *lex, const char *src) {
    lex->src  = src;
    lex->pos  = 0;
    lex->len  = (int)strlen(src);
    lex->line = 1;
    lex->error[0] = '\0';
}

/* Advance past whitespace and comments */
static void skip_whitespace(lexer_t *lex) {
    while (lex->pos < lex->len) {
        char c = lex->src[lex->pos];
        if (c == '\n') {
            lex->line++;
            lex->pos++;
        } else if (isspace((unsigned char)c)) {
            lex->pos++;
        } else if (c == '-' && lex->pos + 1 < lex->len &&
                   lex->src[lex->pos + 1] == '-') {
            /* Single-line comment: skip to end of line */
            lex->pos += 2;
            while (lex->pos < lex->len && lex->src[lex->pos] != '\n')
                lex->pos++;
        } else {
            break;
        }
    }
}

/* ─── Produce the next token ────────────────────────────────────────────── */

token_t lexer_next(lexer_t *lex) {
    skip_whitespace(lex);

    token_t tok = {0};
    tok.line = lex->line;

    /* End of input */
    if (lex->pos >= lex->len) {
        tok.type  = TOK_EOF;
        tok.start = lex->src + lex->pos;
        tok.len   = 0;
        return tok;
    }

    const char *src = lex->src;
    int start = lex->pos;
    char c = src[start];
    tok.start = src + start;

    /* ── Single-character punctuation / operators ─────────────────────── */
    switch (c) {
        case '(': tok.type = TOK_LPAREN;    tok.len = 1; lex->pos++; return tok;
        case ')': tok.type = TOK_RPAREN;    tok.len = 1; lex->pos++; return tok;
        case ',': tok.type = TOK_COMMA;     tok.len = 1; lex->pos++; return tok;
        case ';': tok.type = TOK_SEMICOLON; tok.len = 1; lex->pos++; return tok;
        case '.': tok.type = TOK_DOT;       tok.len = 1; lex->pos++; return tok;
        case '+': tok.type = TOK_PLUS;      tok.len = 1; lex->pos++; return tok;
        case '-': tok.type = TOK_MINUS;     tok.len = 1; lex->pos++; return tok;
        case '*': tok.type = TOK_STAR;      tok.len = 1; lex->pos++; return tok;
        case '/': tok.type = TOK_SLASH;     tok.len = 1; lex->pos++; return tok;
        default: break;
    }

    /* ── Multi-character operators ────────────────────────────────────── */
    if (c == '=' ) {
        tok.type = TOK_EQ;  tok.len = 1; lex->pos++; return tok;
    }
    if (c == '!' && lex->pos + 1 < lex->len && src[lex->pos + 1] == '=') {
        tok.type = TOK_NEQ; tok.len = 2; lex->pos += 2; return tok;
    }
    if (c == '<' && lex->pos + 1 < lex->len && src[lex->pos + 1] == '=') {
        tok.type = TOK_LTE; tok.len = 2; lex->pos += 2; return tok;
    }
    if (c == '<' && lex->pos + 1 < lex->len && src[lex->pos + 1] == '>') {
        tok.type = TOK_NEQ; tok.len = 2; lex->pos += 2; return tok;
    }
    if (c == '<') {
        tok.type = TOK_LT;  tok.len = 1; lex->pos++; return tok;
    }
    if (c == '>' && lex->pos + 1 < lex->len && src[lex->pos + 1] == '=') {
        tok.type = TOK_GTE; tok.len = 2; lex->pos += 2; return tok;
    }
    if (c == '>') {
        tok.type = TOK_GT;  tok.len = 1; lex->pos++; return tok;
    }

    /* ── String literal (single-quoted) ──────────────────────────────── */
    if (c == '\'') {
        lex->pos++;  /* skip opening quote */
        int str_start = lex->pos;
        while (lex->pos < lex->len) {
            if (src[lex->pos] == '\'' && lex->pos + 1 < lex->len &&
                src[lex->pos + 1] == '\'') {
                /* Escaped single quote — skip both */
                lex->pos += 2;
                continue;
            }
            if (src[lex->pos] == '\'') break;
            if (src[lex->pos] == '\n') lex->line++;
            lex->pos++;
        }
        tok.type  = TOK_STRING_LIT;
        tok.start = src + str_start;
        tok.len   = lex->pos - str_start;
        if (lex->pos < lex->len) lex->pos++;  /* skip closing quote */
        return tok;
    }

    /* ── Numeric literal (integer or float) ──────────────────────────── */
    if (isdigit((unsigned char)c)) {
        bool is_float = false;
        while (lex->pos < lex->len && isdigit((unsigned char)src[lex->pos]))
            lex->pos++;
        if (lex->pos < lex->len && src[lex->pos] == '.') {
            is_float = true;
            lex->pos++;
            while (lex->pos < lex->len && isdigit((unsigned char)src[lex->pos]))
                lex->pos++;
        }
        tok.len = lex->pos - start;
        if (is_float) {
            tok.type = TOK_FLOAT_LIT;
            tok.fval = strtod(tok.start, NULL);
        } else {
            tok.type = TOK_INT_LIT;
            tok.ival = strtoll(tok.start, NULL, 10);
        }
        return tok;
    }

    /* ── Identifier or keyword ───────────────────────────────────────── */
    if (isalpha((unsigned char)c) || c == '_') {
        while (lex->pos < lex->len &&
               (isalnum((unsigned char)src[lex->pos]) || src[lex->pos] == '_'))
            lex->pos++;
        tok.len  = lex->pos - start;
        tok.type = lookup_keyword(tok.start, tok.len);
        return tok;
    }

    /* ── Unknown character ───────────────────────────────────────────── */
    tok.type = TOK_UNKNOWN;
    tok.len  = 1;
    lex->pos++;
    snprintf(lex->error, sizeof(lex->error),
             "unexpected character '%c' at line %d", c, lex->line);
    return tok;
}

/*
 * lexer_peek — look at the next token without consuming it.
 * Saves and restores the lexer position.
 */
token_t lexer_peek(lexer_t *lex) {
    int saved_pos  = lex->pos;
    int saved_line = lex->line;
    token_t tok = lexer_next(lex);
    lex->pos  = saved_pos;
    lex->line = saved_line;
    return tok;
}
