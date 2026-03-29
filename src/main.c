/*
 * main.c — ForgeDB entry point
 *
 * Usage: forgedb [database_directory]
 *
 * If no directory is specified, defaults to ./forgedb_data.
 * Creates the directory if it doesn't exist, initializes all subsystems
 * (buffer pool, catalog, WAL, transaction manager), and runs the REPL.
 */

#include <sys/stat.h>
#include "common.h"
#include "storage.h"
#include "catalog.h"
#include "tx.h"
#include "executor.h"
#include "repl.h"

int main(int argc, char *argv[]) {
    /* Parse command-line arguments */
    const char *db_dir = "./forgedb_data";
    if (argc >= 2) {
        db_dir = argv[1];
    }

    /* Create the database directory if needed */
    mkdir(db_dir, 0755);

    /* Initialize the buffer pool */
    buffer_pool_t *bp = bp_create();
    if (!bp) {
        fprintf(stderr, "ERROR: failed to create buffer pool\n");
        return 1;
    }

    /* Open the catalog */
    catalog_t catalog;
    db_result_t rc = catalog_open(&catalog, bp, db_dir);
    if (rc != DB_OK) {
        fprintf(stderr, "ERROR: failed to open catalog: %s\n", db_strerror(rc));
        bp_destroy(bp);
        return 1;
    }

    /* Open the WAL */
    wal_t wal;
    char wal_path[512];
    snprintf(wal_path, sizeof(wal_path), "%s/wal.log", db_dir);
    rc = wal_open(&wal, wal_path);
    if (rc != DB_OK) {
        fprintf(stderr, "ERROR: failed to open WAL: %s\n", db_strerror(rc));
        catalog_close(&catalog);
        bp_destroy(bp);
        return 1;
    }

    /* Run WAL recovery */
    wal_recovery_ctx_t recovery_ctx = {
        .catalog     = &catalog,
        .buffer_pool = bp,
    };
    wal_recover(&wal, &recovery_ctx);

    /* Initialize the transaction manager */
    txn_manager_t txn_mgr;
    txn_mgr_init(&txn_mgr, &wal);

    /* Initialize and run the REPL */
    repl_t repl;
    repl_init(&repl, &catalog, &txn_mgr);
    repl_run(&repl);

    /* Cleanup */
    bp_flush_all(bp);
    catalog_close(&catalog);
    wal_close(&wal);
    bp_destroy(bp);

    return 0;
}
