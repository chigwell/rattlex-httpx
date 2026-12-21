#define _POSIX_C_SOURCE 200809L
#include "transport.h"

#include <curl/curl.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/*
 * A client owns one event loop and one libcurl connection cache. Only the
 * loop touches attached easy handles. API threads submit requests, consume
 * copies of response bytes, and wake the loop when backpressure changes.
 * The library never calls a Rattlex function on the worker thread.
 */
enum { WINDOW = 64 * 1024, HEAD_LIMIT = 128 * 1024 };
typedef struct request request;
typedef struct {
    pthread_mutex_t lock;
    pthread_t worker;
    size_t refs, limit, keepalive, expiry;
    CURLM *multi;
    CURLSH *cookies;
    request *first, *last; /* Waiting to be attached, protected by lock. */
} client;

typedef struct {
    uint8_t data[WINDOW];
    size_t start, used;
} ring;

enum phase { POOL, CONNECT, READ, WRITE };
struct request {
    client *owner;
    request *next;
    pthread_mutex_t lock;
    pthread_cond_t changed;
    size_t refs;
    int started, done, cancelled, error, ready;
    int flags, input_eof;
    ring *input, output;
    uint8_t *head;
    size_t head_len;

    /* Immutable after submission or private to the worker. */
    char *settings[RX_FILE + 1];
    size_t body_len;
    struct curl_slist *fields;
    int content_type, content_length, transfer_encoding;
    size_t declared_length;
    CURL *easy;
    FILE *file;
    size_t timeout[4];
    enum phase phase;
    uint64_t since;
    curl_off_t uploaded;
    int pause, status, callback_error;
};

static size_t minimum(size_t a, size_t b) { return a < b ? a : b; }

static size_t push(ring *q, const uint8_t *src, size_t n) {
    n = minimum(n, WINDOW - q->used);
    size_t pos = (q->start + q->used) % WINDOW;
    size_t first = minimum(n, WINDOW - pos);
    memcpy(q->data + pos, src, first);
    memcpy(q->data, src + first, n - first);
    q->used += n;
    return n;
}

static size_t pull(ring *q, uint8_t *dst, size_t n) {
    n = minimum(n, q->used);
    size_t first = minimum(n, WINDOW - q->start);
    memcpy(dst, q->data + q->start, first);
    memcpy(dst + first, q->data, n - first);
    q->start = (q->start + n) % WINDOW;
    q->used -= n;
    return n;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void progress(request *r, enum phase phase) {
    r->phase = phase;
    r->since = now_ms();
}

/* The last release wakes the owner, which alone destroys the multi handle.
 * A request holds the client alive even if its public Client was dropped. */
void rx_close(void *ptr) {
    client *c = ptr;
    if (!c) return;
    pthread_mutex_lock(&c->lock);
    int last = --c->refs == 0;
    pthread_t worker = c->worker;
    if (last) curl_multi_wakeup(c->multi);
    pthread_mutex_unlock(&c->lock);
    if (last) {
        /* A cancelled request with no remaining API reference is destroyed
         * on the loop itself. Otherwise wait for deterministic cleanup. */
        if (pthread_equal(worker, pthread_self())) pthread_detach(worker);
        else pthread_join(worker, NULL);
    }
}

static void destroy(request *r) {
    for (int i = RX_METHOD; i <= RX_FILE; ++i) free(r->settings[i]);
    curl_slist_free_all(r->fields);
    free(r->input);
    free(r->head);
    pthread_cond_destroy(&r->changed);
    pthread_mutex_destroy(&r->lock);
    rx_close(r->owner);
    free(r);
}

static void cancel_locked(request *r) {
    if (!r->done) {
        r->cancelled = 1;
        pthread_cond_broadcast(&r->changed);
        curl_multi_wakeup(r->owner->multi);
    }
}

void rx_cancel(void *ptr) {
    request *r = ptr;
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    cancel_locked(r);
    pthread_mutex_unlock(&r->lock);
}

void rx_retain(void *ptr) {
    request *r = ptr;
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    ++r->refs;
    pthread_mutex_unlock(&r->lock);
}

void rx_free(void *ptr) {
    request *r = ptr;
    if (!r) return;
    pthread_mutex_lock(&r->lock);
    int release = --r->refs == 0;
    if (release && r->started && !r->done) {
        cancel_locked(r);
        release = 0; /* Worker still owns the transfer until finish(). */
    }
    pthread_mutex_unlock(&r->lock);
    if (release) destroy(r);
}

void *rx_request(void *ptr) {
    client *c = ptr;
    if (!c) return NULL;
    request *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    if (pthread_mutex_init(&r->lock, NULL)) {
        free(r);
        return NULL;
    }
    if (pthread_cond_init(&r->changed, NULL)) {
        pthread_mutex_destroy(&r->lock);
        free(r);
        return NULL;
    }
    pthread_mutex_lock(&c->lock);
    ++c->refs;
    pthread_mutex_unlock(&c->lock);
    r->owner = c;
    r->refs = 1;
    return r;
}

static int add_field(request *r, const char *s) {
    struct curl_slist *list = curl_slist_append(r->fields, s);
    if (!list) return RX_NOMEM;
    r->fields = list;
    return 0;
}

static int token(const char *s, size_t n) {
    if (!n) return 0;
    for (size_t i = 0; i < n; ++i) {
        char c = s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || strchr("!#$%&'*+-.^_`|~", c)) continue;
        return 0;
    }
    return 1;
}

