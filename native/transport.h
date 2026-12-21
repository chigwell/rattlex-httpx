#ifndef RATTLEX_HTTPX_TRANSPORT_H
#define RATTLEX_HTTPX_TRANSPORT_H

#include <stddef.h>
#include <stdint.h>

/* Stable C ABI. All byte sequences are borrowed just for the duration of a
 * call. Setters copy input. The caller owns one reference per new request. */
enum rx_key {
    RX_METHOD = 1, RX_URL, RX_HEADER, RX_BODY, RX_CA, RX_PROXY, RX_USER,
    RX_PASSWORD, RX_CERT, RX_KEY, RX_FILE
};
enum rx_flags {
    RX_HTTP2 = 1, RX_ENV = 2, RX_DIGEST = 4, RX_NO_VERIFY = 8,
    RX_STREAM_UPLOAD = 16, RX_NO_DECODE = 32, RX_COOKIES = 64,
    RX_NETRC = 128
};
enum rx_error {
    RX_PENDING = -1, RX_INVALID = -2, RX_TLS = -3, RX_CONNECT = -4,
    RX_POOL_TIMEOUT = -5, RX_CONNECT_TIMEOUT = -6, RX_READ_TIMEOUT = -7,
    RX_WRITE_TIMEOUT = -8, RX_CANCELLED = -9, RX_PROTOCOL = -10,
    RX_IO = -11, RX_NOMEM = -12, RX_PROXY_ERROR = -13
};

void *rx_client(size_t limit, size_t keepalive, size_t expiry_secs);
/* Existing requests retain the client even after close. */
void rx_close(void *client);
void *rx_request(void *client);
/* Configure before starting. Repeat RX_HEADER for each "Name: value" line. */
int32_t rx_set(void *r, int32_t key, const uint8_t *p, size_t n);
int32_t rx_start(void *r, int32_t flags, size_t pool_ms, size_t connect_ms,
                 size_t read_ms, size_t write_ms);
/* 0 pending, 1 headers available, 2 complete, or a negative error. */
int32_t rx_poll(void *r, int32_t wait);
/* Wait for headers (0), readable (1), or writable (2) without consuming. */
int32_t rx_wait(void *r, int32_t kind);
/* Final raw HTTP response head (including status line), returns total length. */
size_t rx_headers(void *r, uint8_t *buf, size_t cap);
/* Returns bytes transferred, RX_PENDING if not ready, or a negative error.
 * read returns 0 at EOF. For streaming uploads write zero bytes to send EOF. */
int32_t rx_read(void *r, uint8_t *buf, size_t cap, int32_t wait);
int32_t rx_write(void *r, const uint8_t *buf, size_t n, int32_t wait);
void rx_cancel(void *r);
void rx_retain(void *r);
void rx_free(void *r);

#endif
