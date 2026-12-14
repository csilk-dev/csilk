#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/core/plugin_spi.h"
#include "csilk/core/security.h"
#include "csilk/csilk.h"
#include "http/client/http_client_internal.h"

int
LLVMFuzzerTestOneInput(const uint8_t* data, size_t size)
{
    if (size == 0 || size > 65536) {
        return 0;
    }

    /* Part A: SSRF URL parser & policy validator (both strict and private-allowed modes) */
    size_t url_len = size < 1024 ? size : 1024;
    char   url_buf[1025];
    memcpy(url_buf, data, url_len);
    url_buf[url_len] = '\0';

    (void)csilk_security_url_is_ssrf_safe(url_buf, false);
    (void)csilk_security_url_is_ssrf_safe(url_buf, true);

    /* Part B: Outbound HTTP/1.1 response parser across varying chunk boundaries & HEAD mode */
    const csilk_http_client_ops_t* ops =
        (const csilk_http_client_ops_t*)csilk_plugin_get_capability(CSILK_CAP_HTTP_CLIENT_OPS);

    size_t step_choices[4] = {size, 1, 7, 64};
    size_t step = step_choices[data[0] & 3u];
    int    is_head = (data[0] & 4u) != 0;

    csilk_http_client_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    if (_csilk_hc_parse_response_buffer(data, size, step, is_head, &resp) == 0) {
        if (ops && ops->response_free) {
            ops->response_free(&resp);
        } else {
            for (size_t i = 0; i < resp.header_count; i++) {
                free((void*)resp.headers[i].key);
                free((void*)resp.headers[i].value);
            }
            free(resp.headers);
            free(resp.body);
        }
    }

    return 0;
}
