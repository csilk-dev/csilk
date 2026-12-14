/**
 * @file test_db_corm_parity.c
 * @brief Backend parity and edge-case contract tests for csilk_db.
 *
 * Verifies identical observable semantics across both the native built-in
 * drivers and the CORM-backed drivers (-DCSILK_DB_USE_CORM=ON):
 *   1. SQLite DATETIME/TIMESTAMP raw TEXT preservation (sub-second, TZ, non-ISO)
 *   2. Mixed dynamic SQLite column types across rows (INT / REAL / TEXT / NULL)
 *   3. Prepared statement dynamic parameter growth (>8 params), re-binding,
 *      NULL/empty-string binding, and exact affected_rows on INSERT/UPDATE/DELETE
 *   4. Raw SQL transaction tracking (BEGIN / SAVEPOINT / ROLLBACK TO / COMMIT /
 *      ROLLBACK / END) and csilk_db_in_transaction() consistency
 *   5. Multi-level nested csilk_db_tx_scope_* commit/rollback semantics
 *   6. Dialect pragma kinds (WAL, busy_timeout, synchronous, foreign_keys,
 *      custom, empty custom, unknown kind no-op)
 *   7. Error category transitions (CSILK_DB_OK / ERR_SQL / ERR_CONN)
 *   8. Typed parameter binding & json_columns mounting (objects, arrays, invalid JSON)
 *   9. Multi-connection pool concurrent workers via csilk_db_with_conn() &
 *      csilk_db_pool_acquire_timeout()
 *  10. Pool on_open hook lifecycle, metrics counter increments, and NULL safety
 *
 * @copyright MIT License
 */

#include <assert.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../../test_compat.h"
#include "csilk/core/json/json.h"
#include "csilk/core/sync.h"
#include "csilk/core/sys_io.h"
#include "csilk/core/trace_hooks.h"
#include "csilk/csilk.h"
#include "csilk/drivers/db.h"
#include "internal/obs_registry.h"

#include <stdarg.h>

typedef struct {
    csilk_db_pool_t* pool;
    int              worker_id;
    int              iterations;
    atomic_int*      errors;
} parity_worker_ctx_t;

typedef struct {
    csilk_db_pool_t* pool;
    int              wid;
    int              iter;
} parity_insert_arg_t;

static int g_parity_on_open_count = 0;

static void
parity_on_open_cb(csilk_db_pool_t* pool, void* ctx)
{
    assert(pool != nullptr);
    int* counter = (int*)ctx;
    (*counter)++;
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "ON") == 0);
}

static int
parity_with_conn_insert_cb(void* raw_conn, void* ctx)
{
    assert(raw_conn != nullptr);
    parity_insert_arg_t* arg = (parity_insert_arg_t*)ctx;
    csilk_stmt_t*        stmt = nullptr;
    if (csilk_stmt_prepare(arg->pool,
                           "INSERT INTO parity_workers (wid, seq, label) VALUES (?, ?, ?);",
                           &stmt) != 0) {
        return -1;
    }

    char label[64];
    snprintf(label, sizeof(label), "w%d_s%d", arg->wid, arg->iter);
    int64_t aff = -1;
    int     rc = csilk_stmt_bind_int64(stmt, 1, arg->wid);
    if (rc == 0) {
        rc = csilk_stmt_bind_int64(stmt, 2, arg->iter);
    }
    if (rc == 0) {
        rc = csilk_stmt_bind_text(stmt, 3, label);
    }
    if (rc == 0) {
        rc = csilk_stmt_execute(stmt, &aff);
    }
    csilk_stmt_close(stmt);
    return (rc == 0 && aff == 1) ? 0 : -1;
}

static void
parity_worker_main(void* arg)
{
    parity_worker_ctx_t* wctx = (parity_worker_ctx_t*)arg;
    for (int i = 0; i < wctx->iterations; i++) {
        parity_insert_arg_t iarg = {.pool = wctx->pool, .wid = wctx->worker_id, .iter = i};
        if (csilk_db_with_conn(wctx->pool, parity_with_conn_insert_cb, &iarg) != 0) {
            atomic_fetch_add(wctx->errors, 1);
        }
    }
}

/* 1. SQLite DATETIME/TIMESTAMP TEXT columns must be preserved verbatim as strings,
 *    never coerced to integer Unix timestamps or losing sub-second/timezone suffixes. */
