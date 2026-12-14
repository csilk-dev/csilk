/**
 * @file corm_driver.c
 * @brief CORM-backed database drivers ("sqlite" and "postgres") for csilk_db.
 *
 * Implements the csilk_db_driver_t vtable on top of CORM (corm_t,
 * corm_exec_affected, corm_exec_params_affected, corm_raw, corm_raw_params)
 * while preserving csilk_db's frozen 69-symbol ABI, driver names ("sqlite" /
 * "postgres"), type-preserving JSON results, prepared statement contracts,
 * error categories, dialect pragmas, and transaction savepoint semantics.
 *
 * @copyright MIT License
 */

#include "csilk/core/json/json.h"
#include "csilk/core/log.h"
#include "csilk/core/sync.h"
#include "csilk/drivers/db.h"
#include "db_internal.h"

#include <corm/corm.h>
#include <ctype.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    corm_t*    db;
    corm_err_t last_err;
    bool       is_postgres;
    int        raw_tx_active;
} corm_csilk_conn_t;

typedef struct {
    char*         sql;
    corm_value_t* params;
    char**        owned_strs;
    int           param_cap;
    int           param_count;
} corm_csilk_stmt_t;

static int corm_drv_sqlite_connect(csilk_db_pool_t* pool, const char* dsn);
static int corm_drv_disconnect(csilk_db_pool_t* pool);
static int corm_drv_query(csilk_db_pool_t* pool, const char* sql, csilk_db_result_t* result);
static int corm_drv_exec(csilk_db_pool_t* pool, const char* sql);
static int corm_drv_tx_begin(csilk_db_pool_t* pool);
static int corm_drv_tx_commit(csilk_db_pool_t* pool);
static int corm_drv_tx_rollback(csilk_db_pool_t* pool);
static int corm_drv_in_transaction(csilk_db_pool_t* pool);
static int corm_drv_stmt_prepare(csilk_db_pool_t* pool, const char* sql, csilk_stmt_t** out_stmt);
static int corm_drv_stmt_bind_int64(csilk_stmt_t* stmt, int index, int64_t val);
static int corm_drv_stmt_bind_double(csilk_stmt_t* stmt, int index, double val);
static int corm_drv_stmt_bind_text(csilk_stmt_t* stmt, int index, const char* val);
static int corm_drv_stmt_bind_null(csilk_stmt_t* stmt, int index);
static int corm_drv_stmt_execute(csilk_stmt_t* stmt, int64_t* out_affected_rows);
static csilk_json_t* corm_drv_stmt_query_json(csilk_stmt_t* stmt);
static void          corm_drv_stmt_close(csilk_stmt_t* stmt);
static void          corm_drv_free_result(csilk_db_result_t* result);
static int           corm_drv_last_error(csilk_db_pool_t* pool, csilk_db_err_t* out_err);
static int           corm_drv_sqlite_set_pragma(csilk_db_pool_t* pool, int kind, const char* value);
#ifdef HAS_POSTGRES
static int corm_drv_pg_connect(csilk_db_pool_t* pool, const char* dsn);
static int corm_drv_pg_set_pragma(csilk_db_pool_t* pool, int kind, const char* value);
#endif

static bool g_corm_initialized = false;

static bool
ascii_prefix_ieq(const char* s, const char* prefix)
{
    while (*prefix) {
        if (*s == '\0' || tolower((unsigned char)*s) != tolower((unsigned char)*prefix)) {
            return false;
        }
        s++;
        prefix++;
    }
    return true;
}

static bool
is_sql_word_boundary(char ch)
{
    return ch == '\0' || ch == ';' || isspace((unsigned char)ch);
}

/* Track raw SQL transaction transitions issued through csilk_db_exec()
 * (notably csilk_db_tx_scope_begin/commit/rollback, which emit BEGIN; /
 * COMMIT; / ROLLBACK; / SAVEPOINT ...; via exec()). */
