/*
 * iLabs FOTA slot verification.
 *
 * Reads a ISLO slot from QSPI, validates its header, optionally enforces
 * device-type / slot-type / version-rollback rules, then SHA-256-hashes
 * the payload and compares against the hash embedded in the header.
 *
 * Phase 1: SHA-256 only — bit-rot and partial-write detection, no
 * authentication. Phase 2 will add an ECDSA P-256 verify pass over
 * header||payload behind a HAVE_FOTA_SIGNED #ifdef.
 */

#ifndef ILABS_FOTA_VERIFY_H__
#define ILABS_FOTA_VERIFY_H__

#include <stdint.h>

#include "ilabs_fota_slot.h"
#include "ilabs_fota_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Verify a ISLO slot stored at slot_base_addr (a QSPI byte address).
 *
 * Returns ILABS_FOTA_STATUS_OK if the slot passes every enabled check.
 * Returns one of the ILABS_FOTA_STATUS_* codes otherwise — the caller
 * persists the returned code into ilabs_fota_settings_t.last_status_code
 * so the next-booted application can report it upstream.
 *
 * expected_slot_type:
 *   Pass ILABS_SLOT_TYPE_DOWNLOAD or ILABS_SLOT_TYPE_BACKUP to reject
 *   a header whose slot_type doesn't match (defends against bytes-at-wrong-
 *   offset bugs). Pass ILABS_SLOT_TYPE_INVALID to skip the check.
 *
 * version_floor:
 *   Permissive (>=) rollback check. If non-zero, header.fw_version must
 *   be >= version_floor or ILABS_FOTA_STATUS_VERSION_ROLLBACK is
 *   returned. Equality is accepted so QA can reflash an identical build.
 *   Pass 0 to skip the check.
 *
 * out_header:
 *   If non-NULL and the function returns OK, receives the parsed header.
 *   Useful for the swap state machine which wants header.payload_size /
 *   header.fw_version after verify succeeds. Contents are undefined on
 *   any failure return.
 *
 * Preconditions:
 *   - qspi_flash_init() has succeeded.
 *
 * Cost:
 *   ~80–120 ms for a 250 KB payload on Cortex-M4 at 64 MHz, dominated by
 *   SHA-256 software hashing. QSPI read throughput is not the bottleneck.
 */
uint8_t ilabs_fota_slot_verify(uint32_t slot_base_addr,
                                 uint32_t expected_slot_type,
                                 uint32_t version_floor,
                                 ilabs_fota_slot_header_t *out_header);

#ifdef __cplusplus
}
#endif

#endif /* ILABS_FOTA_VERIFY_H__ */