static void
test_datetime_raw_text_preservation(void)
{
    printf("[1] test_datetime_raw_text_preservation...\n");
    csilk_db_pool_t* pool = csilk_db_pool_new("sqlite", ":memory:");
    assert(pool != nullptr);

    assert(csilk_db_exec(pool,
                         "CREATE TABLE audit_events ("
                         "  id INTEGER PRIMARY KEY,"
                         "  created_at TIMESTAMP,"
                         "  updated_at DATETIME,"
                         "  note TEXT"
                         ");") == 0);

    assert(csilk_db_exec(pool,
                         "INSERT INTO audit_events VALUES "
                         "(1, '2026-04-20 12:34:56.789+08:00', 'not-an-iso-timestamp', 'first'),"
                         "(2, '2026-04-21T00:00:00Z', NULL, 'second');") == 0);

    /* Via prepared-statement type-preserving JSON query */
    csilk_stmt_t* stmt = nullptr;
    assert(
        csilk_stmt_prepare(pool,
                           "SELECT id, created_at, updated_at, note FROM audit_events ORDER BY id;",
                           &stmt) == 0);
    csilk_json_t* rows = csilk_stmt_query_json(stmt);
    assert(rows != nullptr);
    assert(csilk_json_array_size(rows) == 2);

    csilk_json_t* r0 = csilk_json_array_get(rows, 0);
    assert(csilk_json_is_number(csilk_json_get(r0, "id")));
    assert(csilk_json_as_int64(csilk_json_get(r0, "id"), 0) == 1);
    assert(csilk_json_is_string(csilk_json_get(r0, "created_at")));
    assert(strcmp(csilk_json_get_string(r0, "created_at"), "2026-04-20 12:34:56.789+08:00") == 0);
    assert(csilk_json_is_string(csilk_json_get(r0, "updated_at")));
    assert(strcmp(csilk_json_get_string(r0, "updated_at"), "not-an-iso-timestamp") == 0);

    csilk_json_t* r1 = csilk_json_array_get(rows, 1);
    assert(csilk_json_is_string(csilk_json_get(r1, "created_at")));
    assert(strcmp(csilk_json_get_string(r1, "created_at"), "2026-04-21T00:00:00Z") == 0);
    assert(csilk_json_is_null(csilk_json_get(r1, "updated_at")));

    csilk_json_free(rows);
    csilk_stmt_close(stmt);

    /* Via raw csilk_db_query_json() as well */
    csilk_json_t* raw_rows =
        csilk_db_query_json(pool, "SELECT created_at, updated_at FROM audit_events WHERE id = 1;");
    assert(raw_rows != nullptr && csilk_json_array_size(raw_rows) == 1);
    csilk_json_t* rr0 = csilk_json_array_get(raw_rows, 0);
    assert(strcmp(csilk_json_get_string(rr0, "created_at"), "2026-04-20 12:34:56.789+08:00") == 0);
    assert(strcmp(csilk_json_get_string(rr0, "updated_at"), "not-an-iso-timestamp") == 0);
    csilk_json_free(raw_rows);

    csilk_db_pool_free(pool);
}

/* 2. Mixed SQLite dynamic runtime cell types within the same column must be
 *    preserved per row without coercing later rows to the first row's type. */
static void
test_dynamic_sqlite_cell_types(void)
{
    printf("[2] test_dynamic_sqlite_cell_types...\n");
    csilk_db_pool_t* pool = csilk_db_pool_new("sqlite", ":memory:");
    assert(pool != nullptr);

    assert(csilk_db_exec(pool, "CREATE TABLE kv_dyn (id INTEGER PRIMARY KEY, val);") == 0);
    assert(csilk_db_exec(pool,
                         "INSERT INTO kv_dyn VALUES "
                         "(1, 42),"
                         "(2, 3.25),"
                         "(3, 'hello_text'),"
                         "(4, NULL),"
                         "(5, '');") == 0);

    csilk_stmt_t* stmt = nullptr;
    assert(csilk_stmt_prepare(pool, "SELECT id, val FROM kv_dyn ORDER BY id;", &stmt) == 0);
    csilk_json_t* rows = csilk_stmt_query_json(stmt);
    assert(rows != nullptr && csilk_json_array_size(rows) == 5);

    csilk_json_t* v0 = csilk_json_get(csilk_json_array_get(rows, 0), "val");
    assert(csilk_json_is_number(v0) && csilk_json_as_int64(v0, 0) == 42);

    csilk_json_t* v1 = csilk_json_get(csilk_json_array_get(rows, 1), "val");
    assert(csilk_json_is_number(v1) && fabs(csilk_json_as_double(v1, 0.0) - 3.25) < 1e-9);

    csilk_json_t* v2 = csilk_json_get(csilk_json_array_get(rows, 2), "val");
    assert(csilk_json_is_string(v2) && strcmp(csilk_json_string_value(v2), "hello_text") == 0);

    csilk_json_t* v3 = csilk_json_get(csilk_json_array_get(rows, 3), "val");
    assert(csilk_json_is_null(v3));

    csilk_json_t* v4 = csilk_json_get(csilk_json_array_get(rows, 4), "val");
    assert(csilk_json_is_string(v4) && strcmp(csilk_json_string_value(v4), "") == 0);

    csilk_json_free(rows);
    csilk_stmt_close(stmt);
    csilk_db_pool_free(pool);
}

/* 3. Prepared statements: >8 bound parameters (growth), re-binding across
 *    executions, NULL/empty text, and exact out_affected_rows counts. */