static void
corm_update_raw_tx_state(corm_csilk_conn_t* conn, const char* sql)
{
    if (!conn || !sql) {
        return;
    }
    const char* p = sql;
    while (*p && isspace((unsigned char)*p)) {
        p++;
    }
    if (ascii_prefix_ieq(p, "begin") && is_sql_word_boundary(p[5])) {
        conn->raw_tx_active = 1;
        return;
    }
    if ((ascii_prefix_ieq(p, "commit") && is_sql_word_boundary(p[6])) ||
        (ascii_prefix_ieq(p, "end") && is_sql_word_boundary(p[3]))) {
        conn->raw_tx_active = 0;
        return;
    }
    if (ascii_prefix_ieq(p, "rollback") && is_sql_word_boundary(p[8])) {
        const char* rest = p + 8;
        while (*rest && isspace((unsigned char)*rest)) {
            rest++;
        }
        /* "ROLLBACK TO <savepoint>" stays inside the outer transaction. */
        if (ascii_prefix_ieq(rest, "to") && is_sql_word_boundary(rest[2])) {
            return;
        }
        if (ascii_prefix_ieq(rest, "transaction") && is_sql_word_boundary(rest[11])) {
            rest += 11;
            while (*rest && isspace((unsigned char)*rest)) {
                rest++;
            }
            if (ascii_prefix_ieq(rest, "to") && is_sql_word_boundary(rest[2])) {
                return;
            }
        }
        conn->raw_tx_active = 0;
    }
}

static csilk_db_err_t
corm_map_err_category(corm_err_t err)
{
    switch (err) {
    case CORM_OK:
        return CSILK_DB_OK;
    case CORM_ERR_BUSY:
    case CORM_ERR_LOCK:
    case CORM_ERR_TIMEOUT:
        return CSILK_DB_ERR_BUSY;
    case CORM_ERR_CONN:
    case CORM_ERR_AUTH:
    case CORM_ERR_RESET:
    case CORM_ERR_CLOSED:
    case CORM_ERR_DSN:
        return CSILK_DB_ERR_CONN;
    case CORM_ERR_NOMEM:
        return CSILK_DB_ERR_OOM;
    case CORM_ERR_UNSUPPORTED:
    case CORM_ERR_NOBACKEND:
        return CSILK_DB_ERR_DIALECT;
    default:
        return CSILK_DB_ERR_SQL;
    }
}

static void
corm_ensure_init(void)
{
    if (!g_corm_initialized) {
        (void)corm_init();
        g_corm_initialized = true;
    }
}

static int
corm_open_conn(csilk_db_pool_t* pool, const char* dsn, bool is_postgres)
{
    if (!pool || !dsn) {
        return -1;
    }
    corm_ensure_init();

    corm_config_t cfg = CORM_DEFAULT_CONFIG;
    cfg.timeout_ms = 5000;
    cfg.rewrite_placeholders = true;
    cfg.raw_datetime_as_text = !is_postgres;

    corm_t*    db = nullptr;
    corm_err_t err = corm_open_with_config(dsn, &cfg, &db);
    if (err != CORM_OK || !db) {
        const char* reason = corm_open_error();
        CSILK_LOG_E("csilk_db_corm: open failed (%s): %s",
                    corm_err_string(err),
                    reason ? reason : "unknown");
        return -1;
    }

    corm_csilk_conn_t* conn = calloc(1, sizeof(corm_csilk_conn_t));
    if (!conn) {
        (void)corm_close(db);
        return -1;
    }
    conn->db = db;
    conn->last_err = CORM_OK;
    conn->is_postgres = is_postgres;
    conn->raw_tx_active = 0;

    if (!is_postgres) {
        /* Match native sqlite.c defaults: WAL journal mode + 5s busy timeout.
         * Failures on :memory: or read-only URIs are non-fatal. */
        (void)corm_exec(db, "PRAGMA journal_mode=WAL;");
        (void)corm_exec(db, "PRAGMA busy_timeout=5000;");
    }

    csilk_db_pool_set_connection(pool, conn);
    return 0;
}

static int
corm_drv_sqlite_connect(csilk_db_pool_t* pool, const char* dsn)
{
    return corm_open_conn(pool, dsn, false);
}

#ifdef HAS_POSTGRES
static bool
pg_uri_append(char** pp, char* end, const char* s)
{
    size_t len = strlen(s);
    if ((size_t)(end - *pp) <= len) {
        return false;
    }
    memcpy(*pp, s, len);
    *pp += len;
    **pp = '\0';
    return true;
}

