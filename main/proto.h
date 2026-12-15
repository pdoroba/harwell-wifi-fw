// Sgitheach clock <-> ESP32 WiFi plug-in serial protocol.
//
// Frame:  NAME,<len>,<payload>*<crc>\r\n
//   NAME     4 upper-case letters (e.g. WIFS, JOIN, REDY)
//   len      decimal byte count of <payload> (may be 0)
//   payload  exactly <len> bytes; may contain spaces, commas, '*'
//   crc      CRC-8, poly 0x31, init 0xFF, no reflection, no final XOR,
//            over the bytes "NAME,<len>,<payload>*", printed as 2 hex digits
//
// Worked out from Harwell 1.4.0 <-> IDK 1.5.0 traffic captures (2026-12-14).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#define PROTO_MAX_PAYLOAD 1536

typedef struct {
    char name[5];
    int len;
    char payload[PROTO_MAX_PAYLOAD + 1];
} proto_msg_t;

uint8_t proto_crc8(const uint8_t *data, size_t n);

// Byte-at-a-time parser. Returns true when a complete, checksum-valid frame
// has been placed in *out.
typedef struct {
    char buf[PROTO_MAX_PAYLOAD + 32];
    size_t n;
} proto_parser_t;

void proto_parser_reset(proto_parser_t *p);
bool proto_parser_feed(proto_parser_t *p, char c, proto_msg_t *out);

// Build a frame into dst (NUL-terminated, ends with \r\n). Returns length.
int proto_build(char *dst, size_t dstlen, const char *name, const char *payload);
