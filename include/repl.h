/*
 * repl.h — interactive REPL declarations
 *
 * The REPL is a thin shell around the parser + executor.  It:
 *   - Prints a prompt ("forgedb> ")
 *   - Reads lines (supports multi-line input terminated by ';')
 *   - Handles meta-commands: \quit, \help, \tables, \schema <table>
 *   - Pretty-prints result tables with aligned columns
 *   - Reports errors clearly
 */

#ifndef FORGEDB_REPL_H
#define FORGEDB_REPL_H

#include "executor.h"

#define REPL_PROMPT        "forgedb> "
#define REPL_CONT_PROMPT   "      -> "
#define REPL_MAX_INPUT     8192

typedef struct {
    exec_ctx_t ctx;
    bool       interactive;   /* false when reading from a pipe / file */
} repl_t;

void repl_init(repl_t *r, catalog_t *cat, txn_manager_t *tm);
void repl_run(repl_t *r);
void repl_exec_string(repl_t *r, const char *sql);

#endif /* FORGEDB_REPL_H */