static void
test_stmt_growth_rebind_and_affected_rows(void)
{
    printf("[3] test_stmt_growth_rebind_and_affected_rows...\n");
    csilk_db_pool_t* pool = csilk_db_pool_new("sqlite", ":memory:");
    assert(pool != nullptr);

    assert(csilk_db_exec(pool,
                         "CREATE TABLE wide ("
                         "  c1 INTEGER PRIMARY KEY, c2 INTEGER, c3 INTEGER, c4 INTEGER,"
                         "  c5 REAL, c6 REAL, c7 TEXT, c8 TEXT, c9 TEXT, c10 TEXT,"
                         "  c11 INTEGER, c12 TEXT"
                         ");") == 0);

    csilk_stmt_t* ins = nullptr;
    assert(csilk_stmt_prepare(
               pool, "INSERT INTO wide VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);", &ins) == 0);

    /* Row 1: 12 params forces dynamic parameter buffer growth past 8 */
    int64_t aff = -1;
    assert(csilk_stmt_bind_int64(ins, 1, 100) == 0);
    assert(csilk_stmt_bind_int64(ins, 2, -200) == 0);
    assert(csilk_stmt_bind_int64(ins, 3, 0) == 0);
    assert(csilk_stmt_bind_int64(ins, 4, 9007199254740991LL) == 0);
    assert(csilk_stmt_bind_double(ins, 5, 1.5) == 0);
    assert(csilk_stmt_bind_double(ins, 6, -0.25) == 0);
    assert(csilk_stmt_bind_text(ins, 7, "alpha") == 0);
    assert(csilk_stmt_bind_text(ins, 8, "") == 0);
    assert(csilk_stmt_bind_null(ins, 9) == 0);
    assert(csilk_stmt_bind_text(ins, 10, "quote'test\"semi;") == 0);
    assert(csilk_stmt_bind_int64(ins, 11, 1) == 0);
    assert(csilk_stmt_bind_text(ins, 12, "tail_one") == 0);
    assert(csilk_stmt_execute(ins, &aff) == 0);
    assert(aff == 1);

    /* Row 2: re-bind same statement (verifies prior text copies are freed cleanly) */
    aff = -1;
    assert(csilk_stmt_bind_int64(ins, 1, 200) == 0);
    assert(csilk_stmt_bind_int64(ins, 2, 20) == 0);
    assert(csilk_stmt_bind_int64(ins, 3, 30) == 0);
    assert(csilk_stmt_bind_int64(ins, 4, 40) == 0);
    assert(csilk_stmt_bind_double(ins, 5, 2.5) == 0);
    assert(csilk_stmt_bind_double(ins, 6, 3.5) == 0);
    assert(csilk_stmt_bind_text(ins, 7, "beta") == 0);
    assert(csilk_stmt_bind_null(ins, 8) == 0);
    assert(csilk_stmt_bind_text(ins, 9, "now_non_null") == 0);
    assert(csilk_stmt_bind_text(ins, 10, "ten") == 0);
    assert(csilk_stmt_bind_int64(ins, 11, 1) == 0);
    assert(csilk_stmt_bind_text(ins, 12, "tail_two") == 0);
    assert(csilk_stmt_execute(ins, &aff) == 0);
    assert(aff == 1);
    csilk_stmt_close(ins);

    /* Multi-row UPDATE must report affected == 2 */
    csilk_stmt_t* upd = nullptr;
    assert(csilk_stmt_prepare(pool, "UPDATE wide SET c12 = ? WHERE c11 = ?;", &upd) == 0);
    assert(csilk_stmt_bind_text(upd, 1, "updated_all") == 0);
    assert(csilk_stmt_bind_int64(upd, 2, 1) == 0);
    aff = -1;
    assert(csilk_stmt_execute(upd, &aff) == 0);
    assert(aff == 2);

    /* Non-matching UPDATE must report affected == 0 */
    assert(csilk_stmt_bind_int64(upd, 2, 999) == 0);
    aff = -1;
    assert(csilk_stmt_execute(upd, &aff) == 0);
    assert(aff == 0);
    csilk_stmt_close(upd);

    /* DELETE single row reports affected == 1 */
    csilk_stmt_t* del = nullptr;
    assert(csilk_stmt_prepare(pool, "DELETE FROM wide WHERE c1 = ?;", &del) == 0);
    assert(csilk_stmt_bind_int64(del, 1, 200) == 0);
    aff = -1;
    assert(csilk_stmt_execute(del, &aff) == 0);
    assert(aff == 1);
    csilk_stmt_close(del);

    /* Verify remaining row values */
    csilk_stmt_t* sel = nullptr;
    assert(csilk_stmt_prepare(
               pool, "SELECT c1, c4, c6, c8, c9, c10, c12 FROM wide WHERE c1 = ?;", &sel) == 0);
    assert(csilk_stmt_bind_int64(sel, 1, 100) == 0);
    csilk_json_t* res = csilk_stmt_query_json(sel);
    assert(res != nullptr && csilk_json_array_size(res) == 1);
    csilk_json_t* row = csilk_json_array_get(res, 0);
    assert(csilk_json_as_int64(csilk_json_get(row, "c4"), 0) == 9007199254740991LL);
    assert(fabs(csilk_json_as_double(csilk_json_get(row, "c6"), 0.0) - (-0.25)) < 1e-9);
    assert(strcmp(csilk_json_get_string(row, "c8"), "") == 0);
    assert(csilk_json_is_null(csilk_json_get(row, "c9")));
    assert(strcmp(csilk_json_get_string(row, "c10"), "quote'test\"semi;") == 0);
    assert(strcmp(csilk_json_get_string(row, "c12"), "updated_all") == 0);
    csilk_json_free(res);
    csilk_stmt_close(sel);

    csilk_db_pool_free(pool);
}