static bool
pg_uri_append_encoded(char** pp, char* end, const char* s)
{
    static const char hex[] = "0123456789ABCDEF";
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            if (end - *pp <= 1) {
                return false;
            }
            *(*pp)++ = (char)c;
        } else {
            if (end - *pp <= 3) {
                return false;
            }
            *(*pp)++ = '%';
            *(*pp)++ = hex[c >> 4];
            *(*pp)++ = hex[c & 0x0F];
        }
    }
    **pp = '\0';
    return true;
}

/* Convert a libpq keyword=value conninfo string (e.g.
 * "host=localhost port=5432 dbname=app user=pg password=pw") into a
 * postgres:// URI accepted by CORM's DSN parser. */
static bool
pg_kv_to_uri(const char* kv, char* out, size_t out_sz)
{
    char  host[256] = "localhost";
    char  port[32] = "";
    char  dbname[256] = "";
    char  user[256] = "";
    char  password[256] = "";
    char  extra[1024] = "";
    char* extra_p = extra;
    char* extra_end = extra + sizeof(extra);

    const char* p = kv;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (!*p) {
            break;
        }
        const char* kstart = p;
        while (*p && *p != '=' && !isspace((unsigned char)*p)) {
            p++;
        }
        size_t klen = (size_t)(p - kstart);
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }
        if (*p != '=' || klen == 0 || klen >= 64) {
            return false;
        }
        p++;
        while (*p && isspace((unsigned char)*p)) {
            p++;
        }

        char key[64];
        memcpy(key, kstart, klen);
        key[klen] = '\0';

        char   val[512];
        size_t vlen = 0;
        if (*p == '\'') {
            p++;
            while (*p && *p != '\'') {
                if (*p == '\\' && p[1] != '\0') {
                    p++;
                }
                if (vlen + 1 >= sizeof(val)) {
                    return false;
                }
                val[vlen++] = *p++;
            }
            if (*p == '\'') {
                p++;
            }
        } else {
            while (*p && !isspace((unsigned char)*p)) {
                if (vlen + 1 >= sizeof(val)) {
                    return false;
                }
                val[vlen++] = *p++;
            }
        }
        val[vlen] = '\0';

        if (strcmp(key, "host") == 0) {
            snprintf(host, sizeof(host), "%s", val);
        } else if (strcmp(key, "port") == 0) {
            snprintf(port, sizeof(port), "%s", val);
        } else if (strcmp(key, "dbname") == 0) {
            snprintf(dbname, sizeof(dbname), "%s", val);
        } else if (strcmp(key, "user") == 0) {
            snprintf(user, sizeof(user), "%s", val);
        } else if (strcmp(key, "password") == 0) {
            snprintf(password, sizeof(password), "%s", val);
        } else {
            if (extra_p != extra && !pg_uri_append(&extra_p, extra_end, "&")) {
                return false;
            }
            if (!pg_uri_append_encoded(&extra_p, extra_end, key) ||
                !pg_uri_append(&extra_p, extra_end, "=") ||
                !pg_uri_append_encoded(&extra_p, extra_end, val)) {
                return false;
            }
        }
    }

    char* op = out;
    char* oend = out + out_sz;
    if (!pg_uri_append(&op, oend, "postgres://")) {
        return false;
    }
    if (user[0]) {
        if (!pg_uri_append_encoded(&op, oend, user)) {
            return false;
        }
        if (password[0]) {
            if (!pg_uri_append(&op, oend, ":") || !pg_uri_append_encoded(&op, oend, password)) {
                return false;
            }
        }
        if (!pg_uri_append(&op, oend, "@")) {
            return false;
        }
    }
    if (!pg_uri_append_encoded(&op, oend, host)) {
        return false;
    }
    if (port[0]) {
        if (!pg_uri_append(&op, oend, ":") || !pg_uri_append(&op, oend, port)) {
            return false;
        }
    }
    if (dbname[0]) {
        if (!pg_uri_append(&op, oend, "/") || !pg_uri_append_encoded(&op, oend, dbname)) {
            return false;
        }
    }
    if (extra[0]) {
        if (!pg_uri_append(&op, oend, "?") || !pg_uri_append(&op, oend, extra)) {
            return false;
        }
    }
    return true;
}

