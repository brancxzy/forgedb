/*
 * wal.c — Write-Ahead Log and transaction manager
 *
 * The WAL provides crash recovery guarantees.  Every data modification is
 * first written to the WAL before being applied to the B+ tree pages.
 *
 * WAL records are buffered in memory (WAL_BUFFER_SIZE = 64KB) and flushed
 * to disk on commit or when the buffer fills up.
 *
 * Recovery: on startup, scan the WAL and identify committed transactions.
 * (In this simplified implementation, recovery is a no-op placeholder since
 * we don't yet have a full redo/undo recovery algorithm.)
 */

#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include "tx.h"

/* ─── WAL open / close ──────────────────────────────────────────────────── */

db_result_t wal_open(wal_t *wal, const char *path) {
    memset(wal, 0, sizeof(wal_t));
    strncpy(wal->path, path, sizeof(wal->path) - 1);

    wal->fd = open(path, O_RDWR | O_CREAT, 0644);
    if (wal->fd < 0) {
        perror("wal_open");
        return DB_ERR_IO;
    }

    /* Determine next LSN from file size */
    off_t file_size = lseek(wal->fd, 0, SEEK_END);
    if (file_size < 0) {
        close(wal->fd);
        return DB_ERR_IO;
    }

    /* Start LSNs at 1 (0 is INVALID_LSN) */
    wal->next_lsn   = (file_size > 0) ? (lsn_t)(file_size + 1) : 1;
    wal->flushed_lsn = wal->next_lsn - 1;
    wal->buf_used    = 0;

    return DB_OK;
}

void wal_close(wal_t *wal) {
    if (!wal) return;
    wal_flush(wal);
    if (wal->fd >= 0) {
        close(wal->fd);
        wal->fd = -1;
    }
}

/* ─── WAL append ────────────────────────────────────────────────────────── */

db_result_t wal_append(wal_t *wal, txn_id_t tid, wal_rec_type_t type,
                       const uint8_t *data, uint32_t data_len,
                       lsn_t prev_lsn, lsn_t *out_lsn) {
    /* Build the record header */
    wal_rec_hdr_t hdr;
    hdr.lsn      = wal->next_lsn;
    hdr.txn_id   = tid;
    hdr.type     = type;
    hdr.data_len = data_len;
    hdr.prev_lsn = prev_lsn;

    uint32_t total = WAL_HDR_SIZE + data_len;

    /* Flush buffer if not enough space */
    if (wal->buf_used + (int)total > WAL_BUFFER_SIZE) {
        db_result_t rc = wal_flush(wal);
        if (rc != DB_OK) return rc;
    }

    /* If the record is larger than the entire buffer, write directly */
    if (total > WAL_BUFFER_SIZE) {
        if (lseek(wal->fd, 0, SEEK_END) < 0) return DB_ERR_IO;
        if (write(wal->fd, &hdr, WAL_HDR_SIZE) != WAL_HDR_SIZE)
            return DB_ERR_IO;
        if (data_len > 0 && write(wal->fd, data, data_len) != (ssize_t)data_len)
            return DB_ERR_IO;
        fsync(wal->fd);
        wal->flushed_lsn = hdr.lsn;
    } else {
        /* Append to buffer */
        memcpy(wal->buf + wal->buf_used, &hdr, WAL_HDR_SIZE);
        wal->buf_used += WAL_HDR_SIZE;
        if (data_len > 0) {
            memcpy(wal->buf + wal->buf_used, data, data_len);
            wal->buf_used += data_len;
        }
    }

    if (out_lsn) *out_lsn = hdr.lsn;
    wal->next_lsn++;
    return DB_OK;
}

/* ─── WAL flush ─────────────────────────────────────────────────────────── */

db_result_t wal_flush(wal_t *wal) {
    if (wal->buf_used == 0) return DB_OK;

    if (lseek(wal->fd, 0, SEEK_END) < 0) return DB_ERR_IO;

    ssize_t n = write(wal->fd, wal->buf, wal->buf_used);
    if (n != wal->buf_used) return DB_ERR_IO;

    fsync(wal->fd);
    wal->buf_used    = 0;
    wal->flushed_lsn = wal->next_lsn - 1;
    return DB_OK;
}

