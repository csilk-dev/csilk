#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/csilk.h"
#include "internal/internal.h"
#include "internal/ctx_internal.h"

static void
_fuzz_ws_on_message(csilk_ctx_t* c, const uint8_t* payload, size_t len, int opcode)
{
    (void)c;
    (void)payload;
    (void)len;
    (void)opcode;
}

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0 || size > 65536) {
        return 0;
    }

    csilk_ctx_t ctx;
    _csilk_ctx_init(&ctx, nullptr, nullptr);
    csilk_ctx_set_on_ws_message(&ctx, _fuzz_ws_on_message);

    /* Exercise WebSocket upgrade handshake with fuzzed Sec-WebSocket-Key */
    size_t key_len = size < 255 ? size : 255;
    char   key_buf[256];
    memcpy(key_buf, data, key_len);
    key_buf[key_len] = '\0';
    csilk_ctx_set_request_header(&ctx, "Sec-WebSocket-Key", key_buf);
    csilk_ws_handshake(&ctx);

    /* Feed raw WebSocket frames in two chunks to exercise incremental buffering */
    size_t split = size / 2;
    if (split > 0) {
        csilk_ws_parse_frame(&ctx, data, split);
        csilk_ws_parse_frame(&ctx, data + split, size - split);
    } else {
        csilk_ws_parse_frame(&ctx, data, size);
    }

    /* Exercise RFC 6455 multi-fragment reassembly (FIN=0 text/binary + ping + FIN=1 continuation) */
    if (size >= 4 && size <= 4096) {
        size_t  part1 = size / 2;
        size_t  part2 = size - part1;
        uint8_t mask[4] = {0x12, 0x34, 0x56, 0x78};
        uint8_t opcode = (data[0] & 1u) ? 0x02 : 0x01; /* binary or text */

        /* Frame 1: FIN=0, masked */
        size_t   f1_cap = part1 + 10;
        uint8_t* f1 = malloc(f1_cap);
        if (f1) {
            size_t pos = 0;
            f1[pos++] = opcode; /* FIN=0 */
            if (part1 < 126) {
                f1[pos++] = (uint8_t)(0x80u | part1);
            } else {
                f1[pos++] = 0x80u | 126u;
                f1[pos++] = (uint8_t)((part1 >> 8) & 0xFFu);
                f1[pos++] = (uint8_t)(part1 & 0xFFu);
            }
            memcpy(f1 + pos, mask, 4);
            pos += 4;
            for (size_t i = 0; i < part1; i++) {
                f1[pos++] = data[i] ^ mask[i & 3u];
            }
            csilk_ws_parse_frame(&ctx, f1, pos);
            free(f1);
        }

        /* Interleaved control frame: masked PING (FIN=1, opcode=0x9, len=2) */
        uint8_t ping_frame[8] = {0x89,
                                 0x82,
                                 0x12,
                                 0x34,
                                 0x56,
                                 0x78,
                                 (uint8_t)(data[0] ^ 0x12),
                                 (uint8_t)(data[1] ^ 0x34)};
        csilk_ws_parse_frame(&ctx, ping_frame, sizeof(ping_frame));

        /* Frame 2: FIN=1, continuation (opcode=0), masked */
        size_t   f2_cap = part2 + 10;
        uint8_t* f2 = malloc(f2_cap);
        if (f2) {
            size_t pos = 0;
            f2[pos++] = 0x80u; /* FIN=1, opcode=0 */
            if (part2 < 126) {
                f2[pos++] = (uint8_t)(0x80u | part2);
            } else {
                f2[pos++] = 0x80u | 126u;
                f2[pos++] = (uint8_t)((part2 >> 8) & 0xFFu);
                f2[pos++] = (uint8_t)(part2 & 0xFFu);
            }
            memcpy(f2 + pos, mask, 4);
            pos += 4;
            for (size_t i = 0; i < part2; i++) {
                f2[pos++] = data[part1 + i] ^ mask[i & 3u];
            }
            csilk_ws_parse_frame(&ctx, f2, pos);
            free(f2);
        }
    }

    csilk_ctx_cleanup(&ctx);
    if (ctx.arena) {
        csilk_arena_free(ctx.arena);
    }
    return 0;
}
