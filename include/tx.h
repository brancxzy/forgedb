/*
 * tx.h — Write-Ahead Log (WAL) and transaction manager declarations
 *
 * ForgeDB uses a simplified WAL protocol:
 *
 *   RULE 1 (force before commit): All log records for a transaction must be
 *   flushed to disk before the COMMIT record is written.
 *
 *   RULE 2 (WAL before data): A dirty page may not be written to the table
 *   file unless all WAL records that modified that page have been flushed.
 *
 * Recovery (on startup): scan the WAL from the start, redo all committed
 * transactions and undo any that had BEGIN but no matching COMMIT/ROLLBACK.
 *
 * This is a redo-only approach (no separate undo log segment) — we undo by
 * replaying the reverse of each INSERT/UPDATE/DELETE that was NOT committed.
 */

#ifndef FORGEDB_TX_H
#define FORGEDB_TX_H

#include "common.h"

/* ═══════════════════════════════════════════════════════════════════════════
 * WAL RECORDS
 * ═══════════════════════════════════════════════════════════════════════════ */

typedef enum {
    WAL_BEGIN      = 1,
    WAL_INSERT     = 2,
    WAL_DELETE     = 3,
    WAL_UPDATE     = 4,
    WAL_COMMIT     = 5,
    WAL_ROLLBACK   = 6,
    WAL_CHECKPOINT = 7,
} wal_rec_type_t;

/*
 * On-disk WAL record header (fixed size = 32 bytes).
 * Variable-length payload immediately follows the header.
 */
typedef struct __attribute__((packed)) {
    lsn_t          lsn;           /*  8 bytes */
    txn_id_t       txn_id;        /*  8 bytes */
    wal_rec_type_t type;          /*  4 bytes (enum → int) */
    uint32_t       data_len;      /*  4 bytes — length of payload */
    lsn_t          prev_lsn;      /*  8 bytes — previous LSN of same txn */
} wal_rec_hdr_t;                  /* = 32 bytes */

#define WAL_HDR_SIZE  sizeof(wal_rec_hdr_t)  /* must be 32 */

/*
 * In-memory representation of a WAL record (header + heap-allocated data).
 */
typedef struct {
    wal_rec_hdr_t hdr;
    uint8_t      *data;   /* NULL if data_len == 0 */
} wal_record_t;

/*
 * WAL data payload for INSERT / DELETE / UPDATE:
 *   [table_name: MAX_TABLE_NAME bytes (padded with NUL)]
 *   [key:        8 bytes  — int64 primary key]
 *   [before_len: 2 bytes  — length of before-image  (0 for INSERT)]
 *   [after_len:  2 bytes  — length of after-image   (0 for DELETE)]
 *   [before:     before_len bytes]
 *   [after:      after_len  bytes]
 */
#define WAL_DATA_HDR  (MAX_TABLE_NAME + 8 + 2 + 2)

/* ═══════════════════════════════════════════════════════════════════════════
 * WAL STRUCT
 * ═══════════════════════════════════════════════════════════════════════════ */

#define WAL_BUFFER_SIZE  (64 * 1024)   /* 64 KB in-memory write buffer */

typedef struct {
    int      fd;
    char     path[256];
    lsn_t    next_lsn;     /* next LSN to assign                          */
    lsn_t    flushed_lsn;  /* highest LSN safely on disk                  */
    uint8_t  buf[WAL_BUFFER_SIZE];
    int      buf_used;
} wal_t;

db_result_t wal_open(wal_t *wal, const char *path);
void        wal_close(wal_t *wal);
db_result_t wal_append(wal_t *wal, txn_id_t tid, wal_rec_type_t type,
                       const uint8_t *data, uint32_t data_len,
                       lsn_t prev_lsn, lsn_t *out_lsn);
db_result_t wal_flush(wal_t *wal);
lsn_t       wal_current_lsn(const wal_t *wal);

/* Recovery: replay WAL into the catalog/buffer pool */
typedef struct {
    void *catalog;        /* opaque — cast to catalog_t* inside wal.c */
    void *buffer_pool;
} wal_recovery_ctx_t;

db_result_t wal_recover(wal_t *wal, wal_recovery_ctx_t *ctx);

/* ═══════════════════════════════════════════════════════════════════════════
 * TRANSACTION MANAGER
 * ═══════════════════════════════════════════════════════════════════════════ */

#define MAX_ACTIVE_TXNS  16

typedef enum {
    TXN_ACTIVE     = 1,
    TXN_COMMITTED  = 2,
    TXN_ABORTED    = 3,
} txn_state_t;

typedef struct {
    txn_id_t    id;
    txn_state_t state;
    lsn_t       first_lsn;
    lsn_t       last_lsn;
} txn_t;

typedef struct {
    wal_t    *wal;
    txn_t     txns[MAX_ACTIVE_TXNS];
    int       num_active;
    txn_id_t  next_txn_id;
} txn_manager_t;

db_result_t txn_mgr_init(txn_manager_t *mgr, wal_t *wal);
db_result_t txn_begin(txn_manager_t *mgr, txn_id_t *out_id);
db_result_t txn_commit(txn_manager_t *mgr, txn_id_t id);
db_result_t txn_rollback(txn_manager_t *mgr, txn_id_t id);
txn_t      *txn_find(txn_manager_t *mgr, txn_id_t id);

/* Log a data-modifying operation on behalf of a transaction */
db_result_t txn_log_insert(txn_manager_t *mgr, txn_id_t tid,
                           const char *table, int64_t key,
                           const uint8_t *after, uint16_t after_len);
db_result_t txn_log_delete(txn_manager_t *mgr, txn_id_t tid,
                           const char *table, int64_t key,
                           const uint8_t *before, uint16_t before_len);
db_result_t txn_log_update(txn_manager_t *mgr, txn_id_t tid,
                           const char *table, int64_t key,
                           const uint8_t *before, uint16_t before_len,
                           const uint8_t *after,  uint16_t after_len);

#endif /* FORGEDB_TX_H */
