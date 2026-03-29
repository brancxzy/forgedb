/*
 * catalog.h — schema / catalog declarations
 *
 * The catalog stores metadata about every table: column names, types, which
 * column is the primary key, and the root page of each table's B+ tree.
 *
 * On disk the catalog lives in <dbdir>/catalog (a simple binary file).
 * In memory it is a flat array of table_schema_t structs.
 */

#ifndef FORGEDB_CATALOG_H
#define FORGEDB_CATALOG_H

#include "common.h"
#include "storage.h"

/* ─── Column descriptor ─────────────────────────────────────────────────── */

typedef struct {
    char        name[MAX_COLUMN_NAME];
    data_type_t type;
    bool        is_primary_key;
    bool        not_null;
} column_def_t;

/* ─── Table schema ──────────────────────────────────────────────────────── */

typedef struct {
    char         name[MAX_TABLE_NAME];
    int          num_cols;
    column_def_t cols[MAX_COLUMNS];
    page_id_t    root_page;     /* root of the table's B+ tree  */
    rowid_t      next_rowid;    /* auto-increment counter        */
    int          pk_col;        /* index of PK column, or -1     */
    bool         in_use;
} table_schema_t;

/* ─── Catalog ───────────────────────────────────────────────────────────── */

typedef struct {
    table_schema_t tables[MAX_TABLES];
    int            num_tables;
    char           catalog_path[256];
    buffer_pool_t *bp;
    char           db_dir[256];      /* directory where .tbl files live */
} catalog_t;

/* File format magic number to detect corrupt / wrong-version files */
#define CATALOG_MAGIC  0x464F5247u   /* "FORG" */
#define CATALOG_VERSION 1

db_result_t catalog_open(catalog_t *cat, buffer_pool_t *bp, const char *db_dir);
db_result_t catalog_save(catalog_t *cat);
void        catalog_close(catalog_t *cat);

db_result_t catalog_create_table(catalog_t *cat, const table_schema_t *schema);
db_result_t catalog_drop_table(catalog_t *cat, const char *name);
table_schema_t *catalog_find_table(catalog_t *cat, const char *name);

/* Get a ready-to-use btree for a table (opens the .tbl file if needed) */
db_result_t catalog_get_btree(catalog_t *cat, const char *table, btree_t *out);
db_result_t catalog_sync_root(catalog_t *cat, const char *table, page_id_t root);

/* ─── Row serialization / deserialization ───────────────────────────────── */

/*
 * Row wire format:
 *   [null_bitmap: ceil(num_cols/8) bytes]
 *   For each column (in order):
 *     INTEGER / BOOLEAN : int64_t  (8 bytes, little-endian)
 *     FLOAT             : double   (8 bytes, IEEE 754)
 *     TEXT              : uint16_t length + length bytes (no NUL terminator)
 *
 * The null_bitmap has bit i set if column i is NULL.
 */

/*
 * row_t — an in-memory, fully decoded row ready for the executor.
 * Values are owned by the row (call row_free to release).
 */
typedef struct {
    int      num_cols;
    value_t  cols[MAX_COLUMNS];
} row_t;

db_result_t row_serialize(const table_schema_t *schema, const row_t *row,
                          uint8_t *buf, uint16_t buf_size, uint16_t *out_len);
db_result_t row_deserialize(const table_schema_t *schema,
                            const uint8_t *buf, uint16_t len, row_t *out);
void        row_free(row_t *row);

#endif /* FORGEDB_CATALOG_H */
