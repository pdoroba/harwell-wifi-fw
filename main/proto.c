#include "proto.h"
#include <string.h>
#include <stdio.h>
#include <ctype.h>
#include <stdlib.h>
#include "esp_log.h"

static const char *TAG = "proto";

uint8_t proto_crc8(const uint8_t *data, size_t n)
{
    uint8_t c = 0xFF;
    for (size_t i = 0; i < n; i++) {
        c ^= data[i];
        for (int b = 0; b < 8; b++)
            c = (c & 0x80) ? (uint8_t)((c << 1) ^ 0x31) : (uint8_t)(c << 1);
    }
    return c;
}

void proto_parser_reset(proto_parser_t *p) { p->n = 0; }

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    c = (char)tolower((unsigned char)c);
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

// Try to decode a complete frame at the start of buf[0..n).
// Returns: 1 = frame decoded (consumed bytes in *used), 0 = need more bytes,
//          -1 = garbage at buf[0] (caller drops one byte and resyncs).
static int try_decode(const char *buf, size_t n, proto_msg_t *out, size_t *used)
{
    // NAME,
    for (size_t i = 0; i < 4; i++) {
        if (i >= n) return 0;
        if (!isupper((unsigned char)buf[i])) return -1;
    }
    if (n < 5) return 0;
    if (buf[4] != ',') return -1;
    // len,
    size_t i = 5;
    int len = 0, digits = 0;
    while (i < n && isdigit((unsigned char)buf[i])) {
        len = len * 10 + (buf[i] - '0');
        if (++digits > 5 || len > PROTO_MAX_PAYLOAD) return -1;
        i++;
    }
    if (i >= n) return 0;
    if (digits == 0 || buf[i] != ',') return -1;
    i++;
    // payload (exactly len bytes) then '*'
    if (n < i + (size_t)len + 1) return 0;
    size_t star = i + (size_t)len;
    if (buf[star] != '*') return -1;
    // crc: 1 or 2 hex digits (the clock pads to 2, be lenient)
    size_t j = star + 1;
    int crc = 0, hd = 0;
    while (j < n && hd < 2 && hexval(buf[j]) >= 0) { crc = crc * 16 + hexval(buf[j]); j++; hd++; }
    if (hd < 2 && j >= n) return 0;          // wait for more digits / terminator
    if (hd == 0) return -1;
    uint8_t want = proto_crc8((const uint8_t *)buf, star + 1);
    if (want != (uint8_t)crc) {
        ESP_LOGW(TAG, "checksum mismatch on %.4s (got %02x, want %02x)", buf, crc, want);
        return -1;
    }
    memcpy(out->name, buf, 4);
    out->name[4] = 0;
    out->len = len;
    memcpy(out->payload, buf + i, (size_t)len);
    out->payload[len] = 0;
    *used = j;
    return 1;
}

bool proto_parser_feed(proto_parser_t *p, char c, proto_msg_t *out)
{
    if (p->n >= sizeof(p->buf)) p->n = 0;     // overflow: start again
    p->buf[p->n++] = c;
    for (;;) {
        if (p->n == 0) return false;
        size_t used = 0;
        int r = try_decode(p->buf, p->n, out, &used);
        if (r == 0) return false;
        if (r < 0) {                         // drop one byte, resync
            memmove(p->buf, p->buf + 1, --p->n);
            continue;
        }
        memmove(p->buf, p->buf + used, p->n - used);
        p->n -= used;
        return true;
    }
}

int proto_build(char *dst, size_t dstlen, const char *name, const char *payload)
{
    if (!payload) payload = "";
    int n = snprintf(dst, dstlen, "%.4s,%d,%s*", name, (int)strlen(payload), payload);
    if (n < 0 || (size_t)n + 5 > dstlen) return -1;
    uint8_t crc = proto_crc8((const uint8_t *)dst, (size_t)n);
    n += snprintf(dst + n, dstlen - (size_t)n, "%02x\r\n", crc);
    return n;
}