lsn_t wal_current_lsn(const wal_t *wal) {
    return wal->next_lsn;
}

/* ─── WAL recovery (simplified) ─────────────────────────────────────────── */

/*
 * In a full implementation, this would:
 *   1. Scan all WAL records
 *   2. Track which transactions committed
 *   3. Redo committed operations
 *   4. Undo uncommitted operations
 *
 * For now, we just reset the WAL file on recovery (truncate it).
 * This is correct as long as all dirty pages were flushed before shutdown.
 */
db_result_t wal_recover(wal_t *wal, wal_recovery_ctx_t *ctx) {
    (void)ctx;  /* unused in this simplified version */

    /* Truncate the WAL — start fresh */
    if (ftruncate(wal->fd, 0) < 0) return DB_ERR_IO;
    wal->next_lsn   = 1;
    wal->flushed_lsn = 0;
    wal->buf_used    = 0;

    return DB_OK;
}

/* ═══════════════════════════════════════════════════════════════════════════
 * TRANSACTION MANAGER
 * ═══════════════════════════════════════════════════════════════════════════ */

db_result_t txn_mgr_init(txn_manager_t *mgr, wal_t *wal) {
    memset(mgr, 0, sizeof(txn_manager_t));
    mgr->wal         = wal;
    mgr->next_txn_id = 1;
    mgr->num_active  = 0;
    return DB_OK;
}

db_result_t txn_begin(txn_manager_t *mgr, txn_id_t *out_id) {
    if (mgr->num_active >= MAX_ACTIVE_TXNS) return DB_ERR_FULL;

    txn_id_t tid = mgr->next_txn_id++;
    txn_t *txn = &mgr->txns[mgr->num_active++];
    txn->id        = tid;
    txn->state     = TXN_ACTIVE;
    txn->first_lsn = INVALID_LSN;
    txn->last_lsn  = INVALID_LSN;

    /* Write BEGIN record to WAL */
    lsn_t lsn;
    db_result_t rc = wal_append(mgr->wal, tid, WAL_BEGIN,
                                 NULL, 0, INVALID_LSN, &lsn);
    if (rc != DB_OK) return rc;

    txn->first_lsn = lsn;
    txn->last_lsn  = lsn;

    *out_id = tid;
    return DB_OK;
}

db_result_t txn_commit(txn_manager_t *mgr, txn_id_t id) {
    txn_t *txn = txn_find(mgr, id);
    if (!txn) return DB_ERR_TXN;
    if (txn->state != TXN_ACTIVE) return DB_ERR_TXN;

    /* Write COMMIT record */
    lsn_t lsn;
    db_result_t rc = wal_append(mgr->wal, id, WAL_COMMIT,
                                 NULL, 0, txn->last_lsn, &lsn);
    if (rc != DB_OK) return rc;

    txn->last_lsn = lsn;
    txn->state    = TXN_COMMITTED;

    /* Force WAL flush on commit (write-ahead rule) */
    rc = wal_flush(mgr->wal);
    if (rc != DB_OK) return rc;

    /* Remove from active list by swapping with last */
    for (int i = 0; i < mgr->num_active; i++) {
        if (mgr->txns[i].id == id) {
            mgr->txns[i] = mgr->txns[mgr->num_active - 1];
            mgr->num_active--;
            break;
        }
    }

    return DB_OK;
}

db_result_t txn_rollback(txn_manager_t *mgr, txn_id_t id) {
    txn_t *txn = txn_find(mgr, id);
    if (!txn) return DB_ERR_TXN;
    if (txn->state != TXN_ACTIVE) return DB_ERR_TXN;

    /* Write ROLLBACK record */
    lsn_t lsn;
    db_result_t rc = wal_append(mgr->wal, id, WAL_ROLLBACK,
                                 NULL, 0, txn->last_lsn, &lsn);
    if (rc != DB_OK) return rc;

    txn->last_lsn = lsn;
    txn->state    = TXN_ABORTED;

    rc = wal_flush(mgr->wal);
    if (rc != DB_OK) return rc;

    /* Remove from active list */
    for (int i = 0; i < mgr->num_active; i++) {
        if (mgr->txns[i].id == id) {
            mgr->txns[i] = mgr->txns[mgr->num_active - 1];
            mgr->num_active--;
            break;
        }
    }

    return DB_OK;
}

