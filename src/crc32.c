/*
 * Bit-banged CRC-32/IEEE — see crc32.h.
 *
 * No lookup table: tradeoff is ~600 ns/byte at 64 MHz for ~80 bytes of code
 * instead of ~1.1 KB for an 8-bit table. Fine for the 60-byte settings
 * block (well under 50 µs per call). If a future caller needs to CRC a
 * large image we'd swap in a 16-entry table (~150 B, 4x speedup); the
 * function signature doesn't change.
 */

#include "crc32.h"

uint32_t crc32_update(uint32_t crc, const void *data, size_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    while (len--)
    {
        crc ^= *p++;
        for (int k = 0; k < 8; ++k)
        {
            crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1u));
        }
    }
    return crc;
}

uint32_t crc32(const void *data, size_t len)
{
    return crc32_update(0xFFFFFFFFu, data, len) ^ 0xFFFFFFFFu;
}
