/**
 * @file url.c
 * @brief URL path splitting and percent-decoding utilities.
 *
 * Provides the two fundamental URL operations needed by the HTTP server:
 *   1. csilk_url_decode()   — in-place percent-decoding (%XX -> byte, '+' ->
 * space)
 *   2. csilk_split_url()    — separates "path?query" into decoded path + raw
 * query
 *
 * These are used by the HTTP parser during request finalization to populate
 * the request context's path and query_params fields.
 * @copyright MIT License
 */

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

#include "internal/internal.h"

/** @brief Helper: convert a hexadecimal character to its integer value.
 *
 * Handles both uppercase ('A'-'F') and lowercase ('a'-'f') hex digits.
 *
 * @param c Hex character ('0'-'9', 'a'-'f', or 'A'-'F').
 * @return Integer value 0-15, or -1 if @p c is not a valid hex digit. */
static int
hex_to_int(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/** @brief URL-decode a percent-encoded string in-place.
 *
 * Replaces %XX sequences with the corresponding byte value and '+' with
 * space. Invalid percent-encodings are normalised by escaping the '%' as
 * '%25' (i.e. "%%ZZ" becomes "%25ZZ"), so that WAF regexes match on the
 * canonical form (CWE-116 / RFC 3986 §2.1).
 *
 * The decode is done in-place: the output is written starting at index 0
 * of @p str.  Because escaping an invalid '%' expands one input byte into
 * three output bytes, the decoded output can reach up to 3 * strlen(str)
 * bytes.  All in-tree callers (csilk_split_url, csilk_parse_query,
 * http1_parse.c, h2_callbacks.c) therefore pre-allocate a buffer sized to
 * that 3x worst case (3 * input_len + 1) from the per-request arena, and
 * the decode itself performs NO heap allocation:
 *   - output <= input (every '%' is a valid %XX — the common case):
 *     forward in-place pass, the write cursor never overtakes the read
 *     cursor;
 *   - expanding input with the full 3x capacity: backward in-place pass,
 *     which keeps every write at or past the source byte being processed;
 *   - a heap temporary (truncating) is only used when an external caller
 *     under-allocates str_cap for an expanding input.
 *
 * @param str     Null-terminated string to decode (modified in-place).
 * @param str_cap Capacity of the @p str buffer in bytes, including the NUL.
 * @return The length of the decoded string (before truncation, i.e. may
 *         exceed str_cap - 1 if the output was truncated).
 */
size_t
csilk_url_decode(char* str, size_t str_cap)
{
    if (!str || str_cap == 0) {
        return 0;
    }

    /* Pass 1: measure the output length and flag expansion (an invalid '%'
     * escapes to "%25"). */
    size_t      out_len = 0;
    int         expanding = 0;
    const char* p = str;
    while (*p) {
        if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2]) &&
            hex_to_int(p[1]) >= 0 && hex_to_int(p[2]) >= 0) {
            out_len++;
            p += 3;
        } else if (*p == '%') {
            out_len += 3; /* invalid '%' → "%25" (3 bytes) */
            expanding = 1;
            p++;
        } else {
            out_len++;
            p++;
        }
    }
    size_t in_len = p - str;

    if (!expanding) {
        /* No expanding byte: every input byte produces at most one output
         * byte (a valid %XX consumes 3 and produces 1), so the write cursor
         * never overtakes the read cursor — one forward in-place pass is
         * safe.  out_len <= in_len and the buffer holds the input itself,
         * so out_len + 1 fits in str_cap.  Zero heap. */
        char* src = str;
        char* dst = str;
        while (*src) {
            if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2]) &&
                hex_to_int(src[1]) >= 0 && hex_to_int(src[2]) >= 0) {
                *dst++ = (char)((hex_to_int(src[1]) << 4) | hex_to_int(src[2]));
                src += 3;
                continue;
            }
            if (*src == '+') {
                *dst++ = ' ';
            } else {
                *dst++ = *src;
            }
            src++;
        }
        *dst = '\0';
        return out_len;
    }

    if (out_len + 1 <= str_cap) {
        /* Expanding input with the full 3x capacity (every in-tree caller
         * pre-allocates 3*in_len+1 on the request arena): decode backwards
         * so the write cursor stays strictly ahead of all unread source.
         * Safety: when processing source index i (descending), the unread
         * source is str[0..i-1] (or str[0..i-3] for a %XX triple ending
         * at i), while the write slots for that byte start at
         * front_out(i) - k with front_out(i) the output count of
         * source[0..i]: front_out(i) >= i+3 for an invalid '%' (k = 3),
         * front_out(i) >= i+1 for plain/'+' (k = 1), and front_out(i) >=
         * i-1+1 for a %XX triple (k = 1, unread ends at i-3) — each lower
         * slot is therefore >= the last unread index.  Zero heap. */
        char*       d = str + out_len - 1;
        const char* s = str + in_len;
        while (s > str) {
            const char* q = s - 1; /* current source byte (last of a %XX triple) */
            if (q >= str + 2 && q[-2] == '%' && isxdigit((unsigned char)q[-1]) &&
                isxdigit((unsigned char)q[0]) && hex_to_int(q[-1]) >= 0 && hex_to_int(q[0]) >= 0) {
                *d-- = (char)((hex_to_int(q[-1]) << 4) | hex_to_int(q[0]));
                s = q - 2;
            } else if (*q == '+') {
                *d-- = ' ';
                s = q;
            } else if (*q == '%') {
                /* Invalid '%' → "%25".  All three writes stay inside
                 * [str, str + out_len - 1] because the total number of
                 * output bytes written over the whole backward pass equals
                 * out_len exactly (pass 1 and this pass classify each
                 * source byte identically), so d never drops below str.
                 * clang-analyzer (security.ArrayBound) cannot correlate the
                 * write count with the pass-1 measurement and reports a
                 * false "out of bound access" here. */
                *d-- = '5'; // NOLINT(clang-analyzer-security.ArrayBound)
                *d-- = '2'; // NOLINT(clang-analyzer-security.ArrayBound)
                *d-- = '%'; // NOLINT(clang-analyzer-security.ArrayBound)
                s = q;
            } else {
                *d-- = *q;
                s = q;
            }
        }
        str[out_len] = '\0';
        return out_len;
    }

    /* The caller under-allocated for expanding output (str_cap < out_len +
     * 1): keep the legacy truncating behaviour via a temporary buffer. */
    size_t tmp_cap = in_len * 3 + 1;
    char*  tmp = malloc(tmp_cap);
    if (!tmp) {
        /* OOM: leave the string unchanged (safe, no crash). */
        return in_len;
    }
    char* src = str;
    char* dst = tmp;
    while (*src) {
        if (*src == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2]) &&
            hex_to_int(src[1]) >= 0 && hex_to_int(src[2]) >= 0) {
            *dst++ = (char)((hex_to_int(src[1]) << 4) | hex_to_int(src[2]));
            src += 3;
            continue;
        }
        if (*src == '+') {
            *dst++ = ' ';
        } else if (*src == '%') {
            *dst++ = '%';
            *dst++ = '2';
            *dst++ = '5';
        } else {
            *dst++ = *src;
        }
        src++;
    }
    *dst = '\0';
    /* The decoded result is out_len bytes + NUL (out_len <= in_len * 3).
     * Write as much as fits in str (bounded by str_cap); if the output does
     * not fit, truncate but always NUL-terminate.  The copy length is
     * min(out_len + 1, str_cap). */
    size_t copy_len = (out_len + 1 < str_cap) ? (out_len + 1) : str_cap;
    if (copy_len > 0) {
        memcpy(str, tmp, copy_len);
        /* When truncated, ensure the string is NUL-terminated at str_cap-1.
         * When not truncated, the NUL was already copied as the last byte. */
        if (copy_len <= out_len) {
            str[copy_len - 1] = '\0';
        }
    }
    free(tmp);
    return out_len;
}

