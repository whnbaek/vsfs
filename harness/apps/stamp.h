/**
 * @file stamp.h
 * @brief Self-describing payloads, which let a test program judge every unit it reads back.
 *
 * A stamped payload is a run of 32-byte units, each describing itself: which writer wrote it, which
 * of that writer's writes it belongs to, where in the file it was meant to land and a checksum over
 * the unit. A reader can therefore judge any aligned 32-byte unit it finds without a history of the
 * writes: a unit is valid, all zero (never written), or corrupt (torn, misplaced or garbage).
 * stamp_check() sorts a unit into these three by its magic and checksum alone; a valid unit in the
 * wrong place is caught by comparing its fields with what belongs there.
 *
 * The test programs in harness/apps/ include it, directly or through appio.h;
 * harness/apps/stamp.c implements it. Module code never uses it.
 */
#ifndef STAMP_H
#define STAMP_H

#include <stdint.h>

#define STAMP_UNIT 32                  /**< bytes in one unit; the size of struct stamp */
#define STAMP_MAGIC 0x53544d50u        /**< the magic of every stamped unit */

/** One unit as it lies in the payload: 32 bytes, host byte order, no padding. */
struct stamp {
    uint32_t magic;     /**< STAMP_MAGIC */
    uint16_t writer;    /**< the id of the writer that made the fill */
    uint16_t unit;      /**< index of this unit within its fill, modulo 65536 */
    uint32_t seq;       /**< the writer's sequence number of the fill */
    uint32_t tag;       /**< caller-defined, for example a file id */
    uint64_t pos;       /**< this unit's file offset */
    uint32_t nunits;    /**< units in the fill */
    uint32_t sum;       /**< FNV-1a-32 over the other 28 bytes */
};

/**
 * @brief Fills a buffer with one fill: @p nunits stamped units.
 *
 * Unit u, for u from 0 to nunits - 1, carries @p writer, unit index u, @p seq, @p tag, its pos,
 * @p nunits and its checksum.
 *
 * @param[out] buf  Receives nunits * STAMP_UNIT bytes.
 * @param nunits    The number of units.
 * @param writer    The writer's id.
 * @param seq       The writer's sequence number of this fill.
 * @param tag       Caller-defined, for example a file id.
 * @param pos       The file offset the first unit will land at: unit u carries
 *                  pos + STAMP_UNIT * u.
 */
void stamp_fill(void *buf, uint32_t nunits, uint16_t writer, uint32_t seq, uint32_t tag, uint64_t pos);

/**
 * @brief Decodes one unit and judges it by its magic and checksum.
 *
 * It does not judge placement: compare the decoded pos, unit, writer and seq with what belongs at
 * the unit's place.
 *
 * @param unit      STAMP_UNIT bytes, at any alignment.
 * @param[out] out  NULL, or receives the 32 bytes as a struct stamp, whatever the verdict.
 * @return 1 for a valid unit (magic STAMP_MAGIC and a matching checksum), 0 when all 32 bytes are
 *         zero, or -1 for anything else (corrupt).
 */
int stamp_check(const void *unit, struct stamp *out);

#endif
