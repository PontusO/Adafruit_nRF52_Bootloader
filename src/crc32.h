/*
 * CRC-32/IEEE (Ethernet, Gzip, PNG, Zlib).
 *
 * Used by the iLabs FOTA settings block (src/ilabs_fota_settings.h) to
 * detect bit-rot or partial-write corruption. CRC-32 is the strongest
 * widely-supported field-integrity check that's still tiny to vendor — at
 * ~1/4 billion random-accept it eliminates the silent-rollback risk that
 * CRC-16 (1/65k) would carry for the bootloader's single point of failure.
 *
 * Polynomial 0xEDB88320 (reflected representation), init 0xFFFFFFFF,
 * xorout 0xFFFFFFFF, input/output reflected. Matches the CRC that Python's
 * binascii.crc32 / zlib.crc32 produce — useful when cross-checking from the
 * signing tool or host-side scripts.
 */

#ifndef CRC32_H__
#define CRC32_H__

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Single-shot CRC over a contiguous byte range. */
uint32_t crc32(const void *data, size_t len);

/* Streaming variant. Seed the first call with 0xFFFFFFFFu, pass the return
 * value through subsequent calls, then XOR the final result with
 * 0xFFFFFFFFu to get the IEEE CRC. */
uint32_t crc32_update(uint32_t crc, const void *data, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* CRC32_H__ */