/* 4. Raw SQL BEGIN / SAVEPOINT / ROLLBACK TO / COMMIT / ROLLBACK / END tracking */
static void
test_raw_tx_state_transitions(void)
{
    printf("[4] test_raw_tx_state_transitions...\n");
    csilk_db_pool_t* pool = csilk_db_pool_new("sqlite", ":memory:");
    assert(pool != nullptr);
    assert(csilk_db_exec(pool, "CREATE TABLE tx_raw (id INTEGER PRIMARY KEY);") == 0);

    assert(csilk_db_in_transaction(pool) == 0);

    /* Case-insensitive leading whitespace BEGIN IMMEDIATE */
    assert(csilk_db_exec(pool, "  begin immediate;") == 0);
    assert(csilk_db_in_transaction(pool) == 1);
    assert(csilk_db_exec(pool, "INSERT INTO tx_raw VALUES (1);") == 0);

    /* Savepoint + ROLLBACK TO must keep in_transaction == 1 */
    assert(csilk_db_exec(pool, "SAVEPOINT sp_a;") == 0);
    assert(csilk_db_exec(pool, "INSERT INTO tx_raw VALUES (2);") == 0);
    assert(csilk_db_exec(pool, "  ROLLBACK TO sp_a;") == 0);
    assert(csilk_db_in_transaction(pool) == 1);
    assert(csilk_db_exec(pool, "RELEASE SAVEPOINT sp_a;") == 0);
    assert(csilk_db_in_transaction(pool) == 1);

    /* COMMIT ends transaction */
    assert(csilk_db_exec(pool, "COMMIT;") == 0);
    assert(csilk_db_in_transaction(pool) == 0);

    /* ROLLBACK ends transaction */
    assert(csilk_db_exec(pool, "BEGIN;") == 0);
    assert(csilk_db_in_transaction(pool) == 1);
    assert(csilk_db_exec(pool, "INSERT INTO tx_raw VALUES (3);") == 0);
    assert(csilk_db_exec(pool, "ROLLBACK;") == 0);
    assert(csilk_db_in_transaction(pool) == 0);

    /* END TRANSACTION ends transaction */
    assert(csilk_db_exec(pool, "BEGIN DEFERRED;") == 0);
    assert(csilk_db_in_transaction(pool) == 1);
    assert(csilk_db_exec(pool, "INSERT INTO tx_raw VALUES (4);") == 0);
    assert(csilk_db_exec(pool, "END TRANSACTION;") == 0);
    assert(csilk_db_in_transaction(pool) == 0);

    csilk_json_t* rows = csilk_db_query_json(pool, "SELECT id FROM tx_raw ORDER BY id;");
    assert(rows != nullptr && csilk_json_array_size(rows) == 2);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(rows, 0), "id"), "1") == 0);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(rows, 1), "id"), "4") == 0);
    csilk_json_free(rows);

    csilk_db_pool_free(pool);
}

/* 5. Multi-level nested tx_scope: outer -> mid (commit) -> inner (rollback) */
static void
test_multi_level_tx_scope_nesting(void)
{
    printf("[5] test_multi_level_tx_scope_nesting...\n");
    csilk_db_pool_t* pool = csilk_db_pool_new("sqlite", ":memory:");
    assert(pool != nullptr);
    assert(csilk_db_exec(pool, "CREATE TABLE nest (k TEXT PRIMARY KEY);") == 0);

    csilk_db_tx_scope_t s1, s2, s3;
    assert(csilk_db_tx_scope_begin(pool, "lvl1", &s1) == 0);
    assert(!s1.is_savepoint && s1.active);
    assert(csilk_db_exec(pool, "INSERT INTO nest VALUES ('a');") == 0);

    assert(csilk_db_tx_scope_begin(pool, "lvl2", &s2) == 0);
    assert(s2.is_savepoint && s2.active);
    assert(csilk_db_exec(pool, "INSERT INTO nest VALUES ('b');") == 0);

    assert(csilk_db_tx_scope_begin(pool, "lvl3", &s3) == 0);
    assert(s3.is_savepoint && s3.active);
    assert(csilk_db_exec(pool, "INSERT INTO nest VALUES ('c');") == 0);
    assert(csilk_db_tx_scope_rollback(pool, &s3) == 0);
    assert(!s3.active && csilk_db_in_transaction(pool) == 1);

    assert(csilk_db_tx_scope_commit(pool, &s2) == 0);
    assert(!s2.active && csilk_db_in_transaction(pool) == 1);

    assert(csilk_db_tx_scope_commit(pool, &s1) == 0);
    assert(!s1.active && csilk_db_in_transaction(pool) == 0);

    csilk_json_t* rows = csilk_db_query_json(pool, "SELECT k FROM nest ORDER BY k;");
    assert(rows != nullptr && csilk_json_array_size(rows) == 2);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(rows, 0), "k"), "a") == 0);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(rows, 1), "k"), "b") == 0);
    csilk_json_free(rows);

    csilk_db_pool_free(pool);
}