static int set_header(request *r, char *line) {
    char *colon = strchr(line, ':');
    if (!colon || !token(line, (size_t)(colon - line))) return RX_INVALID;
    char *value = colon + 1;
    while (*value == ' ' || *value == '\t') ++value;
    for (unsigned char *p = (unsigned char *)value; *p; ++p)
        if ((*p < 32 && *p != '\t') || *p == 127) return RX_INVALID;
    *colon = 0;
    if (!strcasecmp(line, "content-type")) r->content_type = 1;
    if (!strcasecmp(line, "content-length")) {
        if (r->content_length || r->transfer_encoding || !*value) return RX_INVALID;
        size_t size = 0;
        for (char *p = value; *p; ++p) {
            unsigned digit = (unsigned)(*p - '0');
            if (digit > 9 || size > ((size_t)INT64_MAX - digit) / 10u) return RX_INVALID;
            size = 10 * size + digit;
        }
        r->declared_length = size;
        r->content_length = 1;
    }
    if (!strcasecmp(line, "transfer-encoding")) {
        if (r->content_length || r->transfer_encoding || strcasecmp(value, "chunked"))
            return RX_INVALID;
        r->transfer_encoding = 1;
    }
    /* 'X:' tells curl to remove X; 'X;' means to transmit an empty value. */
    *colon = *value ? ':' : ';';
    if (!*value) colon[1] = 0;
    return add_field(r, line);
}

int32_t rx_set(void *ptr, int32_t key, const uint8_t *p, size_t n) {
    request *r = ptr;
    if (!r || r->started || key < RX_METHOD || key > RX_FILE ||
        (n && !p) || n > INT64_MAX || (key != RX_BODY && n > HEAD_LIMIT))
        return RX_INVALID;
    if (n && key != RX_BODY && memchr(p, 0, n)) return RX_INVALID;
    char *s = malloc(n + 1);
    if (!s) return RX_NOMEM;
    if (n) memcpy(s, p, n);
    s[n] = 0;
    if (key == RX_HEADER) {
        int rc = set_header(r, s);
        free(s);
        return rc;
    }
    if ((key == RX_METHOD && !token(s, n)) ||
        (key == RX_URL && strncasecmp(s, "http://", 7) && strncasecmp(s, "https://", 8))) {
        free(s);
        return RX_INVALID;
    }
    free(r->settings[key]);
    r->settings[key] = s;
    if (key == RX_BODY) r->body_len = n;
    return 0;
}

int32_t rx_start(void *ptr, int32_t flags, size_t pool_ms, size_t connect_ms,
                 size_t read_ms, size_t write_ms) {
    request *r = ptr;
    if (!r || r->started || !r->settings[RX_URL] || !r->settings[RX_METHOD])
        return RX_INVALID;
    int streaming = !!(flags & RX_STREAM_UPLOAD);
    int file = !!r->settings[RX_FILE];
    if (streaming + file + !!r->settings[RX_BODY] > 1 ||
        (streaming && (r->content_length || (flags & RX_DIGEST))) ||
        (r->content_length && !file && r->declared_length != r->body_len) ||
        (r->transfer_encoding && !streaming) ||
        (!strcmp(r->settings[RX_METHOD], "HEAD") && (streaming || file || r->body_len)))
        return RX_INVALID;
    if (streaming && !(r->input = calloc(1, sizeof(ring)))) return RX_NOMEM;
    r->flags = flags;
    r->timeout[POOL] = pool_ms;
    r->timeout[CONNECT] = connect_ms;
    r->timeout[READ] = read_ms;
    r->timeout[WRITE] = write_ms;
    progress(r, POOL);
    r->started = 1;
    client *c = r->owner;
    pthread_mutex_lock(&c->lock);
    if (c->last) c->last->next = r;
    else c->first = r;
    c->last = r;
    pthread_mutex_unlock(&c->lock);
    curl_multi_wakeup(c->multi);
    return 0;
}

