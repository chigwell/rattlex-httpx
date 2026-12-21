// Transcode only *from* a declared charset and always to UTF-8. Do not pass
// locale-dependent empty names or iconv suffixes from untrusted headers.
#include <iconv.h>
#include <stdint.h>
#include <string.h>

size_t rx_decode(const uint8_t *name, size_t size, const uint8_t *body,
                 size_t length, uint8_t *out, size_t capacity) {
    char encoding[64];
    if (!size || size >= sizeof encoding) return SIZE_MAX;
    for (size_t i = 0; i < size; i++) {
        uint8_t c = name[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.'))
            return SIZE_MAX;
    }
    memcpy(encoding, name, size);
    encoding[size] = 0;
    iconv_t conv = iconv_open("UTF-8", encoding);
    if (conv == (iconv_t)-1) return SIZE_MAX;
    char *src = (char *)body, *dst = (char *)out;
    size_t left = capacity;
    size_t rc = iconv(conv, &src, &length, &dst, &left);
    iconv_close(conv);
    return rc == (size_t)-1 || length ? SIZE_MAX : capacity - left;
}
