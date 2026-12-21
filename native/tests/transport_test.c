/* Run against integration/fixtures.py. Exercises the ABI independently of the public API. */
#include "../transport.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void set(void *r, int key, const char *value) {
    assert(rx_set(r, key, (const uint8_t *)value, strlen(value)) == 0);
}

static const char *ca;
static void *make(void *client, const char *method, const char *base, const char *path) {
    char url[512];
    assert(snprintf(url, sizeof url, "%s%s", base, path) < (int)sizeof url);
    void *r = rx_request(client);
    assert(r);
    set(r, RX_METHOD, method);
    set(r, RX_URL, url);
    set(r, RX_CA, ca);
    return r;
}

static void submit(void *r, int flags) {
    assert(rx_start(r, flags | RX_HTTP2 | RX_COOKIES, 1000, 3000, 3000, 3000) == 0);
}

static void *get(void *client, const char *base, const char *path) {
    void *r = make(client, "GET", base, path);
    submit(r, 0);
    return r;
}

static int drain(void *r, uint8_t *buf, size_t capacity) {
    int rc = rx_poll(r, 1);
    if (rc < 0) return rc;
    uint8_t head[2048];
    size_t n = rx_headers(r, head, sizeof head);
    assert(n > 5 && n < sizeof head && !memcmp(head, "HTTP/", 5));
    size_t total = 0;
    for (;;) {
        assert(total < capacity);
        rc = rx_read(r, buf + total, capacity - total, 1);
        if (rc <= 0) return rc == 0 ? (int)total : rc;
        total += rc;
    }
}

static void body(void *r, const char *expected) {
    uint8_t buf[512];
    int n = drain(r, buf, sizeof buf);
    if (n != (int)strlen(expected) || memcmp(buf, expected, strlen(expected))) {
        fprintf(stderr, "expected '%s', got %d bytes or error %d\n", expected, n, n);
        abort();
    }
    rx_free(r);
}

static void fails(void *r, int expected) {
    uint8_t buf[512];
    int result = drain(r, buf, sizeof buf);
    if (result != expected) {
        fprintf(stderr, "expected error %d, got %d\n", expected, result);
        abort();
    }
    rx_free(r);
}

int main(int argc, char **argv) {
    assert(argc == 13);
    const char *http = argv[1], *h2 = argv[2];
    ca = argv[4];
    void *client = rx_client(4, 4, 60);
    assert(client);

    void *r = make(client, "GET", http, "/ok");
    const char *bad = "X: a\r\nY: b";
    assert(rx_set(r, RX_HEADER, (const uint8_t *)bad, strlen(bad)) == RX_INVALID);
    rx_free(r);
    body(get(client, http, "/ok"), "ok");
    body(get(client, http, "/gzip"), "compressed");
    body(get(client, http, "/chunked"), "hello world");
    body(get(client, http, "/redirect"), "");
    body(get(client, http, "/cookie"), "sid=abc");
    r = make(client, "GET", http, "/basic");
    set(r, RX_USER, "alice");
    set(r, RX_PASSWORD, "secret");
    submit(r, 0);
    body(r, "ok");
    r = make(client, "GET", http, "/proxy");
    set(r, RX_PROXY, argv[5]);
    submit(r, 0);
    body(r, "proxied");
    for (int i = 6; i < 9; ++i) fails(get(client, argv[i], "/ok"), RX_TLS);
    fails(get(client, http, "/bad-length"), RX_PROTOCOL);
    fails(get(client, http, "/bad-chunk"), RX_PROTOCOL);
    fails(get(client, http, "/conflict"), RX_PROTOCOL);
    r = make(client, "GET", http, "/slow");
    assert(!rx_start(r, 0, 0, 1000, 100, 1000));
    fails(r, RX_READ_TIMEOUT);

    r = make(client, "GET", argv[10], "/ok");
    assert(!rx_start(r, 0, 0, 150, 2000, 2000));
    /* A stalled TLS handshake must not stall another origin. */
    body(get(client, http, "/ok"), "ok");
    fails(r, RX_CONNECT_TIMEOUT);

    r = make(client, "PUT", argv[11], "/echo");
    assert(!rx_start(r, RX_STREAM_UPLOAD, 0, 3000, 2000, 150));
    uint8_t block[65536] = {0};
    int result = 0;
    for (int i = 0; i < 1024; ++i) {
        result = rx_write(r, block, sizeof block, 1);
        if (result < 0) break;
    }
    assert(result == RX_WRITE_TIMEOUT);
    rx_free(r);

    r = make(client, "PUT", http, "/echo");
    set(r, RX_FILE, argv[12]);
    submit(r, 0);
    body(r, "file-backed upload");

    body(get(client, argv[3], "/version"), "HTTP/1.1");
    body(get(client, h2, "/version"), "HTTP/2");
    for (int i = 0; i < 2; ++i) {
        const char *base = i ? h2 : http;
        r = make(client, "PUT", base, "/echo");
        submit(r, RX_STREAM_UPLOAD);
        assert(rx_write(r, (const uint8_t *)"ab", 2, 1) == 2);
        assert(rx_write(r, (const uint8_t *)"cd", 2, 1) == 2);
        assert(rx_write(r, NULL, 0, 1) == 0);
        body(r, "abcd");
        r = get(client, base, "/large");
        uint8_t bytes[262145];
        assert(drain(r, bytes, sizeof bytes) == 262144);
        for (size_t j = 0; j < 262144; ++j) assert(bytes[j] == 'x');
        rx_free(r);
    }
    void *a = get(client, h2, "/pair/a");
    void *b = get(client, h2, "/pair/b");
    body(a, "paired");
    body(b, "paired");
    a = get(client, h2, "/hold");
    assert(rx_wait(a, 0) == 1);
    b = get(client, h2, "/peer");
    assert(rx_wait(b, 0) == 1);
    rx_cancel(a);
    assert(rx_poll(a, 0) == RX_CANCELLED);
    rx_free(a);
    body(b, "survived");
    body(get(client, h2, "/goaway"), "bye");
    r = get(client, h2, "/ok");
    rx_close(client);
    body(r, "ok");

    client = rx_client(1, 1, 5);
    a = get(client, http, "/slow");
    b = make(client, "GET", http, "/ok");
    assert(!rx_start(b, 0, 80, 1000, 2000, 2000));
    fails(b, RX_POOL_TIMEOUT);
    rx_free(a);
    rx_close(client);
    puts("Native transport checks passed.");
    return 0;
}