static int available(request *r, int kind) {
    if (r->cancelled) return RX_CANCELLED;
    if (!r->started) return RX_INVALID;
    if (kind == 1 && r->output.used) return 1;
    if (r->error) return r->error;
    if (r->done) return 2;
    if (kind == 0) return r->ready;
    if (kind == 1) return 0;
    if (kind == 2 && r->input && !r->input_eof) return r->input->used < WINDOW;
    return RX_INVALID;
}

static int wait_locked(request *r, int kind, int wait) {
    int rc;
    while ((rc = available(r, kind)) == 0 && wait)
        pthread_cond_wait(&r->changed, &r->lock);
    return rc;
}

int32_t rx_wait(void *ptr, int32_t kind) {
    request *r = ptr;
    if (!r) return RX_INVALID;
    pthread_mutex_lock(&r->lock);
    int rc = wait_locked(r, kind, 1);
    pthread_mutex_unlock(&r->lock);
    return rc;
}

int32_t rx_poll(void *ptr, int32_t wait) {
    request *r = ptr;
    if (!r) return RX_INVALID;
    pthread_mutex_lock(&r->lock);
    int rc = wait_locked(r, 0, wait);
    pthread_mutex_unlock(&r->lock);
    return rc;
}

size_t rx_headers(void *ptr, uint8_t *buf, size_t cap) {
    request *r = ptr;
    if (!r) return 0;
    pthread_mutex_lock(&r->lock);
    size_t n = r->ready ? r->head_len : 0;
    if (buf && n) memcpy(buf, r->head, minimum(n, cap));
    pthread_mutex_unlock(&r->lock);
    return n;
}

int32_t rx_read(void *ptr, uint8_t *buf, size_t cap, int32_t wait) {
    request *r = ptr;
    if (!r || !buf || !cap) return RX_INVALID;
    pthread_mutex_lock(&r->lock);
    int rc = wait_locked(r, 1, wait);
    if (rc == 0) rc = RX_PENDING;
    else if (rc == 2) rc = 0;
    else if (rc == 1) {
        rc = (int)pull(&r->output, buf, cap);
        if (r->pause & CURLPAUSE_RECV) curl_multi_wakeup(r->owner->multi);
    }
    pthread_mutex_unlock(&r->lock);
    return rc;
}

int32_t rx_write(void *ptr, const uint8_t *buf, size_t n, int32_t wait) {
    request *r = ptr;
    if (!r || (n && !buf)) return RX_INVALID;
    pthread_mutex_lock(&r->lock);
    int rc = wait_locked(r, 2, wait);
    if (rc == 0) rc = RX_PENDING;
    else if (rc == 2) rc = RX_IO;
    else if (rc == 1) {
        if (n) rc = (int)push(r->input, buf, n);
        else {
            r->input_eof = 1;
            rc = 0;
        }
        if (r->pause & CURLPAUSE_SEND) curl_multi_wakeup(r->owner->multi);
    }
    pthread_mutex_unlock(&r->lock);
    return rc;
}

/* All callbacks below run on the worker. Never call pause() under r->lock:
 * unpausing can synchronously re-enter the response writer. */
static void publish_head(request *r) {
    pthread_mutex_lock(&r->lock);
    r->ready = 1;
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->lock);
}

