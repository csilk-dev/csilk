#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/core/plugin_spi.h"
#include "csilk/csilk.h"
#include "internal/ctx_internal.h"
#include "internal/internal.h"

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0 || size > 65536) {
        return 0;
    }

    const csilk_jwt_jwks_ops_t* ops =
        (const csilk_jwt_jwks_ops_t*)csilk_plugin_get_capability(CSILK_CAP_JWT_JWKS_OPS);
    if (!ops || !ops->create || !ops->destroy || !ops->load_json || !ops->verify_token) {
        return 0;
    }

    csilk_jwks_store_t* store = ops->create(nullptr, 60, 0);
    if (!store) {
        return 0;
    }

    /* Split input on '\0' if present: first part is JWKS JSON, second part is JWT token */
    const uint8_t* sep = memchr(data, '\0', size);
    size_t         jwks_len = sep ? (size_t)(sep - data) : size;
    const char*    token = "eyJhbGciOiJSUzI1NiIsImtpZCI6ImstMSJ9.eyJzdWIiOiJ1In0.sig";
    char*          token_buf = nullptr;

    if (sep && (size_t)(sep - data + 1) < size) {
        size_t tlen = size - (size_t)(sep - data + 1);
        token_buf = malloc(tlen + 1);
        if (token_buf) {
            memcpy(token_buf, sep + 1, tlen);
            token_buf[tlen] = '\0';
            token = token_buf;
        }
    }

    (void)ops->load_json(store, (const char*)data, jwks_len);
    if (ops->key_count) {
        (void)ops->key_count(store);
    }

    csilk_ctx_t ctx;
    _csilk_ctx_init(&ctx, nullptr, nullptr);
    ctx.arena = csilk_arena_new(4096);
    if (ctx.arena) {
        csilk_json_t* claims = ops->verify_token(store, &ctx, token);
        if (claims) {
            csilk_json_free(claims);
        }
        /* Exercise key rotation reload path */
        (void)ops->load_json(store, (const char*)data, jwks_len / 2);
        csilk_ctx_cleanup(&ctx);
        csilk_arena_free(ctx.arena);
    } else {
        csilk_ctx_cleanup(&ctx);
    }

    free(token_buf);
    ops->destroy(store);
    return 0;
}
