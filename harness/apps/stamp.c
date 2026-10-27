#include "stamp.h"

#include <stddef.h>
#include <string.h>

_Static_assert(sizeof(struct stamp) == STAMP_UNIT, "a stamp is one unit");
_Static_assert(offsetof(struct stamp, sum) == STAMP_UNIT - sizeof(uint32_t), "sum is the last field");

static uint32_t fnv1a32(const unsigned char *p, size_t n)
{
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

void stamp_fill(void *buf, uint32_t nunits, uint16_t writer, uint32_t seq, uint32_t tag, uint64_t pos)
{
    unsigned char *p = buf;
    for (uint32_t u = 0; u < nunits; u++, p += STAMP_UNIT) {
        struct stamp s;
        memset(&s, 0, sizeof s);
        s.magic = STAMP_MAGIC;
        s.writer = writer;
        s.unit = (uint16_t)u;
        s.seq = seq;
        s.tag = tag;
        s.pos = pos + (uint64_t)STAMP_UNIT * u;
        s.nunits = nunits;
        s.sum = fnv1a32((const unsigned char *)&s, STAMP_UNIT - sizeof s.sum);
        memcpy(p, &s, sizeof s);
    }
}

int stamp_check(const void *unit, struct stamp *out)
{
    struct stamp s;
    memcpy(&s, unit, sizeof s);
    if (out) {
        *out = s;
    }
    const unsigned char *b = unit;
    size_t i = 0;
    while (i < STAMP_UNIT && b[i] == 0) {
        i++;
    }
    if (i == STAMP_UNIT) {
        return 0;
    }
    if (s.magic != STAMP_MAGIC || s.sum != fnv1a32(b, STAMP_UNIT - sizeof s.sum)) {
        return -1;
    }
    return 1;
}