static size_t response_header(char *data, size_t size, size_t count, void *arg) {
    request *r = arg;
    size_t n = size * count;
    progress(r, READ);
    if (r->ready) return n; /* Trailer fields are not initial response fields. */
    if (n >= 5 && !memcmp(data, "HTTP/", 5)) {
        long status = 0;
        curl_easy_getinfo(r->easy, CURLINFO_RESPONSE_CODE, &status);
        r->status = (int)status;
        r->head_len = 0; /* Replace informational and digest-challenge heads. */
    }
    if (n > HEAD_LIMIT - r->head_len) {
        r->callback_error = RX_PROTOCOL;
        return 0;
    }
    uint8_t *p = realloc(r->head, r->head_len + n);
    if (!p) {
        r->callback_error = RX_NOMEM;
        return 0;
    }
    r->head = p;
    memcpy(r->head + r->head_len, data, n);
    r->head_len += n;
    int empty = (n == 2 && !memcmp(data, "\r\n", 2)) || (n == 1 && *data == '\n');
    if (empty && r->status >= 200 && !(r->status == 401 && (r->flags & RX_DIGEST)))
        publish_head(r);
    return n;
}

static size_t response_body(char *data, size_t size, size_t count, void *arg) {
    request *r = arg;
    size_t n = size * count;
    if (n > WINDOW) {
        r->callback_error = RX_PROTOCOL;
        return 0;
    }
    progress(r, READ);
    pthread_mutex_lock(&r->lock);
    if (n > WINDOW - r->output.used) {
        r->pause |= CURLPAUSE_RECV;
        pthread_mutex_unlock(&r->lock);
        return CURL_WRITEFUNC_PAUSE;
    }
    if (!r->ready && r->status >= 200) r->ready = 1;
    push(&r->output, (uint8_t *)data, n);
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->lock);
    return n;
}

static size_t upload_body(char *dst, size_t size, size_t count, void *arg) {
    request *r = arg;
    pthread_mutex_lock(&r->lock);
    if (!r->input->used && !r->input_eof) {
        r->pause |= CURLPAUSE_SEND;
        pthread_mutex_unlock(&r->lock);
        return CURL_READFUNC_PAUSE;
    }
    size_t n = pull(r->input, (uint8_t *)dst, size * count);
    progress(r, n ? WRITE : READ);
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->lock);
    return n;
}

static int socket_created(void *arg, curl_socket_t fd, curlsocktype purpose) {
    (void)fd;
    (void)purpose;
    request *r = arg;
    if (r->phase == POOL) progress(r, CONNECT);
    return CURL_SOCKOPT_OK;
}

static int connected(void *arg, char *remote, char *local, int port, int local_port) {
    (void)remote;
    (void)local;
    (void)port;
    (void)local_port;
    request *r = arg;
    progress(r, (r->input || r->body_len) ? WRITE : READ);
    return CURL_PREREQFUNC_OK;
}

static int transfer_progress(void *arg, curl_off_t down_total, curl_off_t downloaded,
                             curl_off_t total, curl_off_t uploaded) {
    (void)down_total;
    (void)downloaded;
    request *r = arg;
    if (uploaded != r->uploaded) {
        r->uploaded = uploaded;
        if (r->phase == WRITE) progress(r, total > 0 && uploaded >= total ? READ : WRITE);
    }
    return 0;
}

static int curl_error(CURLcode code) {
    switch (code) {
    case CURLE_OK: return 0;
    case CURLE_URL_MALFORMAT:
    case CURLE_UNSUPPORTED_PROTOCOL:
    case CURLE_BAD_FUNCTION_ARGUMENT: return RX_INVALID;
    case CURLE_PROXY:
    case CURLE_COULDNT_RESOLVE_PROXY: return RX_PROXY_ERROR;
    case CURLE_COULDNT_RESOLVE_HOST:
    case CURLE_COULDNT_CONNECT: return RX_CONNECT;
    case CURLE_OPERATION_TIMEDOUT: return RX_CONNECT_TIMEOUT;
    case CURLE_SSL_CONNECT_ERROR:
    case CURLE_SSL_CERTPROBLEM:
    case CURLE_SSL_CACERT_BADFILE:
    case CURLE_SSL_CIPHER:
    case CURLE_PEER_FAILED_VERIFICATION: return RX_TLS;
    case CURLE_GOT_NOTHING:
    case CURLE_WEIRD_SERVER_REPLY:
    case CURLE_PARTIAL_FILE:
    case CURLE_HTTP2:
    case CURLE_HTTP2_STREAM:
    case CURLE_BAD_CONTENT_ENCODING: return RX_PROTOCOL;
    case CURLE_OUT_OF_MEMORY: return RX_NOMEM;
    default: return RX_IO;
    }
}

