// Use the transport's own URL grammar for redirects and origin comparisons.
#include <curl/curl.h>
#include <stdint.h>
#include <string.h>
#include <stdlib.h>

int32_t rx_url(const uint8_t *base, size_t bn, const uint8_t *url, size_t n,
               uint8_t *out, size_t cap) {
    if (bn > 65536 || n > 65536 || memchr(base, 0, bn) || memchr(url, 0, n))
        return -1;
    CURLU *u = curl_url();
    char *s = malloc(n + 1), *b = malloc(bn + 1), *value = NULL;
    int32_t len = -1;
    if (!u || !s || !b) goto done;
    memcpy(b, base, bn);
    b[bn] = 0;
    memcpy(s, url, n);
    s[n] = 0;
    if (bn && curl_url_set(u, CURLUPART_URL, b, CURLU_DISALLOW_USER)) goto done;
    if (curl_url_set(u, CURLUPART_URL, s, CURLU_DISALLOW_USER)) goto done;
    curl_url_set(u, CURLUPART_FRAGMENT, NULL, 0);
    if (curl_url_get(u, CURLUPART_URL, &value, CURLU_NO_DEFAULT_PORT)) goto done;
    if (strncmp(value, "http://", 7) && strncmp(value, "https://", 8)) goto done;
    if (strlen(value) > cap) goto done;
    len = (int32_t)strlen(value);
    memcpy(out, value, len);
done:
    curl_free(value);
    free(s);
    free(b);
    curl_url_cleanup(u);
    return len;
}