static int
corm_drv_pg_connect(csilk_db_pool_t* pool, const char* dsn)
{
    if (!pool || !dsn) {
        return -1;
    }
    if (ascii_prefix_ieq(dsn, "postgres://") || ascii_prefix_ieq(dsn, "postgresql://")) {
        return corm_open_conn(pool, dsn, true);
    }
    char uri_buf[2048];
    if (!pg_kv_to_uri(dsn, uri_buf, sizeof(uri_buf))) {
        CSILK_LOG_E("csilk_db_corm: invalid PostgreSQL DSN");
        return -1;
    }
    return corm_open_conn(pool, uri_buf, true);
}
#endif

static int
corm_drv_disconnect(csilk_db_pool_t* pool)
{
    if (!pool) {
        return 0;
    }
    corm_csilk_conn_t* conn = (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool);
    if (!conn) {
        return 0;
    }
    if (conn->db) {
        while (corm_in_transaction(conn->db)) {
            if (corm_rollback(conn->db) != CORM_OK) {
                break;
            }
        }
        (void)corm_close(conn->db);
        conn->db = nullptr;
    }
    free(conn);
    csilk_db_pool_set_connection(pool, nullptr);
    return 0;
}

static char*
corm_value_to_cstr(const corm_value_t* v)
{
    if (!v || v->is_null) {
        return nullptr;
    }
    char buf[64];
    switch (v->type) {
    case CORM_INT:
    case CORM_INT64:
        snprintf(buf, sizeof(buf), "%" PRId64, v->v.i);
        return strdup(buf);
    case CORM_FLOAT:
    case CORM_DOUBLE:
        snprintf(buf, sizeof(buf), "%.17g", v->v.f);
        return strdup(buf);
    case CORM_BOOL:
        return strdup(v->v.b ? "true" : "false");
    case CORM_DATETIME:
        if (corm_datetime_to_iso(v->v.i, buf, sizeof(buf))) {
            return strdup(buf);
        }
        snprintf(buf, sizeof(buf), "%" PRId64, v->v.i);
        return strdup(buf);
    case CORM_BLOB: {
        char* out = malloc(v->v.blob.len + 1);
        if (!out) {
            return nullptr;
        }
        if (v->v.blob.data && v->v.blob.len > 0) {
            memcpy(out, v->v.blob.data, v->v.blob.len);
        }
        out[v->v.blob.len] = '\0';
        return out;
    }
    case CORM_TEXT:
    case CORM_STRING:
    case CORM_JSON:
    case CORM_JSONB:
    default:
        return strdup(v->v.s ? v->v.s : "");
    }
}

static int
corm_drv_query(csilk_db_pool_t* pool, const char* sql, csilk_db_result_t* result)
{
    if (!pool || !sql || !result) {
        return -1;
    }
    corm_csilk_conn_t* conn = (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool);
    if (!conn || !conn->db) {
        return -1;
    }

    corm_result_t* cres = nullptr;
    corm_err_t     err = corm_raw(conn->db, sql, &cres);
    conn->last_err = err;
    if (err != CORM_OK || !cres) {
        if (cres) {
            corm_result_release(cres);
        }
        return -1;
    }

    memset(result, 0, sizeof(*result));
    int ncols = corm_result_col_count(cres);
    int nrows = corm_result_row_count(cres);
    result->column_count = ncols;
    result->row_count = nrows;

    if (ncols > 0) {
        result->column_names = calloc((size_t)ncols, sizeof(char*));
        if (!result->column_names) {
            corm_result_release(cres);
            return -1;
        }
        for (int c = 0; c < ncols; c++) {
            const char* cname = corm_result_col_name(cres, c);
            result->column_names[c] = strdup(cname ? cname : "");
            if (!result->column_names[c]) {
                corm_drv_free_result(result);
                corm_result_release(cres);
                return -1;
            }
        }
    }

    if (nrows > 0) {
        result->rows = calloc((size_t)nrows, sizeof(csilk_db_row_t*));
        if (!result->rows) {
            corm_drv_free_result(result);
            corm_result_release(cres);
            return -1;
        }
        for (int r = 0; r < nrows; r++) {
            csilk_db_row_t* row = calloc(1, sizeof(csilk_db_row_t));
            if (!row) {
                result->row_count = r;
                corm_drv_free_result(result);
                corm_result_release(cres);
                return -1;
            }
            row->count = ncols;
            if (ncols > 0) {
                row->values = calloc((size_t)ncols, sizeof(char*));
                if (!row->values) {
                    free(row);
                    result->row_count = r;
                    corm_drv_free_result(result);
                    corm_result_release(cres);
                    return -1;
                }
                for (int c = 0; c < ncols; c++) {
                    corm_value_t* v = corm_result_value(cres, r, c);
                    if (v && !v->is_null) {
                        row->values[c] = corm_value_to_cstr(v);
                        if (!row->values[c]) {
                            result->rows[r] = row;
                            result->row_count = r + 1;
                            corm_drv_free_result(result);
                            corm_result_release(cres);
                            return -1;
                        }
                    }
                }
            }
            result->rows[r] = row;
        }
    }

    corm_result_release(cres);
    return 0;
}