static int configure(request *r) {
    CURL *h = r->easy = curl_easy_init();
    if (!h) return RX_NOMEM;
    int flags = r->flags;
    char **s = r->settings;
    const char *method = s[RX_METHOD];
#define SET(opt, val) do { \
    CURLcode rc_ = curl_easy_setopt(h, CURLOPT_##opt, val); \
    if (rc_ != CURLE_OK) return curl_error(rc_); \
} while (0)
    SET(PRIVATE, r);
    SET(NOSIGNAL, 1L);
    SET(PROTOCOLS_STR, "http,https");
    SET(DISALLOW_USERNAME_IN_URL, 1L);
    SET(URL, s[RX_URL]);
    SET(PATH_AS_IS, 1L);
    SET(CUSTOMREQUEST, method);
    SET(HTTP_VERSION, (long)((flags & RX_HTTP2) ? CURL_HTTP_VERSION_2TLS : CURL_HTTP_VERSION_1_1));
    SET(PIPEWAIT, (flags & RX_HTTP2) ? 1L : 0L);
    SET(SUPPRESS_CONNECT_HEADERS, 1L);
    SET(MAXAGE_CONN, (long)r->owner->expiry);
    if (!r->owner->keepalive || !r->owner->expiry) SET(FORBID_REUSE, 1L);
    /* Rattlex chooses redirect targets and applies per-hop policy. */
    SET(FOLLOWLOCATION, 0L);
    if (flags & RX_COOKIES) {
        SET(SHARE, r->owner->cookies);
        SET(COOKIEFILE, "");
    }
    if ((flags & RX_NETRC) && !s[RX_USER]) SET(NETRC, (long)CURL_NETRC_OPTIONAL);
    if (s[RX_PROXY] || !(flags & RX_ENV)) {
        SET(PROXY, s[RX_PROXY] ? s[RX_PROXY] : "");
        SET(NOPROXY, "");
    }
    if (flags & RX_NO_VERIFY) {
        SET(SSL_VERIFYPEER, 0L);
        SET(SSL_VERIFYHOST, 0L);
    } else {
        const char *ca = s[RX_CA];
        if (!ca && (flags & RX_ENV)) ca = getenv("SSL_CERT_FILE");
        if (ca && *ca) SET(CAINFO, ca);
        if (!s[RX_CA] && (flags & RX_ENV)) {
            const char *dir = getenv("SSL_CERT_DIR");
            if (dir && *dir) SET(CAPATH, dir);
        }
    }
    if (s[RX_CERT]) SET(SSLCERT, s[RX_CERT]);
    if (s[RX_KEY]) SET(SSLKEY, s[RX_KEY]);
    if (s[RX_USER]) {
        SET(HTTPAUTH, (long)((flags & RX_DIGEST) ? CURLAUTH_DIGEST : CURLAUTH_BASIC));
        SET(USERNAME, s[RX_USER]);
        SET(PASSWORD, s[RX_PASSWORD] ? s[RX_PASSWORD] : "");
    }
    if (!(flags & RX_NO_DECODE)) SET(ACCEPT_ENCODING, "");
    if (!strcmp(method, "HEAD")) {
        SET(NOBODY, 1L);
    } else if (r->input) {
        SET(UPLOAD, 1L);
        SET(READFUNCTION, upload_body);
        SET(READDATA, r);
    } else if (s[RX_FILE]) {
        struct stat st;
        int fd = open(s[RX_FILE], O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return RX_IO;
        r->file = fdopen(fd, "rb");
        if (!r->file) {
            close(fd);
            return RX_IO;
        }
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0)
            return RX_IO;
        r->body_len = (size_t)st.st_size;
        if (r->content_length && r->declared_length != r->body_len) return RX_INVALID;
        SET(UPLOAD, 1L);
        SET(READDATA, r->file);
        SET(INFILESIZE_LARGE, (curl_off_t)r->body_len);
    } else if (s[RX_BODY] || !strcmp(method, "POST") || !strcmp(method, "PUT") ||
               !strcmp(method, "PATCH")) {
        SET(POSTFIELDSIZE_LARGE, (curl_off_t)r->body_len);
        SET(POSTFIELDS, s[RX_BODY] ? s[RX_BODY] : "");
        if (!r->content_type && add_field(r, "Content-Type:")) return RX_NOMEM;
    }
    if (add_field(r, "Expect:")) return RX_NOMEM;
    SET(HTTPHEADER, r->fields);
    SET(HEADERFUNCTION, response_header);
    SET(HEADERDATA, r);
    SET(WRITEFUNCTION, response_body);
    SET(WRITEDATA, r);
    SET(SOCKOPTFUNCTION, socket_created);
    SET(SOCKOPTDATA, r);
    SET(PREREQFUNCTION, connected);
    SET(PREREQDATA, r);
    SET(NOPROGRESS, 0L);
    SET(XFERINFOFUNCTION, transfer_progress);
    SET(XFERINFODATA, r);
#undef SET
    return 0;
}

