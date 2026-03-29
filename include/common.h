/*
 * common.h — shared types, constants, and utilities used throughout ForgeDB
 *
 * Every subsystem includes this file. It defines the fundamental types
 * (page IDs, LSNs, runtime values) and the error-code convention.
 */

#ifndef FORGEDB_COMMON_H
#define FORGEDB_COMMON_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ─── Core numeric type aliases ─────────────────────────────────────────── */

typedef uint32_t page_id_t;   /* identifies a page within a table file    */
typedef uint64_t lsn_t;       /* log-sequence number in the WAL            */
typedef uint64_t txn_id_t;    /* uniquely identifies a transaction         */
typedef int64_t  rowid_t;     /* hidden integer primary key                */

#define INVALID_PAGE_ID  ((page_id_t)0xFFFFFFFFu)
#define INVALID_LSN      ((lsn_t)0)
#define INVALID_TXN_ID   ((txn_id_t)0)
#define INVALID_ROWID    ((rowid_t)-1)

/* ─── Storage constants ─────────────────────────────────────────────────── */

#define PAGE_SIZE        4096  /* bytes per page — must match on all platforms */
#define MAX_TABLE_NAME   64    /* max length of a table name (incl. NUL)       */
#define MAX_COLUMN_NAME  64    /* max length of a column name (incl. NUL)      */
#define MAX_COLUMNS      16    /* max columns per table                        */
#define MAX_TEXT_LEN     255   /* max bytes stored in a TEXT field             */
#define MAX_TABLES       64    /* max tables per database                      */

/* ─── Return / status codes ────────────────────────────────────────────── */

typedef enum {
    DB_OK            =  0,   /* success                         */
    DB_ERR_IO        = -1,   /* file I/O failure                */
    DB_ERR_OOM       = -2,   /* out of memory                   */
    DB_ERR_FULL      = -3,   /* page / buffer pool full         */
    DB_ERR_NOT_FOUND = -4,   /* key / table not found           */
    DB_ERR_DUPLICATE = -5,   /* duplicate key                   */
    DB_ERR_PARSE     = -6,   /* SQL syntax error                */
    DB_ERR_TYPE      = -7,   /* type mismatch                   */
    DB_ERR_SCHEMA    = -8,   /* schema violation                */
    DB_ERR_TXN       = -9,   /* transaction error               */
    DB_ERR_CORRUPT   = -10,  /* on-disk data is corrupt         */
    DB_ERR_INVALID   = -11,  /* invalid argument                */
} db_result_t;

static inline const char *db_strerror(db_result_t r) {
    switch (r) {
        case DB_OK:            return "OK";
        case DB_ERR_IO:        return "I/O error";
        case DB_ERR_OOM:       return "out of memory";
        case DB_ERR_FULL:      return "storage full";
        case DB_ERR_NOT_FOUND: return "not found";
        case DB_ERR_DUPLICATE: return "duplicate key";
        case DB_ERR_PARSE:     return "parse error";
        case DB_ERR_TYPE:      return "type mismatch";
        case DB_ERR_SCHEMA:    return "schema error";
        case DB_ERR_TXN:       return "transaction error";
        case DB_ERR_CORRUPT:   return "data corrupt";
        case DB_ERR_INVALID:   return "invalid argument";
        default:               return "unknown error";
    }
}

/* ─── SQL data types ────────────────────────────────────────────────────── */

typedef enum {
    TYPE_INTEGER = 0,
    TYPE_FLOAT   = 1,
    TYPE_TEXT    = 2,
    TYPE_BOOLEAN = 3,
    TYPE_NULL    = 4,
} data_type_t;

static inline const char *type_name(data_type_t t) {
    switch (t) {
        case TYPE_INTEGER: return "INTEGER";
        case TYPE_FLOAT:   return "FLOAT";
        case TYPE_TEXT:    return "TEXT";
        case TYPE_BOOLEAN: return "BOOLEAN";
        case TYPE_NULL:    return "NULL";
        default:           return "UNKNOWN";
    }
}

/*
 * value_t — a runtime SQL value that can hold any supported type.
 *
 * For TYPE_TEXT the string is heap-allocated (via strdup / malloc) and must
 * be freed with value_free().  All other types are self-contained.
 */
typedef struct {
    data_type_t type;
    union {
        int64_t  ival;         /* TYPE_INTEGER or TYPE_BOOLEAN (0/1) */
        double   fval;         /* TYPE_FLOAT                         */
        struct {
            char    *ptr;
            uint32_t len;      /* bytes, NOT including NUL terminator */
        } sval;                /* TYPE_TEXT                           */
    };
} value_t;

/* ─── Value constructor helpers ─────────────────────────────────────────── */

static inline value_t value_int(int64_t v)  {
    value_t r; r.type = TYPE_INTEGER; r.ival = v; return r;
}
static inline value_t value_float(double v) {
    value_t r; r.type = TYPE_FLOAT;   r.fval = v; return r;
}
static inline value_t value_bool(int v)     {
    value_t r; r.type = TYPE_BOOLEAN; r.ival = (v ? 1 : 0); return r;
}
static inline value_t value_null(void)      {
    value_t r; r.type = TYPE_NULL;    r.ival = 0; return r;
}

value_t     value_text(const char *s, uint32_t len);
value_t     value_copy(const value_t *v);
void        value_free(value_t *v);
int         value_compare(const value_t *a, const value_t *b);
void        value_print(const value_t *v);
bool        value_is_truthy(const value_t *v);

/* ─── Miscellaneous macros ──────────────────────────────────────────────── */

#define ARRAY_LEN(a)  (sizeof(a) / sizeof((a)[0]))
#define MIN(a, b)     ((a) < (b) ? (a) : (b))
#define MAX(a, b)     ((a) > (b) ? (a) : (b))

/* Assertion that prints a message then aborts — not a prod-grade panic, but
 * useful for catching invariant violations during development. */
#define DB_ASSERT(cond, msg)                                                   \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "ASSERT FAILED %s:%d: %s\n",                      \
                    __FILE__, __LINE__, (msg));                                 \
            abort();                                                           \
        }                                                                      \
    } while (0)

#endif /* FORGEDB_COMMON_H */