static int
corm_drv_exec(csilk_db_pool_t* pool, const char* sql)
{
    if (!pool || !sql) {
        return -1;
    }
    corm_csilk_conn_t* conn = (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool);
    if (!conn || !conn->db) {
        return -1;
    }
    corm_err_t err = corm_exec(conn->db, sql);
    conn->last_err = err;
    if (err != CORM_OK) {
        return -1;
    }
    corm_update_raw_tx_state(conn, sql);
    return 0;
}

static int
corm_drv_tx_begin(csilk_db_pool_t* pool)
{
    corm_csilk_conn_t* conn =
        pool ? (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool) : nullptr;
    if (!conn || !conn->db) {
        return -1;
    }
    conn->last_err = corm_begin(conn->db);
    return conn->last_err == CORM_OK ? 0 : -1;
}

static int
corm_drv_tx_commit(csilk_db_pool_t* pool)
{
    corm_csilk_conn_t* conn =
        pool ? (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool) : nullptr;
    if (!conn || !conn->db) {
        return -1;
    }
    conn->last_err = corm_commit(conn->db);
    if (conn->last_err == CORM_OK) {
        conn->raw_tx_active = 0;
        return 0;
    }
    return -1;
}

static int
corm_drv_tx_rollback(csilk_db_pool_t* pool)
{
    corm_csilk_conn_t* conn =
        pool ? (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool) : nullptr;
    if (!conn || !conn->db) {
        return -1;
    }
    conn->last_err = corm_rollback(conn->db);
    if (conn->last_err == CORM_OK) {
        conn->raw_tx_active = 0;
        return 0;
    }
    return -1;
}

static int
corm_drv_in_transaction(csilk_db_pool_t* pool)
{
    corm_csilk_conn_t* conn =
        pool ? (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool) : nullptr;
    if (!conn || !conn->db) {
        return 0;
    }
    return (corm_in_transaction(conn->db) || conn->raw_tx_active != 0) ? 1 : 0;
}

static int
corm_stmt_ensure_slot(corm_csilk_stmt_t* st, int index)
{
    if (!st || index < 1) {
        return -1;
    }
    if (index > st->param_cap) {
        int new_cap = st->param_cap > 0 ? st->param_cap : 8;
        while (new_cap < index) {
            new_cap *= 2;
        }
        corm_value_t* np = realloc(st->params, (size_t)new_cap * sizeof(corm_value_t));
        if (!np) {
            return -1;
        }
        st->params = np;
        char** ns = realloc(st->owned_strs, (size_t)new_cap * sizeof(char*));
        if (!ns) {
            return -1;
        }
        st->owned_strs = ns;
        for (int i = st->param_cap; i < new_cap; i++) {
            st->params[i].type = CORM_TEXT;
            st->params[i].is_null = true;
            st->params[i].v.s = nullptr;
            st->owned_strs[i] = nullptr;
        }
        st->param_cap = new_cap;
    }
    int slot = index - 1;
    free(st->owned_strs[slot]);
    st->owned_strs[slot] = nullptr;
    if (index > st->param_count) {
        st->param_count = index;
    }
    return 0;
}

static int
corm_drv_stmt_prepare(csilk_db_pool_t* pool, const char* sql, csilk_stmt_t** out_stmt)
{
    if (!pool || !sql || !out_stmt) {
        return -1;
    }
    corm_csilk_conn_t* conn = (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool);
    if (!conn || !conn->db) {
        return -1;
    }

    corm_csilk_stmt_t* st = calloc(1, sizeof(corm_csilk_stmt_t));
    if (!st) {
        return -1;
    }
    st->sql = strdup(sql);
    if (!st->sql) {
        free(st);
        return -1;
    }

    csilk_stmt_t* stmt = csilk_stmt_alloc(pool, st);
    if (!stmt) {
        free(st->sql);
        free(st);
        return -1;
    }
    *out_stmt = stmt;
    return 0;
}