/* Called exactly once, after detaching the handle from the multi. */
static void finish(request *r, int error) {
    if (r->easy) curl_easy_cleanup(r->easy);
    if (r->file) fclose(r->file);
    if (r->callback_error) error = r->callback_error;
    if (!error && (!r->head_len || r->status < 200)) error = RX_PROTOCOL;
    pthread_mutex_lock(&r->lock);
    r->error = error;
    if (!error) r->ready = 1;
    r->done = 1;
    int release = !r->refs;
    pthread_cond_broadcast(&r->changed);
    pthread_mutex_unlock(&r->lock);
    if (release) destroy(r);
}

static int service(request *r, int *poll_ms) {
    pthread_mutex_lock(&r->lock);
    int cancelled = r->cancelled;
    int paused = r->pause;
    if ((paused & CURLPAUSE_SEND) && (r->input->used || r->input_eof))
        r->pause &= ~CURLPAUSE_SEND;
    if ((paused & CURLPAUSE_RECV) && WINDOW - r->output.used >= CURL_MAX_WRITE_SIZE)
        r->pause &= ~CURLPAUSE_RECV;
    int next = r->pause;
    pthread_mutex_unlock(&r->lock);
    if (cancelled) return RX_CANCELLED;
    if (paused != next) {
        r->since = now_ms();
        CURLcode code = curl_easy_pause(r->easy, next);
        if (code != CURLE_OK) return curl_error(code);
    }
    /* Deliberate client backpressure must not consume the network budget. */
    size_t budget = r->timeout[r->phase];
    if (!r->pause && budget) {
        static const int errors[] = { RX_POOL_TIMEOUT, RX_CONNECT_TIMEOUT,
                                      RX_READ_TIMEOUT, RX_WRITE_TIMEOUT };
        uint64_t elapsed = now_ms() - r->since;
        if (elapsed >= budget) return errors[r->phase];
        if (budget - elapsed < (size_t)*poll_ms) *poll_ms = (int)(budget - elapsed);
    }
    return 0;
}

static void remove_request(request **slot, size_t *count, int error) {
    request *r = *slot;
    *slot = r->next;
    --*count;
    curl_multi_remove_handle(r->owner->multi, r->easy);
    finish(r, error);
}

/* libcurl 8.5 can queue RST_STREAM until a subsequent write. A peer
 * waiting for that reset before sending data would deadlock. Re-applying
 * receive flow control on a live sibling drives nghttp2's output queue.
 * Nothing is read or discarded by the caller while the mask is changed. */
static void abort_request(request **head, request **slot, size_t *count, int error) {
    long version = 0;
    curl_easy_getinfo((*slot)->easy, CURLINFO_HTTP_VERSION, &version);
#if LIBCURL_VERSION_NUM >= 0x080200
    curl_off_t connection = -1;
    curl_easy_getinfo((*slot)->easy, CURLINFO_CONN_ID, &connection);
#endif
    remove_request(slot, count, error);
    if (version != CURL_HTTP_VERSION_2_0) return;
    for (request *r = *head; r; r = r->next) {
        if (!r->ready || (r->pause & CURLPAUSE_RECV)) continue;
#if LIBCURL_VERSION_NUM >= 0x080200
        curl_off_t peer = -1;
        curl_easy_getinfo(r->easy, CURLINFO_CONN_ID, &peer);
        if (connection >= 0 && connection != peer) continue;
#endif
        curl_easy_getinfo(r->easy, CURLINFO_HTTP_VERSION, &version);
        if (version != CURL_HTTP_VERSION_2_0) continue;
        int mask = r->pause;
        if (curl_easy_pause(r->easy, mask | CURLPAUSE_RECV) == CURLE_OK)
            curl_easy_pause(r->easy, mask);
    }
}

