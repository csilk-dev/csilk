#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../test_compat.h"
#include "csilk/app/app.h"
#include "csilk/csilk.h"
#include "csilk/test/test.h"

#define BUFSIZE 65536

static _Atomic int     server_ready = 0;
static csilk_app_t*    g_app = nullptr;
static int             g_port = 0;
static csilk_ctx_t*    g_async_ctx = nullptr;
static _Atomic int     g_client_connected = 0;
static pthread_mutex_t g_ctx_mutex = PTHREAD_MUTEX_INITIALIZER;

static int g_tests_passed = 0;
static int g_tests_failed = 0;

static void
test_result(const char* name, int ok)
{
    if (ok) {
        printf("  PASS: %s\n", name);
        g_tests_passed++;
    } else {
        printf("  FAIL: %s\n", name);
        g_tests_failed++;
    }
}

/* --- SSE streaming handler: sets async, stores ctx, returns without sending --- */

static void
sse_stream_handler(csilk_ctx_t* c)
{
    csilk_ctx_set_async(c, 1);
    pthread_mutex_lock(&g_ctx_mutex);
    g_async_ctx = c;
    pthread_mutex_unlock(&g_ctx_mutex);
    /* Return without writing — the stream thread will dispatch the writes. */
}

/* --- Worker thread: after a delay longer than read_timeout_ms, dispatch
 *     writes from the event-loop thread to stream an SSE response. --- */

static void
write_and_end_cb(void* arg)
{
    (void)arg;
    if (!atomic_load_explicit(&g_client_connected, memory_order_acquire)) {
        return;
    }
    pthread_mutex_lock(&g_ctx_mutex);
    csilk_ctx_t* ctx = g_async_ctx;
    pthread_mutex_unlock(&g_ctx_mutex);
    if (!ctx) {
        return;
    }
    csilk_response_write(ctx, (const uint8_t*)"data: hello\n\n", 13);
    csilk_response_end(ctx);
}

static void*
stream_thread(void* arg)
{
    (void)arg;
    /* Wait for the handler to store the ctx. */
    csilk_sleep_ms(100);
    pthread_mutex_lock(&g_ctx_mutex);
    csilk_ctx_t* ctx = g_async_ctx;
    pthread_mutex_unlock(&g_ctx_mutex);
    if (!ctx) {
        return NULL;
    }
    if (!atomic_load_explicit(&g_client_connected, memory_order_acquire)) {
        return NULL;
    }
    /* Dispatch the write from the event-loop thread.  The total delay
     * (handler delay + this sleep) far exceeds read_timeout_ms (100ms),
     * so without the fix the read_timer would have fired and closed the
     * connection before the response is sent. */
    csilk_dispatch(ctx, write_and_end_cb, NULL);
    return NULL;
}

/* --- Socket helpers --- */

static csilk_socket_t
connect_server(void)
{
    csilk_socket_t sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == CSILK_INVALID_SOCKET) {
        return CSILK_INVALID_SOCKET;
    }
    struct sockaddr_in addr;
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = inet_addr("127.0.0.1");
    addr.sin_port = htons(g_port);
    if (connect(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        csilk_close_socket(sock);
        return CSILK_INVALID_SOCKET;
    }
    return sock;
}

static int
send_request(csilk_socket_t sock, const char* req)
{
    return (int)send(sock, req, strlen(req), 0);
}

static int
read_response(csilk_socket_t sock, char* buf, size_t size)
{
    fd_set         fds;
    struct timeval tv = {5, 0}; /* 5 s read timeout — plenty for the delayed stream */
    int            total = 0;
    while (total < (int)size - 1) {
        FD_ZERO(&fds);
        FD_SET(sock, &fds);
        int ret = select(sock + 1, &fds, nullptr, nullptr, &tv);
        if (ret <= 0) {
            break;
        }
        int n = (int)csilk_test_recv(sock, buf + total, (int)size - 1 - total, 0);
        if (n <= 0) {
            break;
        }
        total += n;
        buf[total] = '\0';
        /* Stop once we have the terminal chunked chunk. */
        if (strstr(buf, "0\r\n\r\n")) {
            break;
        }
    }
    return total;
}

static int
expect_status(const char* resp, int expected)
{
    char expected_str[32];
    snprintf(expected_str, sizeof(expected_str), "HTTP/1.1 %d", expected);
    return strstr(resp, expected_str) != nullptr;
}

static int
expect_body_contains(const char* resp, const char* body)
{
    const char* hdr_end = strstr(resp, "\r\n\r\n");
    if (!hdr_end) {
        return 0;
    }
    return strstr(hdr_end + 4, body) != nullptr;
}

/* --- Server thread --- */

static void*
run_server(void* arg)
{
    (void)arg;
    g_app = csilk_app_new(nullptr);
    csilk_app_get(g_app, "/sse-stream", sse_stream_handler);

    /* Short read timeout: without the fix, the connection is closed after
     * this window even though the server is actively streaming the response. */
    csilk_server_config_t cfg = {
        .read_timeout_ms = 100,
        .idle_timeout_ms = 5000,
        .worker_threads = 1,
    };
    csilk_app_set_server_config(g_app, cfg);

    g_port = csilk_test_pick_localhost_port();
    if (g_port < 0) {
        fprintf(stderr, "Error: failed to allocate a free loopback port\n");
        return NULL;
    }

    server_ready = 1;
    csilk_app_run(g_app, g_port);
    csilk_app_free(g_app);
    g_app = nullptr;
    return nullptr;
}

static void
test_sse_stream_survives_read_timeout(void)
{
    printf("Testing SSE stream survives short read_timeout...\n");

    pthread_t server_thread;
    pthread_create(&server_thread, nullptr, run_server, nullptr);
    while (!server_ready) {
    }
    csilk_sleep_ms(100);

    pthread_t stream_tid;
    pthread_create(&stream_tid, nullptr, stream_thread, nullptr);

    csilk_socket_t sock = connect_server();
    if (sock == CSILK_INVALID_SOCKET) {
        test_result("SSE stream (connect)", 0);
        return;
    }
    test_result("SSE stream (connect)", 1);

    atomic_store_explicit(&g_client_connected, 1, memory_order_release);

    const char* req = "GET /sse-stream HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Connection: close\r\n"
                      "\r\n";
    send_request(sock, req);

    char buf[BUFSIZE] = {0};
    int  n = read_response(sock, buf, sizeof(buf));
    csilk_close_socket(sock);

    atomic_store_explicit(&g_client_connected, 0, memory_order_release);

    pthread_join(stream_tid, nullptr);

    test_result("SSE stream (response received)", n > 0);
    test_result("SSE stream (status 200)", n > 0 && expect_status(buf, 200));
    test_result("SSE stream (body contains data)", n > 0 && expect_body_contains(buf, "hello"));
    test_result("SSE stream (terminal chunk 0\\r\\n\\r\\n present)",
                n > 0 && strstr(buf, "0\r\n\r\n") != nullptr);
}

int
main()
{
    assert(csilk_winsock_init() == 0);
    test_sse_stream_survives_read_timeout();

    printf("\ntest_sse_read_timeout: %d passed, %d failed\n", g_tests_passed, g_tests_failed);
    return g_tests_failed > 0 ? 1 : 0;
}