static int
corm_drv_stmt_bind_int64(csilk_stmt_t* stmt, int index, int64_t val)
{
    corm_csilk_stmt_t* st = stmt ? (corm_csilk_stmt_t*)csilk_stmt_get_handle(stmt) : nullptr;
    if (corm_stmt_ensure_slot(st, index) != 0) {
        return -1;
    }
    st->params[index - 1].type = CORM_INT64;
    st->params[index - 1].is_null = false;
    st->params[index - 1].v.i = val;
    return 0;
}

static int
corm_drv_stmt_bind_double(csilk_stmt_t* stmt, int index, double val)
{
    corm_csilk_stmt_t* st = stmt ? (corm_csilk_stmt_t*)csilk_stmt_get_handle(stmt) : nullptr;
    if (corm_stmt_ensure_slot(st, index) != 0) {
        return -1;
    }
    st->params[index - 1].type = CORM_DOUBLE;
    st->params[index - 1].is_null = false;
    st->params[index - 1].v.f = val;
    return 0;
}

static int
corm_drv_stmt_bind_text(csilk_stmt_t* stmt, int index, const char* val)
{
    corm_csilk_stmt_t* st = stmt ? (corm_csilk_stmt_t*)csilk_stmt_get_handle(stmt) : nullptr;
    if (corm_stmt_ensure_slot(st, index) != 0) {
        return -1;
    }
    if (!val) {
        st->params[index - 1].type = CORM_TEXT;
        st->params[index - 1].is_null = true;
        st->params[index - 1].v.s = nullptr;
        return 0;
    }
    char* copy = strdup(val);
    if (!copy) {
        return -1;
    }
    st->owned_strs[index - 1] = copy;
    st->params[index - 1].type = CORM_TEXT;
    st->params[index - 1].is_null = false;
    st->params[index - 1].v.s = copy;
    return 0;
}

static int
corm_drv_stmt_bind_null(csilk_stmt_t* stmt, int index)
{
    corm_csilk_stmt_t* st = stmt ? (corm_csilk_stmt_t*)csilk_stmt_get_handle(stmt) : nullptr;
    if (corm_stmt_ensure_slot(st, index) != 0) {
        return -1;
    }
    st->params[index - 1].type = CORM_TEXT;
    st->params[index - 1].is_null = true;
    st->params[index - 1].v.s = nullptr;
    return 0;
}

static int
corm_drv_stmt_execute(csilk_stmt_t* stmt, int64_t* out_affected_rows)
{
    corm_csilk_stmt_t* st = stmt ? (corm_csilk_stmt_t*)csilk_stmt_get_handle(stmt) : nullptr;
    if (!st || !stmt->pool) {
        return -1;
    }
    corm_csilk_conn_t* conn = (corm_csilk_conn_t*)csilk_db_pool_get_connection(stmt->pool);
    if (!conn || !conn->db) {
        return -1;
    }
    corm_err_t err = corm_exec_params_affected(
        conn->db, st->sql, st->params, st->param_count, out_affected_rows);
    conn->last_err = err;
    if (err != CORM_OK) {
        return -1;
    }
    corm_update_raw_tx_state(conn, st->sql);
    return 0;
}

