/*
 * catalog.c — schema catalog and row serialization
 *
 * The catalog is the system's metadata store.  It tracks every table's schema
 * (column names, types, primary key) and maintains the mapping between table
 * names and their on-disk B+ tree files.
 *
 * Persistence: the catalog is stored as a binary file at <db_dir>/catalog.
 * Format:
 *   [magic: 4 bytes]  [version: 4 bytes]  [num_tables: 4 bytes]
 *   [table_schema_t × num_tables]
 */

#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <errno.h>
#include "catalog.h"

/* ─── Catalog open / save / close ───────────────────────────────────────── */

db_result_t catalog_open(catalog_t *cat, buffer_pool_t *bp, const char *db_dir) {
    memset(cat, 0, sizeof(catalog_t));
    cat->bp = bp;
    strncpy(cat->db_dir, db_dir, sizeof(cat->db_dir) - 1);

    /* Build the catalog file path */
    snprintf(cat->catalog_path, sizeof(cat->catalog_path),
             "%s/catalog", db_dir);

    /* Create the database directory if it doesn't exist */
    mkdir(db_dir, 0755);

    /* Try to read existing catalog */
    int fd = open(cat->catalog_path, O_RDONLY);
    if (fd < 0) {
        /* No catalog yet — start fresh */
        cat->num_tables = 0;
        return DB_OK;
    }

    /* Read and validate magic + version */
    uint32_t magic, version;
    if (read(fd, &magic, 4) != 4 || read(fd, &version, 4) != 4) {
        close(fd);
        return DB_ERR_CORRUPT;
    }
    if (magic != CATALOG_MAGIC || version != CATALOG_VERSION) {
        close(fd);
        return DB_ERR_CORRUPT;
    }

    /* Read number of tables */
    uint32_t ntables;
    if (read(fd, &ntables, 4) != 4) {
        close(fd);
        return DB_ERR_CORRUPT;
    }
    if (ntables > MAX_TABLES) ntables = MAX_TABLES;
    cat->num_tables = (int)ntables;

    /* Read table schemas */
    for (int i = 0; i < cat->num_tables; i++) {
        ssize_t n = read(fd, &cat->tables[i], sizeof(table_schema_t));
        if (n != sizeof(table_schema_t)) {
            close(fd);
            return DB_ERR_CORRUPT;
        }
    }

    close(fd);

    /* Register each table's .tbl file with the buffer pool */
    for (int i = 0; i < cat->num_tables; i++) {
        if (!cat->tables[i].in_use) continue;

        char tbl_path[512];
        snprintf(tbl_path, sizeof(tbl_path), "%s/%s.tbl",
                 cat->db_dir, cat->tables[i].name);

        page_manager_t *pm = calloc(1, sizeof(page_manager_t));
        if (!pm) return DB_ERR_OOM;

        db_result_t rc = pm_open(pm, tbl_path);
        if (rc != DB_OK) { free(pm); return rc; }

        rc = bp_register_table(bp, cat->tables[i].name, pm);
        if (rc != DB_OK) { pm_close(pm); free(pm); return rc; }
    }

    return DB_OK;
}

