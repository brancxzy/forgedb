/*
 * common.c — value_t utility functions
 *
 * These functions operate on the runtime value type (value_t) that flows
 * through every layer of ForgeDB: from the parser (literals) through the
 * executor (expression evaluation) down to the catalog (row serialization).
 */

#include "common.h"

/* ─── Constructors ──────────────────────────────────────────────────────── */

/*
 * value_text — create a heap-allocated TEXT value.
 * The string is copied, so the caller retains ownership of `s`.
 */
value_t value_text(const char *s, uint32_t len) {
    value_t v;
    v.type     = TYPE_TEXT;
    v.sval.ptr = malloc(len + 1);
    if (v.sval.ptr) {
        memcpy(v.sval.ptr, s, len);
        v.sval.ptr[len] = '\0';
    }
    v.sval.len = len;
    return v;
}

/*
 * value_copy — deep-copy a value.
 * TEXT values get a fresh heap allocation; all others are trivially copied.
 */
value_t value_copy(const value_t *v) {
    if (!v) return value_null();

    if (v->type == TYPE_TEXT) {
        return value_text(v->sval.ptr, v->sval.len);
    }
    /* Integer, float, boolean, null — just bitwise copy */
    return *v;
}

/*
 * value_free — release any heap memory owned by a value.
 * Safe to call on any value type (no-op for non-TEXT).
 */
void value_free(value_t *v) {
    if (!v) return;
    if (v->type == TYPE_TEXT) {
        free(v->sval.ptr);
        v->sval.ptr = NULL;
        v->sval.len = 0;
    }
    v->type = TYPE_NULL;
}

/*
 * value_compare — three-way comparison.
 *
 * Returns:  < 0  if a < b
 *           = 0  if a == b
 *           > 0  if a > b
 *
 * NULLs sort last (NULL > everything, NULL == NULL).
 * Mismatched types: integer and float are promoted; other mismatches
 * compare by type ordinal as a fallback.
 */
int value_compare(const value_t *a, const value_t *b) {
    /* Handle NULLs: NULL == NULL, NULL > non-NULL */
    if (a->type == TYPE_NULL && b->type == TYPE_NULL) return 0;
    if (a->type == TYPE_NULL) return 1;
    if (b->type == TYPE_NULL) return -1;

    /* Same type — straightforward comparison */
    if (a->type == b->type) {
        switch (a->type) {
            case TYPE_INTEGER:
            case TYPE_BOOLEAN:
                if (a->ival < b->ival) return -1;
                if (a->ival > b->ival) return  1;
                return 0;
            case TYPE_FLOAT: {
                if (a->fval < b->fval) return -1;
                if (a->fval > b->fval) return  1;
                return 0;
            }
            case TYPE_TEXT: {
                int cmp = strncmp(a->sval.ptr, b->sval.ptr,
                                  MIN(a->sval.len, b->sval.len));
                if (cmp != 0) return cmp;
                /* Equal prefix — shorter string comes first */
                if (a->sval.len < b->sval.len) return -1;
                if (a->sval.len > b->sval.len) return  1;
                return 0;
            }
            default:
                return 0;
        }
    }

    /* Mixed numeric types: promote integer to float */
    if ((a->type == TYPE_INTEGER || a->type == TYPE_BOOLEAN) &&
         b->type == TYPE_FLOAT) {
        double af = (double)a->ival;
        if (af < b->fval) return -1;
        if (af > b->fval) return  1;
        return 0;
    }
    if (a->type == TYPE_FLOAT &&
        (b->type == TYPE_INTEGER || b->type == TYPE_BOOLEAN)) {
        double bf = (double)b->ival;
        if (a->fval < bf) return -1;
        if (a->fval > bf) return  1;
        return 0;
    }

    /* Fallback: compare by type ordinal */
    return (int)a->type - (int)b->type;
}

/*
 * value_print — write a human-readable representation to stdout.
 */
void value_print(const value_t *v) {
    if (!v) { printf("NULL"); return; }
    switch (v->type) {
        case TYPE_INTEGER: printf("%lld", (long long)v->ival);   break;
        case TYPE_FLOAT:   printf("%g", v->fval);                break;
        case TYPE_TEXT:     printf("%s", v->sval.ptr);           break;
        case TYPE_BOOLEAN:  printf("%s", v->ival ? "TRUE" : "FALSE"); break;
        case TYPE_NULL:     printf("NULL");                      break;
        default:            printf("???");                       break;
    }
}

/*
 * value_is_truthy — SQL truth semantics.
 *
 *   NULL    → false
 *   INTEGER → true if non-zero
 *   FLOAT   → true if non-zero
 *   TEXT    → true if non-empty
 *   BOOLEAN → true if 1
 */
bool value_is_truthy(const value_t *v) {
    if (!v) return false;
    switch (v->type) {
        case TYPE_NULL:     return false;
        case TYPE_INTEGER:
        case TYPE_BOOLEAN:  return v->ival != 0;
        case TYPE_FLOAT:    return v->fval != 0.0;
        case TYPE_TEXT:     return v->sval.len > 0;
        default:            return false;
    }
}