static csilk_json_t*
corm_drv_stmt_query_json(csilk_stmt_t* stmt)
{
    corm_csilk_stmt_t* st = stmt ? (corm_csilk_stmt_t*)csilk_stmt_get_handle(stmt) : nullptr;
    if (!st || !stmt->pool) {
        return nullptr;
    }
    corm_csilk_conn_t* conn = (corm_csilk_conn_t*)csilk_db_pool_get_connection(stmt->pool);
    if (!conn || !conn->db) {
        return nullptr;
    }

    corm_result_t* cres = nullptr;
    corm_err_t     err = corm_raw_params(conn->db, st->sql, st->params, st->param_count, &cres);
    conn->last_err = err;
    if (err != CORM_OK || !cres) {
        if (cres) {
            corm_result_release(cres);
        }
        return nullptr;
    }

    csilk_json_t* arr = csilk_json_array();
    if (!arr) {
        corm_result_release(cres);
        return nullptr;
    }

    int nrows = corm_result_row_count(cres);
    int ncols = corm_result_col_count(cres);
    for (int r = 0; r < nrows; r++) {
        csilk_json_t* row = csilk_json_object();
        if (!row) {
            csilk_json_free(arr);
            corm_result_release(cres);
            return nullptr;
        }
        for (int c = 0; c < ncols; c++) {
            const char*   cname = corm_result_col_name(cres, c);
            const char*   key = cname ? cname : "col";
            corm_value_t* v = corm_result_value(cres, r, c);
            if (!v || v->is_null) {
                csilk_json_add_null(row, key);
                continue;
            }
            switch (v->type) {
            case CORM_INT:
            case CORM_INT64:
                csilk_json_add_int(row, key, v->v.i);
                break;
            case CORM_FLOAT:
            case CORM_DOUBLE:
                csilk_json_add_number(row, key, v->v.f);
                break;
            case CORM_BOOL:
                csilk_json_add_bool(row, key, v->v.b);
                break;
            case CORM_DATETIME: {
                char buf[64];
                if (corm_datetime_to_iso(v->v.i, buf, sizeof(buf))) {
                    csilk_json_add_string(row, key, buf);
                } else {
                    csilk_json_add_int(row, key, v->v.i);
                }
                break;
            }
            case CORM_BLOB: {
                char* tmp = corm_value_to_cstr(v);
                csilk_json_add_string(row, key, tmp ? tmp : "");
                free(tmp);
                break;
            }
            case CORM_TEXT:
            case CORM_STRING:
            case CORM_JSON:
            case CORM_JSONB:
            default:
                csilk_json_add_string(row, key, v->v.s ? v->v.s : "");
                break;
            }
        }
        csilk_json_array_append(arr, row);
    }

    corm_result_release(cres);
    return arr;
}

static void
corm_drv_stmt_close(csilk_stmt_t* stmt)
{
    if (!stmt) {
        return;
    }
    corm_csilk_stmt_t* st = (corm_csilk_stmt_t*)csilk_stmt_get_handle(stmt);
    if (st) {
        free(st->sql);
        if (st->owned_strs) {
            for (int i = 0; i < st->param_cap; i++) {
                free(st->owned_strs[i]);
            }
            free(st->owned_strs);
        }
        free(st->params);
        free(st);
    }
    csilk_stmt_free(stmt);
}

static void
corm_drv_free_result(csilk_db_result_t* result)
{
    if (!result) {
        return;
    }
    if (result->rows) {
        for (int r = 0; r < result->row_count; r++) {
            if (!result->rows[r]) {
                continue;
            }
            if (result->rows[r]->values) {
                for (int c = 0; c < result->rows[r]->count; c++) {
                    free(result->rows[r]->values[c]);
                }
                free(result->rows[r]->values);
            }
            free(result->rows[r]);
        }
        free(result->rows);
        result->rows = nullptr;
    }
    if (result->column_names) {
        for (int c = 0; c < result->column_count; c++) {
            free(result->column_names[c]);
        }
        free(result->column_names);
        result->column_names = nullptr;
    }
    result->row_count = 0;
    result->column_count = 0;
}

static int
corm_drv_last_error(csilk_db_pool_t* pool, csilk_db_err_t* out_err)
{
    if (!pool || !out_err) {
        return -1;
    }
    corm_csilk_conn_t* conn = (corm_csilk_conn_t*)csilk_db_pool_get_connection(pool);
    if (!conn || !conn->db) {
        *out_err = CSILK_DB_ERR_CONN;
        return 0;
    }
    *out_err = corm_map_err_category(conn->last_err);
    return 0;
}