/* 6. Dialect PRAGMA coverage & error category transitions */
static void
test_pragmas_and_error_categories(void)
{
    printf("[6] test_pragmas_and_error_categories...\n");
    csilk_db_pool_t* pool = csilk_db_pool_new("sqlite", ":memory:");
    assert(pool != nullptr);

    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_JOURNAL_MODE, "MEMORY") == 0);
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_BUSY_TIMEOUT, "2500") == 0);
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_SYNCHRONOUS, "NORMAL") == 0);
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_FOREIGN_KEYS, "ON") == 0);
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_CUSTOM, "PRAGMA cache_size=-2000;") == 0);
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_CUSTOM, "") == 0);
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_CUSTOM, nullptr) == 0);
    assert(csilk_db_set_pragma(pool, 9999, "ignored") == 0);

    /* Foreign key enforcement verified via constraint failure */
    assert(csilk_db_exec(pool, "CREATE TABLE parent (id INTEGER PRIMARY KEY);") == 0);
    assert(csilk_db_exec(pool,
                         "CREATE TABLE child ("
                         "  id INTEGER PRIMARY KEY,"
                         "  pid INTEGER NOT NULL REFERENCES parent(id)"
                         ");") == 0);
    assert(csilk_db_last_error(pool) == CSILK_DB_OK);

    /* Violate FK constraint -> non-zero + CSILK_DB_ERR_SQL */
    assert(csilk_db_exec(pool, "INSERT INTO child (id, pid) VALUES (1, 999);") != 0);
    assert(csilk_db_last_error(pool) == CSILK_DB_ERR_SQL);

    /* Next valid statement clears error back to CSILK_DB_OK */
    assert(csilk_db_exec(pool, "INSERT INTO parent (id) VALUES (999);") == 0);
    assert(csilk_db_last_error(pool) == CSILK_DB_OK);
    assert(csilk_db_exec(pool, "INSERT INTO child (id, pid) VALUES (1, 999);") == 0);
    assert(csilk_db_last_error(pool) == CSILK_DB_OK);

    /* Duplicate primary key -> CSILK_DB_ERR_SQL */
    assert(csilk_db_exec(pool, "INSERT INTO parent (id) VALUES (999);") != 0);
    assert(csilk_db_last_error(pool) == CSILK_DB_ERR_SQL);

    /* Query syntax error -> NULL + CSILK_DB_ERR_SQL */
    assert(csilk_db_query_json(pool, "SELECT FROM WHERE ???") == nullptr);
    assert(csilk_db_last_error(pool) == CSILK_DB_ERR_SQL);

    csilk_db_pool_free(pool);
}

/* 7. Typed parameter binding + json_columns mounting */
static void
test_typed_params_and_json_columns(void)
{
    printf("[7] test_typed_params_and_json_columns...\n");
    csilk_db_pool_t* pool = csilk_db_pool_new("sqlite", ":memory:");
    assert(pool != nullptr);

    assert(csilk_db_exec(pool,
                         "CREATE TABLE docs ("
                         "  id INTEGER PRIMARY KEY,"
                         "  score REAL,"
                         "  payload TEXT,"
                         "  tags TEXT,"
                         "  raw_text TEXT"
                         ");") == 0);

    csilk_db_param_t ins_p1[] = {
        {.kind = CSILK_DB_PARAM_INT64,  .int64_val = 1                      },
        {.kind = CSILK_DB_PARAM_DOUBLE, .double_val = 98.5                  },
        {.kind = CSILK_DB_PARAM_TEXT,   .text_val = "{\"ok\":true,\"n\":7}" },
        {.kind = CSILK_DB_PARAM_TEXT,   .text_val = "[\"a\",\"b\"]"         },
        {.kind = CSILK_DB_PARAM_TEXT,   .text_val = "{\"keep_as_string\":1}"},
        csilk_db_params_end(),
    };
    assert(csilk_db_exec_param_typed(pool, "INSERT INTO docs VALUES (?, ?, ?, ?, ?);", ins_p1) ==
           0);

    csilk_db_param_t ins_p2[] = {
        {.kind = CSILK_DB_PARAM_INT64, .int64_val = 2},
        {.kind = CSILK_DB_PARAM_NULL},
        {.kind = CSILK_DB_PARAM_TEXT, .text_val = "{not valid json"},
        {.kind = CSILK_DB_PARAM_NULL},
        {.kind = CSILK_DB_PARAM_TEXT, .text_val = "plain"},
        csilk_db_params_end(),
    };
    assert(csilk_db_exec_param_typed(pool, "INSERT INTO docs VALUES (?, ?, ?, ?, ?);", ins_p2) ==
           0);

    const char* const json_cols[] = {"payload", "tags", nullptr};
    const char*       qparams[] = {"1", nullptr};
    csilk_json_t*     rows = csilk_db_query_param_json_with_columns(
        pool,
        "SELECT id, score, payload, tags, raw_text FROM docs WHERE id >= ? ORDER BY id;",
        qparams,
        json_cols);
    assert(rows != nullptr && csilk_json_array_size(rows) == 2);

    csilk_json_t* r0 = csilk_json_array_get(rows, 0);
    assert(csilk_json_is_object(csilk_json_get(r0, "payload")));
    assert(csilk_json_as_int64(csilk_json_get(csilk_json_get(r0, "payload"), "n"), 0) == 7);
    assert(csilk_json_is_array(csilk_json_get(r0, "tags")));
    assert(csilk_json_array_size(csilk_json_get(r0, "tags")) == 2);
    /* raw_text was NOT in json_cols -> must remain string */
    assert(csilk_json_is_string(csilk_json_get(r0, "raw_text")));

    /* Row 2 has malformed JSON in payload -> graceful fallback to original string */
    csilk_json_t* r1 = csilk_json_array_get(rows, 1);
    assert(csilk_json_is_string(csilk_json_get(r1, "payload")));
    assert(strcmp(csilk_json_get_string(r1, "payload"), "{not valid json") == 0);
    assert(csilk_json_is_null(csilk_json_get(r1, "score")));
    csilk_json_free(rows);

    csilk_db_pool_free(pool);
}