static void *event_loop(void *arg) {
    client *c = arg;
    request *active = NULL;
    size_t count = 0;
    for (;;) {
        pthread_mutex_lock(&c->lock);
        request *pending = c->first;
        c->first = c->last = NULL;
        int stop = !c->refs;
        pthread_mutex_unlock(&c->lock);
        if (stop) break;
        while (pending) {
            request *r = pending;
            pending = r->next;
            int error = configure(r);
            if (!error && curl_multi_add_handle(c->multi, r->easy) != CURLM_OK)
                error = RX_IO;
            if (error) {
                finish(r, error);
                continue;
            }
            if (count < c->limit) progress(r, CONNECT);
            r->next = active;
            active = r;
            ++count;
        }
        int poll_ms = active ? 50 : 60000;
        for (request **p = &active; *p; ) {
            if (count <= c->limit && (*p)->phase == POOL) progress(*p, CONNECT);
            int error = service(*p, &poll_ms);
            if (error) abort_request(&active, p, &count, error);
            else p = &(*p)->next;
        }
        int running;
        CURLMcode rc = curl_multi_perform(c->multi, &running);
        int remaining;
        CURLMsg *msg;
        while ((msg = curl_multi_info_read(c->multi, &remaining))) {
            if (msg->msg != CURLMSG_DONE) continue;
            request **p = &active;
            while (*p && (*p)->easy != msg->easy_handle) p = &(*p)->next;
            if (*p) {
                CURLcode code = msg->data.result;
                /* A broken response (including a malformed chunk size) can
                 * surface as CURLE_RECV_ERROR after the response head. */
                int error = code == CURLE_RECV_ERROR && (*p)->head_len
                            ? RX_PROTOCOL : curl_error(code);
                remove_request(p, &count, error);
            }
        }
        if (rc == CURLM_OK) rc = curl_multi_poll(c->multi, NULL, 0, poll_ms, NULL);
        if (rc != CURLM_OK) {
            while (active) remove_request(&active, &count, RX_IO);
        }
    }
    curl_multi_cleanup(c->multi);
    curl_share_cleanup(c->cookies);
    pthread_mutex_destroy(&c->lock);
    free(c);
    return NULL;
}

static pthread_once_t once = PTHREAD_ONCE_INIT;
static int supported;

static void initialize(void) {
    if (curl_global_init(CURL_GLOBAL_DEFAULT) != CURLE_OK) return;
    const curl_version_info_data *v = curl_version_info(CURLVERSION_NOW);
    unsigned required = CURL_VERSION_HTTP2 | CURL_VERSION_SSL | CURL_VERSION_ASYNCHDNS;
    supported = v && v->age >= CURLVERSION_SIXTH && v->nghttp2_version &&
                (v->features & required) == required && v->ssl_version &&
                strstr(v->ssl_version, "OpenSSL/") != NULL;
}

void *rx_client(size_t limit, size_t keepalive, size_t expiry_secs) {
    pthread_once(&once, initialize);
    if (!supported || !limit || limit > LONG_MAX || keepalive > LONG_MAX ||
        expiry_secs > LONG_MAX) return NULL;
    client *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    if (pthread_mutex_init(&c->lock, NULL)) {
        free(c);
        return NULL;
    }
    c->refs = 1;
    c->limit = limit;
    c->keepalive = minimum(keepalive, limit);
    c->expiry = expiry_secs;
    c->multi = curl_multi_init();
    c->cookies = curl_share_init();
    if (!c->multi || !c->cookies ||
        curl_share_setopt(c->cookies, CURLSHOPT_SHARE, CURL_LOCK_DATA_COOKIE) ||
        curl_multi_setopt(c->multi, CURLMOPT_PIPELINING, CURLPIPE_MULTIPLEX) ||
        curl_multi_setopt(c->multi, CURLMOPT_MAX_TOTAL_CONNECTIONS, (long)c->limit) ||
        curl_multi_setopt(c->multi, CURLMOPT_MAXCONNECTS, (long)c->keepalive) ||
        pthread_create(&c->worker, NULL, event_loop, c)) {
        if (c->multi) curl_multi_cleanup(c->multi);
        if (c->cookies) curl_share_cleanup(c->cookies);
        pthread_mutex_destroy(&c->lock);
        free(c);
        return NULL;
    }
    return c;
}