/** @brief Split a full URL into its path and query string components.
 *
 * Finds the first '?' separator. The path portion is URL-decoded and
 * returned in @p path. The query portion (everything after '?') is
 * returned raw in @p query (NOT URL-decoded — use csilk_parse_query()
 * for that). If there is no '?', the entire URL is treated as the path
 * and @p query is set to NULL.
 *
 * @param url   Full URL string (e.g., "/foo/bar?key=val").
 * @param path  [out] Receives a malloc'd, URL-decoded path string.
 * @param query [out] Receives a malloc'd raw query string, or NULL if no
 *              query was present.
 * @note Both output strings must be freed by the caller with free().
 *       On allocation failure, both outputs may be NULL. */
void
csilk_split_url(const char* url, char** path, char** query)
{
    *path = NULL;
    *query = NULL;
    if (!url) {
        return;
    }

    const char* qmark = strchr(url, '?');
    if (qmark) {
        size_t path_len = qmark - url;
        /* Worst case: every char is an invalid '%' that expands to "%25",
         * i.e. output length can reach 3 * path_len. Allocate to that bound
         * plus the NUL terminator so the in-place decode never overflows. */
        *path = malloc(path_len * 3 + 1);
        if (!*path) {
            return;
        }

        memcpy(*path, url, path_len);
        (*path)[path_len] = '\0';
        csilk_url_decode(*path, path_len * 3 + 1);

        *query = strdup(qmark + 1);
        if (!*query) {
            free(*path);
            *path = NULL;
        }
    } else {
        size_t url_len = strlen(url);
        /* Same 3x worst-case bound for the decoded path. */
        *path = malloc(url_len * 3 + 1);
        if (*path) {
            memcpy(*path, url, url_len + 1);
            csilk_url_decode(*path, url_len * 3 + 1);
        }
    }
}