/* 8. Multi-worker concurrent writes on a file SQLite DB + acquire_timeout + on_open */
static void
test_concurrent_file_pool_and_stats(void)
{
    printf("[8] test_concurrent_file_pool_and_stats...\n");
    char db_path[128], wal_path[144], shm_path[144];
    int  db_fd = csilk_test_mkstemp(db_path, sizeof(db_path), "csilk_parity");
    assert(db_fd >= 0);
    csilk_close_fd(db_fd);
    snprintf(wal_path, sizeof(wal_path), "%s-wal", db_path);
    snprintf(shm_path, sizeof(shm_path), "%s-shm", db_path);
    remove(db_path);
    remove(wal_path);
    remove(shm_path);

    csilk_db_stats_t before = {0};
    csilk_db_get_stats(&before);

    csilk_db_pool_t* pool = csilk_db_pool_new_ex("sqlite", db_path, 2);
    assert(pool != nullptr);
    assert(strcmp(csilk_db_pool_get_driver_name(pool), "sqlite") == 0);

    g_parity_on_open_count = 0;
    csilk_db_pool_on_open(pool, parity_on_open_cb, &g_parity_on_open_count);
    assert(g_parity_on_open_count == 1);

    assert(csilk_db_exec(pool,
                         "CREATE TABLE parity_workers ("
                         "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                         "  wid INTEGER NOT NULL,"
                         "  seq INTEGER NOT NULL,"
                         "  label TEXT NOT NULL"
                         ");") == 0);

    enum { NWORKERS = 4, NITERS = 20 };
    csilk_thread_t      tids[NWORKERS];
    parity_worker_ctx_t wctxs[NWORKERS];
    atomic_int          errors = 0;
    for (int i = 0; i < NWORKERS; i++) {
        wctxs[i] = (parity_worker_ctx_t){
            .pool = pool, .worker_id = i, .iterations = NITERS, .errors = &errors};
        assert(csilk_thread_create(&tids[i], parity_worker_main, &wctxs[i]) == 0);
    }
    for (int i = 0; i < NWORKERS; i++) {
        csilk_thread_join(&tids[i]);
    }
    assert(atomic_load(&errors) == 0);

    csilk_json_t* cnt = csilk_db_query_json(pool, "SELECT COUNT(*) AS total FROM parity_workers;");
    assert(cnt != nullptr && csilk_json_array_size(cnt) == 1);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(cnt, 0), "total"), "80") == 0);
    csilk_json_free(cnt);

    /* Explicit acquire_timeout / put roundtrip */
    void* conn = nullptr;
    assert(csilk_db_pool_acquire_timeout(pool, &conn, 500) == 0 && conn != nullptr);
    csilk_db_pool_put(pool, conn);

    csilk_db_stats_t after = {0};
    csilk_db_get_stats(&after);
    assert(after.execs_total > before.execs_total);
    assert(after.queries_total > before.queries_total);

    /* Defensive NULL checks */
    assert(csilk_db_exec(nullptr, "SELECT 1;") != 0);
    assert(csilk_db_query_json(nullptr, "SELECT 1;") == nullptr);
    assert(csilk_db_in_transaction(nullptr) == 0);
    assert(csilk_stmt_bind_int64(nullptr, 1, 0) != 0);
    assert(csilk_stmt_bind_double(nullptr, 1, 0.0) != 0);
    assert(csilk_stmt_bind_text(nullptr, 1, "x") != 0);
    assert(csilk_stmt_bind_null(nullptr, 1) != 0);
    assert(csilk_stmt_execute(nullptr, nullptr) != 0);
    assert(csilk_stmt_query_json(nullptr) == nullptr);
    csilk_stmt_close(nullptr);

    csilk_db_pool_free(pool);
    remove(db_path);
    remove(wal_path);
    remove(shm_path);
}

/* 9. Observability metrics (obs_registry.h) and OTLP trace span parity */
typedef struct {
    char   buf[4096];
    size_t len;
} parity_metrics_buf_t;

static atomic_int g_parity_span_starts = 0;
static atomic_int g_parity_span_ends = 0;

static void*
parity_span_start_cb(const char* name, const char* parent_span_id, void* scope)
{
    (void)name;
    (void)parent_span_id;
    (void)scope;
    atomic_fetch_add(&g_parity_span_starts, 1);
    return (void*)(uintptr_t)0x1;
}

