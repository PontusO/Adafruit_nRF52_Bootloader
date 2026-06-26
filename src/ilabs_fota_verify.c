/*
 * iLabs FOTA slot verify — see ilabs_fota_verify.h for the contract.
 *
 * Layout of the verify pipeline:
 *
 *   1. qspi_flash_read() the 84-byte header
 *   2. Validate magic / struct_size / header_version / header_crc16
 *   3. Validate device_type / slot_type / fw_version against caller's
 *      expectations
 *   4. Stream the payload in 1 KB chunks, SHA-256 each chunk
 *   5. Compare final digest against header.payload_sha256
 *
 * Phase 2 will add an ECDSA P-256 step between (5) and the OK return,
 * gated on a HAVE_FOTA_SIGNED #ifdef. The function signature and status
 * codes don't change.
 */

#include "ilabs_fota_verify.h"

#include <string.h>

#include "qspi_flash.h"
#include "sha256.h"
#include "crc16.h"

#define HASH_CHUNK_SIZE 1024u

/* Static scratch buffer for streaming payload reads. Lives in .bss; does
 * not share qspi_flash.c's s_buf because that buffer is owned by the
 * backup-save / backup-restore paths and crossing module boundaries to
 * reuse 1 KB isn't worth the coupling. */
static uint8_t s_chunk_buf[HASH_CHUNK_SIZE] __attribute__((aligned(4)));

static uint8_t validate_header(const ilabs_fota_slot_header_t *hdr,
                               uint32_t expected_slot_type,
                               uint32_t version_floor)
{
    if (hdr->magic          != ILABS_SLOT_MAGIC)          return ILABS_FOTA_STATUS_HEADER_INVALID;
    if (hdr->header_size    != ILABS_SLOT_HEADER_SIZE)    return ILABS_FOTA_STATUS_HEADER_INVALID;
    if (hdr->header_version != ILABS_SLOT_HEADER_VERSION) return ILABS_FOTA_STATUS_HEADER_INVALID;

    /* CRC-16-CCITT (poly 0x1021, init 0xFFFF, no output XOR) over the
     * first (header_size - 2) bytes, matching the signing tool. Nordic's
     * crc16_compute uses NULL as the "fresh start with 0xFFFF init" tag. */
    uint16_t expected_crc = crc16_compute((const uint8_t *)hdr,
                                          ILABS_SLOT_HEADER_SIZE - sizeof(hdr->header_crc16),
                                          NULL);
    if (hdr->header_crc16 != expected_crc) return ILABS_FOTA_STATUS_HEADER_INVALID;

    if (hdr->device_type != ILABS_DEVICE_TYPE)
    {
        return ILABS_FOTA_STATUS_DEVICE_TYPE_MISMATCH;
    }

    if (expected_slot_type != ILABS_SLOT_TYPE_INVALID &&
        hdr->slot_type     != expected_slot_type)
    {
        return ILABS_FOTA_STATUS_HEADER_INVALID;
    }

    if (version_floor != 0u && hdr->fw_version < version_floor)
    {
        return ILABS_FOTA_STATUS_VERSION_ROLLBACK;
    }

    /* payload_size sanity: > 0 and <= the biggest slot we own. Caller
     * doesn't tell us which slot they're verifying, so use the larger of
     * the two slot caps as a generic upper bound. */
    if (hdr->payload_size == 0u ||
        hdr->payload_size > ILABS_FOTA_BACKUP_SLOT_USABLE)
    {
        return ILABS_FOTA_STATUS_HEADER_INVALID;
    }

    return ILABS_FOTA_STATUS_OK;
}

uint8_t ilabs_fota_slot_verify(uint32_t slot_base_addr,
                                 uint32_t expected_slot_type,
                                 uint32_t version_floor,
                                 ilabs_fota_slot_header_t *out_header)
{
    ilabs_fota_slot_header_t hdr;

    /* ILABS_SLOT_HEADER_SIZE (84) is a multiple of 4, and hdr is naturally
     * 4-byte aligned (max field alignment is uint32_t), so the QSPI alignment
     * requirements are satisfied. */
    if (!qspi_flash_read(slot_base_addr, &hdr, ILABS_SLOT_HEADER_SIZE))
    {
        return ILABS_FOTA_STATUS_QSPI_ERROR;
    }

    uint8_t status = validate_header(&hdr, expected_slot_type, version_floor);
    if (status != ILABS_FOTA_STATUS_OK) return status;

    /* Stream-hash the payload. */
    SHA256_CTX ctx;
    sha256_init(&ctx);

    uint32_t payload_addr = slot_base_addr + ILABS_SLOT_HEADER_SIZE;
    uint32_t remaining    = hdr.payload_size;

    while (remaining > 0u)
    {
        uint32_t want = (remaining > HASH_CHUNK_SIZE) ? HASH_CHUNK_SIZE : remaining;

        /* qspi_flash_read needs len to be a multiple of 4. Round UP to the
         * next 4-byte boundary; the extra trailing bytes (0..3 of them) get
         * read into s_chunk_buf but never fed to sha256_update — we only
         * hash 'want' bytes. The overread is always safe: the byte after
         * the last payload byte either belongs to the (possibly absent)
         * signature blob, to header padding, or to the QSPI region we own.
         * QSPI itself doesn't care about partition boundaries. */
        uint32_t read_len = (want + 3u) & ~3u;
        if (!qspi_flash_read(payload_addr, s_chunk_buf, read_len))
        {
            return ILABS_FOTA_STATUS_QSPI_ERROR;
        }

        sha256_update(&ctx, s_chunk_buf, want);
        payload_addr += want;
        remaining    -= want;
    }

    uint8_t computed[SHA256_DIGEST_SIZE];
    sha256_final(&ctx, computed);

    if (memcmp(computed, hdr.payload_sha256, SHA256_DIGEST_SIZE) != 0)
    {
        return ILABS_FOTA_STATUS_VERIFY_FAILED;
    }

    if (out_header != NULL)
    {
        *out_header = hdr;
    }
    return ILABS_FOTA_STATUS_OK;
}