static int
corm_drv_sqlite_set_pragma(csilk_db_pool_t* pool, int kind, const char* value)
{
    if (!pool || !csilk_db_pool_get_connection(pool)) {
        return -1;
    }
    char sql[256];
    switch (kind) {
    case CSILK_DB_PRAGMA_JOURNAL_MODE:
        snprintf(sql, sizeof(sql), "PRAGMA journal_mode=%s;", value ? value : "WAL");
        break;
    case CSILK_DB_PRAGMA_BUSY_TIMEOUT:
        snprintf(sql, sizeof(sql), "PRAGMA busy_timeout=%s;", value ? value : "5000");
        break;
    case CSILK_DB_PRAGMA_SYNCHRONOUS:
        snprintf(sql, sizeof(sql), "PRAGMA synchronous=%s;", value ? value : "NORMAL");
        break;
    case CSILK_DB_PRAGMA_FOREIGN_KEYS:
        snprintf(sql, sizeof(sql), "PRAGMA foreign_keys=%s;", value ? value : "ON");
        break;
    case CSILK_DB_PRAGMA_CUSTOM:
        if (!value || !value[0]) {
            return 0;
        }
        snprintf(sql, sizeof(sql), "%s", value);
        break;
    default:
        CSILK_LOG_W("corm_sqlite_set_pragma: unknown kind %d; no-op", kind);
        return 0;
    }
    return corm_drv_exec(pool, sql);
}

#ifdef HAS_POSTGRES
static int
corm_drv_pg_set_pragma(csilk_db_pool_t* pool, int kind, const char* value)
{
    if (!pool || !csilk_db_pool_get_connection(pool)) {
        return -1;
    }
    if (kind == CSILK_DB_PRAGMA_CUSTOM) {
        if (!value || !value[0]) {
            return 0;
        }
        return corm_drv_exec(pool, value);
    }
    CSILK_LOG_W("corm_pg_set_pragma: kind %d has no PostgreSQL equivalent; no-op", kind);
    return 0;
}
#endif

csilk_db_driver_t csilk_db_sqlite_driver = {
    .name = "sqlite",
    .connect = corm_drv_sqlite_connect,
    .disconnect = corm_drv_disconnect,
    .query = corm_drv_query,
    .exec = corm_drv_exec,
    .transaction_begin = corm_drv_tx_begin,
    .transaction_commit = corm_drv_tx_commit,
    .transaction_rollback = corm_drv_tx_rollback,
    .in_transaction = corm_drv_in_transaction,
    .stmt_prepare = corm_drv_stmt_prepare,
    .stmt_bind_int64 = corm_drv_stmt_bind_int64,
    .stmt_bind_double = corm_drv_stmt_bind_double,
    .stmt_bind_text = corm_drv_stmt_bind_text,
    .stmt_bind_null = corm_drv_stmt_bind_null,
    .stmt_execute = corm_drv_stmt_execute,
    .stmt_query_json = corm_drv_stmt_query_json,
    .stmt_close = corm_drv_stmt_close,
    .free_result = corm_drv_free_result,
    .last_error = corm_drv_last_error,
    .set_pragma = corm_drv_sqlite_set_pragma,
};

void
csilk_db_sqlite_init(void)
{
    corm_ensure_init();
    csilk_db_register_driver("sqlite", &csilk_db_sqlite_driver);
}

#ifdef HAS_POSTGRES
csilk_db_driver_t csilk_db_postgres_driver = {
    .name = "postgres",
    .connect = corm_drv_pg_connect,
    .disconnect = corm_drv_disconnect,
    .query = corm_drv_query,
    .exec = corm_drv_exec,
    .transaction_begin = corm_drv_tx_begin,
    .transaction_commit = corm_drv_tx_commit,
    .transaction_rollback = corm_drv_tx_rollback,
    .in_transaction = corm_drv_in_transaction,
    .stmt_prepare = corm_drv_stmt_prepare,
    .stmt_bind_int64 = corm_drv_stmt_bind_int64,
    .stmt_bind_double = corm_drv_stmt_bind_double,
    .stmt_bind_text = corm_drv_stmt_bind_text,
    .stmt_bind_null = corm_drv_stmt_bind_null,
    .stmt_execute = corm_drv_stmt_execute,
    .stmt_query_json = corm_drv_stmt_query_json,
    .stmt_close = corm_drv_stmt_close,
    .free_result = corm_drv_free_result,
    .last_error = corm_drv_last_error,
    .set_pragma = corm_drv_pg_set_pragma,
};

void
csilk_db_postgres_init(void)
{
    corm_ensure_init();
    csilk_db_register_driver("postgres", &csilk_db_postgres_driver);
}
#endif