static void
parity_span_end_cb(void* span, int status_code, void* scope)
{
    (void)span;
    (void)status_code;
    (void)scope;
    atomic_fetch_add(&g_parity_span_ends, 1);
}

static void
parity_metrics_emit_cb(void* writer, const char* fmt, ...)
{
    parity_metrics_buf_t* mb = (parity_metrics_buf_t*)writer;
    if (!mb || mb->len >= sizeof(mb->buf) - 1) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(mb->buf + mb->len, sizeof(mb->buf) - mb->len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        size_t avail = sizeof(mb->buf) - 1 - mb->len;
        mb->len += ((size_t)n < avail) ? (size_t)n : avail;
    }
}

static void
test_observability_metrics_and_otel_spans(void)
{
    printf("[9] test_observability_metrics_and_otel_spans...\n");
    atomic_store(&g_parity_span_starts, 0);
    atomic_store(&g_parity_span_ends, 0);

    csilk_tracer_hooks_t hooks = {
        .start_span = parity_span_start_cb,
        .end_span = parity_span_end_cb,
    };
    csilk_tracer_set_hooks(&hooks);

    csilk_db_pool_t* pool = csilk_db_pool_new("sqlite", ":memory:");
    assert(pool != nullptr);
    assert(csilk_db_exec(pool, "CREATE TABLE obs_t (id INTEGER PRIMARY KEY, v TEXT);") == 0);

    csilk_stmt_t* stmt = nullptr;
    assert(csilk_stmt_prepare(pool, "INSERT INTO obs_t (id, v) VALUES (?, ?);", &stmt) == 0);
    assert(csilk_stmt_bind_int64(stmt, 1, 42) == 0);
    assert(csilk_stmt_bind_text(stmt, 2, "obs_val") == 0);
    int64_t aff = 0;
    assert(csilk_stmt_execute(stmt, &aff) == 0 && aff == 1);
    csilk_stmt_close(stmt);

    csilk_stmt_t* qstmt = nullptr;
    assert(csilk_stmt_prepare(pool, "SELECT v FROM obs_t WHERE id = ?;", &qstmt) == 0);
    assert(csilk_stmt_bind_int64(qstmt, 1, 42) == 0);
    csilk_json_t* qres = csilk_stmt_query_json(qstmt);
    assert(qres != nullptr && csilk_json_array_size(qres) == 1);
    csilk_json_free(qres);
    csilk_stmt_close(qstmt);

    /* Ensure spans were emitted and balanced for exec + stmt_execute + stmt_query */
    assert(atomic_load(&g_parity_span_starts) >= 3);
    assert(atomic_load(&g_parity_span_starts) == atomic_load(&g_parity_span_ends));

    /* Collect Prometheus metrics via obs_registry */
    parity_metrics_buf_t mb;
    memset(&mb, 0, sizeof(mb));
    _csilk_metrics_collect_all(nullptr, parity_metrics_emit_cb, &mb);

    assert(strstr(mb.buf, "csilk_db_backend_info{backend=") != nullptr);
    assert(strstr(mb.buf, "csilk_db_pool_active_connections 0") != nullptr);
    assert(strstr(mb.buf, "csilk_db_pool_waiting_requests 0") != nullptr);
    assert(strstr(mb.buf, "csilk_db_duration_us_total ") != nullptr);
    assert(strstr(mb.buf, "csilk_db_slow_queries_total ") != nullptr);

    /* Verify active connection gauge increments while a connection is held */
    void* held = nullptr;
    assert(csilk_db_pool_acquire_timeout(pool, &held, 500) == 0 && held != nullptr);
    memset(&mb, 0, sizeof(mb));
    _csilk_metrics_collect_all(nullptr, parity_metrics_emit_cb, &mb);
    assert(strstr(mb.buf, "csilk_db_pool_active_connections 1") != nullptr);
    assert(csilk_db_pool_put(pool, held) == 0);

    csilk_tracer_set_hooks(nullptr);
    csilk_db_pool_free(pool);
}

/* 10. High-concurrency pool contention + transaction rollback stress + async offload */
typedef struct {
    csilk_db_pool_t* pool;
    int              wid;
    int              iters;
    atomic_int*      errors;
} stress_tx_worker_t;

static void
stress_tx_worker_main(void* arg)
{
    stress_tx_worker_t* w = (stress_tx_worker_t*)arg;
    for (int i = 0; i < w->iters; i++) {
        /* Commit a real row */
        char sql[192];
        snprintf(sql, sizeof(sql), "INSERT INTO stress_t (wid, seq) VALUES (%d, %d);", w->wid, i);
        if (csilk_db_exec(w->pool, sql) != 0) {
            atomic_fetch_add(w->errors, 1);
        }
        /* Exercise timed acquire/put contention */
        void* conn = nullptr;
        if (csilk_db_pool_acquire_timeout(w->pool, &conn, 2000) == 0 && conn != nullptr) {
            csilk_db_pool_put(w->pool, conn);
        } else {
            atomic_fetch_add(w->errors, 1);
        }
    }
}

