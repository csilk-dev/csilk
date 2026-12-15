#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "csilk/csilk.h"
#include "internal/internal.h"

/* Every test case uses a buffer with at least 3 extra bytes of slack so the
 * in-place decoder can expand invalid percent-encodings safely. */

void
test_basic_decode()
{
    char   buf[24] = "%48%65%6C%6C%6F";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 5);
    assert(strcmp(buf, "Hello") == 0);
    printf("test_basic_decode passed\n");
    fflush(stdout);
}

void
test_plus_to_space()
{
    char   buf[20] = "hello+world";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 11);
    assert(strcmp(buf, "hello world") == 0);
    printf("test_plus_to_space passed\n");
    fflush(stdout);
}

void
test_mixed()
{
    char   buf[24] = "%48ello+World%21";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 12);
    assert(strcmp(buf, "Hello World!") == 0);
    printf("test_mixed passed\n");
    fflush(stdout);
}

void
test_no_encoding()
{
    char   buf[20] = "plain text";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 10);
    assert(strcmp(buf, "plain text") == 0);
    printf("test_no_encoding passed\n");
    fflush(stdout);
}

void
test_empty()
{
    char   buf[8] = "";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 0);
    assert(strcmp(buf, "") == 0);
    printf("test_empty passed\n");
    fflush(stdout);
}

void
test_null_input()
{
    size_t len = csilk_url_decode(nullptr, 0);
    assert(len == 0);
    printf("test_null_input passed\n");
    fflush(stdout);
}

void
test_invalid_hex()
{
    char   buf[32] = "%XX%GG%1";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    /* Each invalid '%' is escaped as "%25" (3 bytes):
     *   %XX → %25XX (5), %GG → %25GG (5), %1 → %251 (4). Total = 14 */
    assert(len == 14);
    assert(strcmp(buf, "%25XX%25GG%251") == 0);
    printf("test_invalid_hex passed\n");
}

void
test_lowercase_hex()
{
    char   buf[16] = "%2f%7e";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 2);
    assert(strcmp(buf, "/~") == 0);
    printf("test_lowercase_hex passed\n");
}

void
test_uppercase_hex()
{
    char   buf[16] = "%2F%7E";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 2);
    assert(strcmp(buf, "/~") == 0);
    printf("test_uppercase_hex passed\n");
}

void
test_percent_only()
{
    char   buf[8] = "%";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    /* A lone '%' is escaped as %25 */
    assert(len == 3);
    assert(strcmp(buf, "%25") == 0);
    printf("test_percent_only passed\n");
}

void
test_percent_one_char()
{
    char   buf[16] = "%4";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    /* "%4" -> the '%' is invalid (only one hex digit follows), so it is
     * escaped as %25, giving "%254" (4 chars). */
    assert(len == 4);
    assert(strcmp(buf, "%254") == 0);
    printf("test_percent_one_char passed\n");
}

void
test_special_chars()
{
    char   buf[16] = "%00%01%1F";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 3);
    assert((unsigned char)buf[0] == 0x00);
    assert((unsigned char)buf[1] == 0x01);
    assert((unsigned char)buf[2] == 0x1F);
    assert(buf[3] == '\0');
    printf("test_special_chars passed\n");
}

void
test_expanding_mixed_backward()
{
    /* Expanding input (invalid '%') mixed with valid %XX and '+':
     * "a%b%20+" -> "a" + "%25" + "b" + " " + " " = "a%25b  " (7 bytes).
     * out_len == in_len but the input expands, so this exercises the
     * zero-heap backward in-place pass (3x buffer, no malloc). */
    char buf[25];
    strcpy(buf, "a%b%20+");
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 7);
    assert(strcmp(buf, "a%25b  ") == 0);
    printf("test_expanding_mixed_backward passed\n");
    fflush(stdout);
}

void
test_expanding_run_backward()
{
    /* 40 invalid '%': worst-case 3x expansion, all inside one backward
     * pass.  Buffer is exactly 3*in_len+1 as every in-tree caller
     * allocates. */
    size_t in_len = 40;
    char   buf[in_len * 3 + 1];
    memset(buf, '%', in_len);
    buf[in_len] = '\0';
    size_t len = csilk_url_decode(buf, in_len * 3 + 1);
    assert(len == in_len * 3);
    assert(buf[0] == '%' && buf[1] == '2' && buf[2] == '5');
    assert(buf[len - 1] == '5' && buf[len] == '\0');
    size_t i;
    for (i = 0; i < len; i += 3) {
        assert(buf[i] == '%' && buf[i + 1] == '2' && buf[i + 2] == '5');
    }
    printf("test_expanding_run_backward passed\n");
    fflush(stdout);
}

void
test_truncated_fallback()
{
    /* Under-allocated str_cap for expanding input: legacy truncating
     * semantics — copy min(out_len + 1, cap) bytes, NUL-terminate, and
     * return the full (untruncated) decoded length. */
    char   buf[4] = "%%";
    size_t len = csilk_url_decode(buf, sizeof(buf));
    assert(len == 6);                /* full decoded length "%25%25" */
    assert(strcmp(buf, "%25") == 0); /* truncated to cap - 1 */
    printf("test_truncated_fallback passed\n");
    fflush(stdout);
}

int
main()
{
    test_basic_decode();
    test_plus_to_space();
    test_mixed();
    test_no_encoding();
    test_empty();
    test_null_input();
    test_invalid_hex();
    test_lowercase_hex();
    test_uppercase_hex();
    test_percent_only();
    test_percent_one_char();
    test_special_chars();
    test_expanding_mixed_backward();
    test_expanding_run_backward();
    test_truncated_fallback();
    printf("test_url_decode: ALL PASSED\n");
    return 0;
}