db_result_t catalog_save(catalog_t *cat) {
    int fd = open(cat->catalog_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return DB_ERR_IO;

    uint32_t magic   = CATALOG_MAGIC;
    uint32_t version = CATALOG_VERSION;
    uint32_t ntables = (uint32_t)cat->num_tables;

    if (write(fd, &magic, 4)   != 4 ||
        write(fd, &version, 4) != 4 ||
        write(fd, &ntables, 4) != 4) {
        close(fd);
        return DB_ERR_IO;
    }

    for (int i = 0; i < cat->num_tables; i++) {
        ssize_t n = write(fd, &cat->tables[i], sizeof(table_schema_t));
        if (n != sizeof(table_schema_t)) {
            close(fd);
            return DB_ERR_IO;
        }
    }

    close(fd);
    return DB_OK;
}

void catalog_close(catalog_t *cat) {
    catalog_save(cat);
    /* Buffer pool owns the page managers — bp_destroy will close them */
}

/* ─── Table management ──────────────────────────────────────────────────── */

db_result_t catalog_create_table(catalog_t *cat, const table_schema_t *schema) {
    /* Check for duplicate name */
    for (int i = 0; i < cat->num_tables; i++) {
        if (cat->tables[i].in_use &&
            strcmp(cat->tables[i].name, schema->name) == 0) {
            return DB_ERR_DUPLICATE;
        }
    }

    if (cat->num_tables >= MAX_TABLES) return DB_ERR_FULL;

    /* Find a free slot (reuse dropped table slots) */
    int slot = -1;
    for (int i = 0; i < cat->num_tables; i++) {
        if (!cat->tables[i].in_use) { slot = i; break; }
    }
    if (slot < 0) {
        slot = cat->num_tables;
        cat->num_tables++;
    }

    /* Copy schema */
    cat->tables[slot] = *schema;
    cat->tables[slot].in_use    = true;
    cat->tables[slot].next_rowid = 1;

    /* Create the .tbl file and register it with the buffer pool */
    char tbl_path[512];
    snprintf(tbl_path, sizeof(tbl_path), "%s/%s.tbl",
             cat->db_dir, schema->name);

    page_manager_t *pm = calloc(1, sizeof(page_manager_t));
    if (!pm) return DB_ERR_OOM;

    db_result_t rc = pm_open(pm, tbl_path);
    if (rc != DB_OK) { free(pm); return rc; }

    rc = bp_register_table(cat->bp, schema->name, pm);
    if (rc != DB_OK) { pm_close(pm); free(pm); return rc; }

    /* Allocate the first leaf page (page 1) as the B+ tree root */
    page_id_t root_pid;
    page_t   *root_page;
    rc = bp_alloc_page(cat->bp, schema->name, &root_pid, &root_page);
    if (rc != DB_OK) return rc;

    /* Initialize as a leaf page */
    memset(root_page->data, 0, PAGE_SIZE);
    page_header_t *h = page_hdr(root_page);
    h->page_id    = root_pid;
    h->page_type  = PAGE_LEAF;
    h->num_slots  = 0;
    h->free_start = (uint16_t)PAGE_HEADER_SIZE;
    h->free_end   = (uint16_t)PAGE_SIZE;
    h->next_page  = INVALID_PAGE_ID;
    h->parent_page = INVALID_PAGE_ID;
    root_page->dirty = true;

    bp_unpin(cat->bp, schema->name, root_pid, true);

    cat->tables[slot].root_page = root_pid;

    /* Update the meta page with the new root */
    meta_body_t meta;
    meta.num_pages  = pm->num_pages;
    meta.root_page  = root_pid;
    meta.next_rowid = 1;
    pm_write_meta(pm, &meta);

    /* Save catalog to disk */
    catalog_save(cat);

    return DB_OK;
}

db_result_t catalog_drop_table(catalog_t *cat, const char *name) {
    for (int i = 0; i < cat->num_tables; i++) {
        if (cat->tables[i].in_use &&
            strcmp(cat->tables[i].name, name) == 0) {
            cat->tables[i].in_use = false;

            /* Remove the .tbl file */
            char tbl_path[512];
            snprintf(tbl_path, sizeof(tbl_path), "%s/%s.tbl",
                     cat->db_dir, name);
            unlink(tbl_path);

            catalog_save(cat);
            return DB_OK;
        }
    }
    return DB_ERR_NOT_FOUND;
}

table_schema_t *catalog_find_table(catalog_t *cat, const char *name) {
    for (int i = 0; i < cat->num_tables; i++) {
        if (cat->tables[i].in_use &&
            strcmp(cat->tables[i].name, name) == 0) {
            return &cat->tables[i];
        }
    }
    return NULL;
}

/* ─── B+ tree access ────────────────────────────────────────────────────── */

db_result_t catalog_get_btree(catalog_t *cat, const char *table, btree_t *out) {
    table_schema_t *ts = catalog_find_table(cat, table);
    if (!ts) return DB_ERR_NOT_FOUND;

    return btree_init(out, cat->bp, table, ts->root_page);
}

db_result_t catalog_sync_root(catalog_t *cat, const char *table, page_id_t root) {
    table_schema_t *ts = catalog_find_table(cat, table);
    if (!ts) return DB_ERR_NOT_FOUND;

    ts->root_page = root;

    /* Also update the meta page in the .tbl file */
    page_manager_t *pm = bp_get_manager(cat->bp, table);
    if (pm) {
        meta_body_t meta;
        pm_read_meta(pm, &meta);
        meta.root_page = root;
        pm_write_meta(pm, &meta);
    }

    return catalog_save(cat);
}

/* ─── Row serialization ─────────────────────────────────────────────────── */

/*
 * Wire format:
 *   [null_bitmap: ceil(num_cols/8) bytes]
 *   For each non-NULL column:
 *     INTEGER/BOOLEAN: 8 bytes (int64_t, little-endian on this platform)
 *     FLOAT:           8 bytes (double, IEEE 754)
 *     TEXT:            2 bytes (uint16_t length) + length bytes
 */

db_result_t row_serialize(const table_schema_t *schema, const row_t *row,
                          uint8_t *buf, uint16_t buf_size, uint16_t *out_len) {
    int ncols = schema->num_cols;
    int bitmap_bytes = (ncols + 7) / 8;

    /* First pass: calculate total size */
    int total = bitmap_bytes;
    for (int i = 0; i < ncols; i++) {
        if (row->cols[i].type == TYPE_NULL) continue;
        switch (schema->cols[i].type) {
            case TYPE_INTEGER:
            case TYPE_BOOLEAN:
            case TYPE_FLOAT:
                total += 8;
                break;
            case TYPE_TEXT: {
                uint16_t slen = (uint16_t)row->cols[i].sval.len;
                total += 2 + slen;
                break;
            }
            default:
                break;
        }
    }

    if (total > buf_size) return DB_ERR_FULL;

    /* Write null bitmap */
    memset(buf, 0, bitmap_bytes);
    for (int i = 0; i < ncols; i++) {
        if (row->cols[i].type == TYPE_NULL)
            buf[i / 8] |= (1 << (i % 8));
    }

    /* Write column data */
    int offset = bitmap_bytes;
    for (int i = 0; i < ncols; i++) {
        if (row->cols[i].type == TYPE_NULL) continue;

        switch (schema->cols[i].type) {
            case TYPE_INTEGER:
            case TYPE_BOOLEAN: {
                int64_t v = row->cols[i].ival;
                memcpy(buf + offset, &v, 8);
                offset += 8;
                break;
            }
            case TYPE_FLOAT: {
                double v = row->cols[i].fval;
                memcpy(buf + offset, &v, 8);
                offset += 8;
                break;
            }
            case TYPE_TEXT: {
                uint16_t slen = (uint16_t)row->cols[i].sval.len;
                memcpy(buf + offset, &slen, 2);
                offset += 2;
                if (slen > 0 && row->cols[i].sval.ptr) {
                    memcpy(buf + offset, row->cols[i].sval.ptr, slen);
                }
                offset += slen;
                break;
            }
            default:
                break;
        }
    }

    *out_len = (uint16_t)offset;
    return DB_OK;
}

db_result_t row_deserialize(const table_schema_t *schema,
                            const uint8_t *buf, uint16_t len, row_t *out) {
    int ncols = schema->num_cols;
    int bitmap_bytes = (ncols + 7) / 8;

    if (len < (uint16_t)bitmap_bytes) return DB_ERR_CORRUPT;

    out->num_cols = ncols;

    /* Read null bitmap */
    int offset = bitmap_bytes;
    for (int i = 0; i < ncols; i++) {
        bool is_null = (buf[i / 8] >> (i % 8)) & 1;
        if (is_null) {
            out->cols[i] = value_null();
            continue;
        }

        switch (schema->cols[i].type) {
            case TYPE_INTEGER: {
                if (offset + 8 > len) return DB_ERR_CORRUPT;
                int64_t v;
                memcpy(&v, buf + offset, 8);
                out->cols[i] = value_int(v);
                offset += 8;
                break;
            }
            case TYPE_BOOLEAN: {
                if (offset + 8 > len) return DB_ERR_CORRUPT;
                int64_t v;
                memcpy(&v, buf + offset, 8);
                out->cols[i] = value_bool((int)v);
                offset += 8;
                break;
            }
            case TYPE_FLOAT: {
                if (offset + 8 > len) return DB_ERR_CORRUPT;
                double v;
                memcpy(&v, buf + offset, 8);
                out->cols[i] = value_float(v);
                offset += 8;
                break;
            }
            case TYPE_TEXT: {
                if (offset + 2 > len) return DB_ERR_CORRUPT;
                uint16_t slen;
                memcpy(&slen, buf + offset, 2);
                offset += 2;
                if (offset + slen > len) return DB_ERR_CORRUPT;
                out->cols[i] = value_text((const char *)(buf + offset), slen);
                offset += slen;
                break;
            }
            default:
                out->cols[i] = value_null();
                break;
        }
    }

    return DB_OK;
}

void row_free(row_t *row) {
    if (!row) return;
    for (int i = 0; i < row->num_cols; i++) {
        value_free(&row->cols[i]);
    }
    row->num_cols = 0;
}