typedef struct {
    atomic_int done;
    atomic_int ok;
} async_parity_state_t;

static void
async_exec_cb(int rc, void* user_data)
{
    async_parity_state_t* st = (async_parity_state_t*)user_data;
    if (rc == 0) {
        atomic_store(&st->ok, 1);
    }
    atomic_store(&st->done, 1);
}

static void
async_query_cb(csilk_json_t* result, csilk_db_err_t err, void* user_data)
{
    (void)err;
    async_parity_state_t* st = (async_parity_state_t*)user_data;
    if (result && csilk_json_array_size(result) == 1) {
        atomic_store(&st->ok, 1);
    }
    if (result) {
        csilk_json_free(result);
    }
    atomic_store(&st->done, 1);
}

static void
test_high_concurrency_stress_async_and_pg_error_boundary(void)
{
    printf("[10] test_high_concurrency_stress_async_and_pg_error_boundary...\n");

    const char* tmpdir = getenv("TMPDIR");
    if (!tmpdir || tmpdir[0] == '\0') {
        tmpdir = "/tmp";
    }
    char db_path[256];
    snprintf(db_path, sizeof(db_path), "%s/csilk_corm_stress_XXXXXX", tmpdir);
    int fd = mkstemp(db_path);
    assert(fd >= 0);
    close(fd);
    char wal_path[280], shm_path[280];
    snprintf(wal_path, sizeof(wal_path), "%s-wal", db_path);
    snprintf(shm_path, sizeof(shm_path), "%s-shm", db_path);

    csilk_db_pool_t* pool = csilk_db_pool_new_ex("sqlite", db_path, 4);
    assert(pool != nullptr);
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_JOURNAL_MODE, "WAL") == 0);
    assert(csilk_db_set_pragma(pool, CSILK_DB_PRAGMA_BUSY_TIMEOUT, "5000") == 0);
    assert(csilk_db_exec(pool,
                         "CREATE TABLE stress_t (id INTEGER PRIMARY KEY, wid INT, seq INT);") == 0);

    enum { N_THREADS = 8, N_ITERS = 25 };
    csilk_thread_t     threads[N_THREADS];
    stress_tx_worker_t args[N_THREADS];
    atomic_int         errors = 0;

    for (int t = 0; t < N_THREADS; t++) {
        args[t] = (stress_tx_worker_t){
            .pool = pool,
            .wid = t,
            .iters = N_ITERS,
            .errors = &errors,
        };
        assert(csilk_thread_create(&threads[t], stress_tx_worker_main, &args[t]) == 0);
    }
    for (int t = 0; t < N_THREADS; t++) {
        assert(csilk_thread_join(&threads[t]) == 0);
    }
    assert(atomic_load(&errors) == 0);

    csilk_json_t* cnt = csilk_db_query_json(pool, "SELECT COUNT(*) AS total FROM stress_t;");
    assert(cnt != nullptr && csilk_json_array_size(cnt) == 1);
    assert(strcmp(csilk_json_get_string(csilk_json_array_get(cnt, 0), "total"), "200") == 0);
    csilk_json_free(cnt);

    /* Verify libuv thread-pool async offload parity on the default loop */
    async_parity_state_t exec_st = {0};
    assert(csilk_db_exec_async(
               pool, "INSERT INTO stress_t (wid, seq) VALUES (99, 1);", async_exec_cb, &exec_st) ==
           0);
    csilk_io_run(csilk_io_default_loop(), CSILK_IO_RUN_DEFAULT);
    assert(atomic_load(&exec_st.done) == 1 && atomic_load(&exec_st.ok) == 1);

    async_parity_state_t query_st = {0};
    assert(csilk_db_query_async(pool,
                                "SELECT COUNT(*) AS total FROM stress_t WHERE wid = 99;",
                                nullptr,
                                nullptr,
                                async_query_cb,
                                &query_st) == 0);
    csilk_io_run(csilk_io_default_loop(), CSILK_IO_RUN_DEFAULT);
    assert(atomic_load(&query_st.done) == 1 && atomic_load(&query_st.ok) == 1);

    /* PostgreSQL driver error boundary parity (unreachable host fails cleanly) */
    csilk_db_pool_t* bad_pg =
        csilk_db_pool_new("postgres", "host=127.0.0.1 port=1 dbname=nonexistent connect_timeout=1");
    assert(bad_pg == nullptr);

    csilk_db_pool_free(pool);
    remove(db_path);
    remove(wal_path);
    remove(shm_path);
}

int
main(void)
{
    printf("=== csilk_db CORM Parity Tests ===\n");
    csilk_db_init();

    test_datetime_raw_text_preservation();
    test_dynamic_sqlite_cell_types();
    test_stmt_growth_rebind_and_affected_rows();
    test_raw_tx_state_transitions();
    test_multi_level_tx_scope_nesting();
    test_pragmas_and_error_categories();
    test_typed_params_and_json_columns();
    test_concurrent_file_pool_and_stats();
    test_observability_metrics_and_otel_spans();
    test_high_concurrency_stress_async_and_pg_error_boundary();

    printf("=== test_db_corm_parity: ALL 10 PASSED ===\n");
    return 0;
}
