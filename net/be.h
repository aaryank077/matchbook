/* Big-endian field helpers for the wire protocol (network byte order, OUCH style). */
#ifndef MB_NET_BE_H
#define MB_NET_BE_H

#include <stdint.h>

static inline void put_be16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t) (v >> 8);
    p[1] = (uint8_t) v;
}
static inline void put_be32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t) (v >> (8 * (3 - i)));
}
static inline void put_be64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t) (v >> (8 * (7 - i)));
}
static inline uint16_t get_be16(const uint8_t *p) {
    return (uint16_t) ((uint16_t) p[0] << 8 | p[1]);
}
static inline uint32_t get_be32(const uint8_t *p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v = v << 8 | p[i];
    return v;
}
static inline uint64_t get_be64(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; i++) v = v << 8 | p[i];
    return v;
}

#endif
