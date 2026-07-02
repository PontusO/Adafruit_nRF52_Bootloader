/*
 * iLabs FOTA apply — bootloader-time orchestrator for the swap.
 *
 * Called once near the top of main() (before ilabs_fota_backup_restore
 * and check_dfu_mode). Reads the settings block, and if the app has set
 * UPDATE_PENDING, runs the verify -> backup -> copy -> verify-in-place
 * sequence described in doc/nrf52-fota-architecture.md.
 *
 * Every step is idempotent so power loss at any point is recoverable on
 * the next boot.
 */

#ifndef ILABS_FOTA_APPLY_H__
#define ILABS_FOTA_APPLY_H__

#include <stdint.h>
#include <stdbool.h>

/* Exposes the ILABS_FOTA_STATUS_* codes that this function returns. */
#include "ilabs_fota_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

#define ILABS_FOTA_MAX_SWAP_RETRY     3u

/* The boot-count watchdog (BOOT_CONFIRM_REQUIRED / boot_attempt_count /
 * auto-rollback) was REMOVED. Confirming boot health was an application-layer
 * decision that doesn't belong in the app: it conflated "the firmware boots"
 * with "the app reached the network," and rolled back perfectly good images.
 * The bootloader now just verify -> backup -> install -> boot, with no
 * auto-rollback. Recovery from a completed-but-bad image is a corrective FOTA
 * or a UF2/SWD reflash. The BOOT_CONFIRM_REQUIRED flag bit + boot_attempt_count
 * field remain in the settings struct as reserved (a dispatch-time cleanup
 * clears any stale value an older bootloader left). */

/*
 * Top-level FOTA dispatch.
 *
 * Behavior:
 *   - No update pending: returns ILABS_FOTA_STATUS_OK as a no-op.
 *   - Update pending, retry counter exhausted: clears UPDATE_PENDING,
 *     records ILABS_FOTA_STATUS_RETRY_EXHAUSTED, returns it.
 *   - Update pending, fresh attempt:
 *       1. verifies the download slot (header + SHA over payload)
 *       2. saves the current internal app to the backup slot
 *       3. copies the download slot payload into internal flash
 *       4. re-hashes internal flash and compares to the download header
 *       5. updates the Nordic bootloader_settings page so the existing
 *          bootloader_app_is_valid() accepts the new image
 *       6. on success: clears UPDATE_PENDING, zeroes retry counter,
 *          updates current_app_fw_version
 *
 * On any failure between steps 1 and 4 UPDATE_PENDING remains set so the
 * next boot retries up to ILABS_FOTA_MAX_SWAP_RETRY times.
 *
 * Power-loss safety:
 *   - Backup is fully written (step 2) BEFORE internal flash is touched (step 3)
 *   - Download slot is never erased during apply
 *   - Settings writes are double-buffered (ilabs_fota_settings_write)
 *   - Bootloader_settings page write at step 5 is the single atomic
 *     "new image is live" point; power loss before it leaves the old
 *     bank_0_crc in place and the next boot retries
 *
 * The function manages QSPI driver init/deinit internally (so do the
 * ilabs_fota_backup_* helpers below). Safe to call when no update is
 * pending — it'll quickly determine that and return.
 *
 * Returns the status code that was (or would have been) persisted into
 * settings.last_status_code. The caller doesn't need to do anything with
 * the return value; it's exposed for diagnostic logging.
 */
uint8_t ilabs_fota_check_and_apply(void);

/*
 * Shared-backup entry points for the BLE-DFU path.
 *
 * These let the legacy BLE-DFU rollback reuse the FOTA backup slot
 * (ILABS_FOTA_BACKUP_SLOT_ADDR, ISLO format) instead of a separate QSPI
 * region, so both update bearers share one backup partition. Both manage
 * the QSPI driver init/deinit internally.
 *
 * ilabs_fota_backup_save_current_app:
 *   Called from dfu_single_bank.c before the DFU erases the running app.
 *   Saves the current internal app to the backup slot in ISLO format.
 *   Best-effort: returns false (without aborting the DFU) when the app
 *   isn't valid, the size is implausible, or QSPI fails.
 *
 * ilabs_fota_backup_restore:
 *   Called from main.c when an interrupted DFU left the internal app
 *   invalid. Validates the backup slot (header + full-payload SHA-256)
 *   BEFORE erasing internal flash, then restores it and updates the
 *   Nordic bootloader_settings page. Returns true only if the app was
 *   restored.
 */
bool ilabs_fota_backup_save_current_app(void);
bool ilabs_fota_backup_restore(void);

#ifdef __cplusplus
}
#endif

#endif /* ILABS_FOTA_APPLY_H__ */