txn_t *txn_find(txn_manager_t *mgr, txn_id_t id) {
    for (int i = 0; i < mgr->num_active; i++) {
        if (mgr->txns[i].id == id) return &mgr->txns[i];
    }
    return NULL;
}

/* ─── Data operation logging ────────────────────────────────────────────── */

/*
 * Build the WAL data payload:
 *   [table_name: MAX_TABLE_NAME bytes]
 *   [key:        8 bytes]
 *   [before_len: 2 bytes]
 *   [after_len:  2 bytes]
 *   [before:     before_len bytes]
 *   [after:      after_len bytes]
 */
static db_result_t build_wal_data(const char *table, int64_t key,
                                   const uint8_t *before, uint16_t before_len,
                                   const uint8_t *after,  uint16_t after_len,
                                   uint8_t *out, uint32_t *out_len) {
    int offset = 0;

    /* Table name (padded with NUL) */
    memset(out, 0, MAX_TABLE_NAME);
    strncpy((char *)out, table, MAX_TABLE_NAME - 1);
    offset += MAX_TABLE_NAME;

    /* Key */
    memcpy(out + offset, &key, 8);
    offset += 8;

    /* Before/after lengths */
    memcpy(out + offset, &before_len, 2); offset += 2;
    memcpy(out + offset, &after_len, 2);  offset += 2;

    /* Before image */
    if (before_len > 0 && before) {
        memcpy(out + offset, before, before_len);
        offset += before_len;
    }

    /* After image */
    if (after_len > 0 && after) {
        memcpy(out + offset, after, after_len);
        offset += after_len;
    }

    *out_len = (uint32_t)offset;
    return DB_OK;
}

db_result_t txn_log_insert(txn_manager_t *mgr, txn_id_t tid,
                           const char *table, int64_t key,
                           const uint8_t *after, uint16_t after_len) {
    txn_t *txn = txn_find(mgr, tid);
    if (!txn || txn->state != TXN_ACTIVE) return DB_ERR_TXN;

    uint8_t payload[WAL_DATA_HDR + PAGE_SIZE];
    uint32_t payload_len;
    build_wal_data(table, key, NULL, 0, after, after_len,
                   payload, &payload_len);

    lsn_t lsn;
    db_result_t rc = wal_append(mgr->wal, tid, WAL_INSERT,
                                 payload, payload_len, txn->last_lsn, &lsn);
    if (rc != DB_OK) return rc;

    txn->last_lsn = lsn;
    return DB_OK;
}

db_result_t txn_log_delete(txn_manager_t *mgr, txn_id_t tid,
                           const char *table, int64_t key,
                           const uint8_t *before, uint16_t before_len) {
    txn_t *txn = txn_find(mgr, tid);
    if (!txn || txn->state != TXN_ACTIVE) return DB_ERR_TXN;

    uint8_t payload[WAL_DATA_HDR + PAGE_SIZE];
    uint32_t payload_len;
    build_wal_data(table, key, before, before_len, NULL, 0,
                   payload, &payload_len);

    lsn_t lsn;
    db_result_t rc = wal_append(mgr->wal, tid, WAL_DELETE,
                                 payload, payload_len, txn->last_lsn, &lsn);
    if (rc != DB_OK) return rc;

    txn->last_lsn = lsn;
    return DB_OK;
}

db_result_t txn_log_update(txn_manager_t *mgr, txn_id_t tid,
                           const char *table, int64_t key,
                           const uint8_t *before, uint16_t before_len,
                           const uint8_t *after,  uint16_t after_len) {
    txn_t *txn = txn_find(mgr, tid);
    if (!txn || txn->state != TXN_ACTIVE) return DB_ERR_TXN;

    uint8_t payload[WAL_DATA_HDR + 2 * PAGE_SIZE];
    uint32_t payload_len;
    build_wal_data(table, key, before, before_len, after, after_len,
                   payload, &payload_len);

    lsn_t lsn;
    db_result_t rc = wal_append(mgr->wal, tid, WAL_UPDATE,
                                 payload, payload_len, txn->last_lsn, &lsn);
    if (rc != DB_OK) return rc;

    txn->last_lsn = lsn;
    return DB_OK;
}
