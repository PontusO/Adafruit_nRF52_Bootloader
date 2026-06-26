/*
 * iLabs FOTA apply — swap + watchdog state machine.
 *
 * See ilabs_fota_apply.h for the contract, and
 * doc/nrf52-fota-architecture.md for the design.
 *
 * Two paths share the public entry ilabs_fota_check_and_apply():
 *
 * == UPDATE_PENDING path (do_swap) ==
 *
 *   read settings (active block double-buffer pick)
 *      |
 *      v
 *   if retry_count >= MAX -> clear flag, record RETRY_EXHAUSTED, return
 *      |
 *      v
 *   bump retry_count, persist                          [marker survives mid-swap reset]
 *      |
 *      v
 *   slot_verify(download)                              [VERIFY_FAILED here is benign]
 *      |
 *      v
 *   save current internal app -> backup slot           [partial: caught by retry on next boot]
 *      |
 *      v
 *   copy download slot -> internal app                 [partial: bank_0_crc still old -> retry]
 *      |
 *      v
 *   verify_internal_app (re-hash)                      [fail: caught by retry]
 *      |
 *      v
 *   write Nordic bootloader_settings.bank_0_crc        [single atomic flip - new image is live]
 *      |
 *      v
 *   persist FOTA settings: clear UPDATE_PENDING, set BOOT_CONFIRM_REQUIRED,
 *   zero retry & boot_attempt_count, update versions
 *
 * == BOOT_CONFIRM_REQUIRED path (do_rollback / no-op) ==
 *
 *   read settings
 *      |
 *      v
 *   bump boot_attempt_count
 *      |
 *      v
 *   if count < MAX_BOOT_ATTEMPTS -> persist & return    [give the new image another shot]
 *      |
 *      v
 *   slot_verify(backup), copy, verify-in-place, update bootloader_settings
 *      |
 *      v
 *   clear BOOT_CONFIRM_REQUIRED, zero count, record ROLLED_BACK, persist
 */

#include "ilabs_fota_apply.h"

#include <string.h>

#include "ilabs_fota_settings.h"
#include "ilabs_fota_slot.h"
#include "ilabs_fota_verify.h"

#include "qspi_flash.h"
#include "sha256.h"
#include "crc16.h"

#include "nrfx_nvmc.h"
#include "nrf_wdt.h"

#include "dfu_types.h"
#include "bootloader_types.h"
#include "bootloader_settings.h"

/* 4 KB scratch buffer used for both QSPI reads and QSPI programs during
 * the backup-save and download-copy loops. Lives in .bss; not shared with
 * qspi_flash.c's s_buf because the modules are independent and the
 * coupling cost (extern declarations) outweighs the 4 KB RAM saving.
 *
 * Alignment is required by nrfx_qspi (4 B) and nrfx_nvmc_words_write (4 B). */
#define SCRATCH_BUF_SIZE        4096u
static uint8_t s_scratch_buf[SCRATCH_BUF_SIZE] __attribute__((aligned(4)));

/* Kick the watchdog. The bootloader's WDT timeout is generous (seconds)
 * but a 250 KB hash + 250 KB QSPI program may approach it on the slowest
 * device variants. Duplicated from qspi_flash.c:91-97; not worth a
 * dedicated header for one helper. */
static void feed_wdt(void)
{
    if ( nrf_wdt_started(NRF_WDT) )
    {
        for (uint8_t i = 0; i < 8; i++) nrf_wdt_reload_request_set(NRF_WDT, i);
    }
}

/* The internal app slot's usable size: from DFU_BANK_0_REGION_START up to
 * the start of the BSP-owned LittleFS / DFU_APP_DATA region just below
 * the bootloader. The bootloader rejects payloads larger than this. */
#define APP_SLOT_CAPACITY \
    (BOOTLOADER_REGION_START - DFU_APP_DATA_RESERVED - DFU_BANK_0_REGION_START)

/* Single-pass hash of a contiguous internal-flash range. Computes SHA-256
 * unconditionally; computes Nordic CRC-16-CCITT only if out_crc16 != NULL.
 * Internal flash is XIP, so we just feed the live flash pointer to the
 * hashers — no intermediate copy. Chunked only to feed the WDT. */
static void hash_internal_flash_range(uint32_t addr, uint32_t size,
                                      uint8_t out_sha256[SHA256_DIGEST_SIZE],
                                      uint16_t *out_crc16)
{
    SHA256_CTX sha_ctx;
    sha256_init(&sha_ctx);

    uint16_t  crc        = 0xFFFFu;
    uint16_t *p_crc_seed = NULL;

    const uint32_t CHUNK = 4096u;
    uint32_t off = 0;
    while (off < size)
    {
        uint32_t chunk = (size - off > CHUNK) ? CHUNK : (size - off);
        const uint8_t *p = (const uint8_t *)(addr + off);

        sha256_update(&sha_ctx, p, chunk);
        if (out_crc16 != NULL)
        {
            crc        = crc16_compute(p, chunk, p_crc_seed);
            p_crc_seed = &crc;
        }
        feed_wdt();
        off += chunk;
    }

    sha256_final(&sha_ctx, out_sha256);
    if (out_crc16 != NULL) *out_crc16 = crc;
}

/* Save the current internal app to the QSPI backup slot in ISLO format.
 *
 * Skips silently (returns OK) when bank_0_size is 0 or absurd — virgin
 * SWD-flashed unit, no recorded app size. In that case the swap proceeds
 * without a backup; power-loss-during-copy is still recoverable via
 * UPDATE_PENDING retry (the download slot is unaffected), but task #6's
 * watchdog rollback will have nothing to fall back to. Accept the risk
 * for the first-FOTA-on-virgin-unit case.
 *
 * *out_backup_saved reports whether a real backup was actually written. */
static uint8_t save_current_app_to_backup_slot(uint32_t app_fw_version,
                                               bool *out_backup_saved)
{
    *out_backup_saved = false;

    bootloader_settings_t const *p_dfu;
    bootloader_util_settings_get(&p_dfu);
    uint32_t app_size = p_dfu->bank_0_size;

    if (app_size == 0u || app_size > APP_SLOT_CAPACITY ||
        app_size + ILABS_SLOT_HEADER_SIZE > ILABS_FOTA_BACKUP_SLOT_USABLE)
    {
        return ILABS_FOTA_STATUS_OK;
    }

    /* Build the ISLO header. memset clears reserved[] and signature fields. */
    ilabs_fota_slot_header_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic          = ILABS_SLOT_MAGIC;
    hdr.header_size    = ILABS_SLOT_HEADER_SIZE;
    hdr.header_version = ILABS_SLOT_HEADER_VERSION;
    hdr.payload_size   = app_size;
    hdr.fw_version     = app_fw_version;
    hdr.device_type    = ILABS_DEVICE_TYPE;
    hdr.slot_type      = ILABS_SLOT_TYPE_BACKUP;
    /* flags / sig_offset / sig_size / reserved stay zero */

    hash_internal_flash_range(DFU_BANK_0_REGION_START, app_size,
                              hdr.payload_sha256, NULL);

    hdr.header_crc16 = crc16_compute((const uint8_t *)&hdr,
                                     ILABS_SLOT_HEADER_SIZE - sizeof(hdr.header_crc16),
                                     NULL);

    /* Erase only what we'll write: header sector + ceil(app_size / 4 KB) sectors.
     * qspi_flash_erase_range rounds the length up to the next 4 KB sector. */
    if (!qspi_flash_erase_range(ILABS_FOTA_BACKUP_SLOT_ADDR,
                                ILABS_SLOT_HEADER_SIZE + app_size))
    {
        return ILABS_FOTA_STATUS_QSPI_ERROR;
    }

    /* Program the header. Header size 84 is a multiple of 4 — qspi_flash_program OK. */
    if (!qspi_flash_program(ILABS_FOTA_BACKUP_SLOT_ADDR,
                            &hdr, ILABS_SLOT_HEADER_SIZE))
    {
        return ILABS_FOTA_STATUS_QSPI_ERROR;
    }

    /* Stream copy internal flash -> QSPI backup payload area. */
    uint32_t payload_addr = ILABS_FOTA_BACKUP_SLOT_ADDR + ILABS_SLOT_HEADER_SIZE;
    uint32_t off          = 0;
    while (off < app_size)
    {
        uint32_t chunk    = (app_size - off > SCRATCH_BUF_SIZE)
                                ? SCRATCH_BUF_SIZE : (app_size - off);
        uint32_t prog_len = (chunk + 3u) & ~3u;  /* round up for QSPI 4 B alignment */

        memcpy(s_scratch_buf, (const uint8_t *)(DFU_BANK_0_REGION_START + off), chunk);
        if (chunk < prog_len)
        {
            memset(s_scratch_buf + chunk, 0xFF, prog_len - chunk);
        }

        if (!qspi_flash_program(payload_addr + off, s_scratch_buf, prog_len))
        {
            return ILABS_FOTA_STATUS_QSPI_ERROR;
        }

        feed_wdt();
        off += chunk;
    }

    *out_backup_saved = true;
    return ILABS_FOTA_STATUS_OK;
}

/* Erase enough internal-flash pages to hold payload_size, then stream-copy
 * the QSPI slot's payload (at slot_base_addr + ILABS_SLOT_HEADER_SIZE)
 * into the internal app region.
 *
 * Used by both do_swap (slot_base = DOWNLOAD_SLOT) and do_rollback
 * (slot_base = BACKUP_SLOT) — same internal-flash erase + copy machinery.
 *
 * Pages erased = ceil(payload_size / CODE_PAGE_SIZE). nrfx_nvmc operates
 * on 4-byte words; the last partial chunk is padded with 0xFF so flash
 * pages beyond the live image keep their erased pattern (some apps key
 * off "is this byte 0xFF" for unused regions). */
static uint8_t copy_qspi_slot_to_internal_app(uint32_t slot_base_addr,
                                              uint32_t payload_size)
{
    /* Erase pass. */
    uint32_t page_count = (payload_size + CODE_PAGE_SIZE - 1u) / CODE_PAGE_SIZE;
    for (uint32_t i = 0; i < page_count; i++)
    {
        nrfx_nvmc_page_erase(DFU_BANK_0_REGION_START + i * CODE_PAGE_SIZE);
        feed_wdt();
    }

    /* Copy pass. */
    uint32_t qspi_src = slot_base_addr + ILABS_SLOT_HEADER_SIZE;
    uint32_t int_dst  = DFU_BANK_0_REGION_START;

    uint32_t off = 0;
    while (off < payload_size)
    {
        uint32_t chunk    = (payload_size - off > SCRATCH_BUF_SIZE)
                                ? SCRATCH_BUF_SIZE : (payload_size - off);
        uint32_t io_len   = (chunk + 3u) & ~3u;

        if (!qspi_flash_read(qspi_src + off, s_scratch_buf, io_len))
        {
            return ILABS_FOTA_STATUS_QSPI_ERROR;
        }
        if (chunk < io_len)
        {
            memset(s_scratch_buf + chunk, 0xFF, io_len - chunk);
        }

        nrfx_nvmc_words_write(int_dst + off, s_scratch_buf, io_len / 4u);

        feed_wdt();
        off += chunk;
    }

    return ILABS_FOTA_STATUS_OK;
}

/* Re-hash the freshly-written internal app, compare against the SHA from
 * the download header, and report the Nordic CRC-16 that
 * bootloader_settings.bank_0_crc needs. */
static uint8_t verify_internal_app(uint32_t app_size,
                                   const uint8_t expected_sha256[SHA256_DIGEST_SIZE],
                                   uint16_t *out_bank_0_crc)
{
    uint8_t computed_sha[SHA256_DIGEST_SIZE];
    hash_internal_flash_range(DFU_BANK_0_REGION_START, app_size,
                              computed_sha, out_bank_0_crc);

    if (memcmp(computed_sha, expected_sha256, SHA256_DIGEST_SIZE) != 0)
    {
        return ILABS_FOTA_STATUS_COPY_FAILED;
    }
    return ILABS_FOTA_STATUS_OK;
}

/* Update the Nordic bootloader_settings page so the existing
 * bootloader_app_is_valid() check accepts the new image.
 * Mirrors the non-OTA branch of bootloader_settings_save() and the
 * pattern at qspi_flash.c:401-408. */
static void update_bootloader_settings(uint16_t bank_0_crc, uint32_t bank_0_size)
{
    bootloader_settings_t s;
    memset(&s, 0, sizeof(s));
    s.bank_0      = BANK_VALID_APP;
    s.bank_0_crc  = bank_0_crc;
    s.bank_0_size = bank_0_size;

    nrfx_nvmc_page_erase(BOOTLOADER_SETTINGS_ADDRESS);
    nrfx_nvmc_words_write(BOOTLOADER_SETTINGS_ADDRESS, &s, sizeof(s) / 4u);
}

/* The verify -> backup -> copy -> verify-in-place -> commit sequence.
 *
 * On success: settings->current_app_fw_version and
 * settings->backup_slot_fw_version and settings->download_slot_fw_version
 * are updated in *settings. The caller persists with the UPDATE_PENDING
 * bit cleared and swap_retry_count zeroed.
 *
 * On failure: returns the status code; *settings is left as-is (the
 * caller persists with UPDATE_PENDING still set so retry happens). */
static uint8_t do_swap(ilabs_fota_settings_t *settings, bool *out_backup_saved)
{
    ilabs_fota_slot_header_t download_hdr;

    uint8_t status = ilabs_fota_slot_verify(ILABS_FOTA_DOWNLOAD_SLOT_ADDR,
                                              ILABS_SLOT_TYPE_DOWNLOAD,
                                              settings->current_app_fw_version,
                                              &download_hdr);
    if (status != ILABS_FOTA_STATUS_OK) return status;

    if (download_hdr.payload_size > APP_SLOT_CAPACITY)
    {
        return ILABS_FOTA_STATUS_HEADER_INVALID;
    }

    uint32_t old_app_fw_version = settings->current_app_fw_version;

    status = save_current_app_to_backup_slot(old_app_fw_version, out_backup_saved);
    if (status != ILABS_FOTA_STATUS_OK) return status;

    status = copy_qspi_slot_to_internal_app(ILABS_FOTA_DOWNLOAD_SLOT_ADDR,
                                            download_hdr.payload_size);
    if (status != ILABS_FOTA_STATUS_OK) return status;

    uint16_t app_bank_0_crc = 0;
    status = verify_internal_app(download_hdr.payload_size,
                                 download_hdr.payload_sha256,
                                 &app_bank_0_crc);
    if (status != ILABS_FOTA_STATUS_OK) return status;

    /* Atomic "new image is live" — Nordic bootloader_settings_page is one
     * 4 KB internal page; the erase+write completes (~10 ms) without
     * needing a separate journal. Power loss BEFORE this leaves the old
     * bank_0_crc in place; the new (partial) image won't pass
     * bootloader_app_is_valid(); the bootloader retries on next boot. */
    update_bootloader_settings(app_bank_0_crc, download_hdr.payload_size);

    settings->current_app_fw_version  = download_hdr.fw_version;
    settings->download_slot_fw_version = download_hdr.fw_version;
    if (*out_backup_saved)
    {
        settings->backup_slot_fw_version = old_app_fw_version;
    }

    return ILABS_FOTA_STATUS_OK;
}

/* Watchdog-triggered rollback: restore the backup slot's image into
 * internal flash. Mirror of do_swap, sourcing from the backup slot
 * instead of the download slot, and skipping the save-backup step (the
 * backup already exists; the current internal app is the one we're
 * abandoning). */
static uint8_t do_rollback(ilabs_fota_settings_t *settings)
{
    ilabs_fota_slot_header_t backup_hdr;

    uint8_t status = ilabs_fota_slot_verify(ILABS_FOTA_BACKUP_SLOT_ADDR,
                                              ILABS_SLOT_TYPE_BACKUP,
                                              0u,  /* no version floor on rollback */
                                              &backup_hdr);
    if (status != ILABS_FOTA_STATUS_OK) return status;

    if (backup_hdr.payload_size > APP_SLOT_CAPACITY)
    {
        return ILABS_FOTA_STATUS_HEADER_INVALID;
    }

    status = copy_qspi_slot_to_internal_app(ILABS_FOTA_BACKUP_SLOT_ADDR,
                                            backup_hdr.payload_size);
    if (status != ILABS_FOTA_STATUS_OK) return status;

    uint16_t app_bank_0_crc = 0;
    status = verify_internal_app(backup_hdr.payload_size,
                                 backup_hdr.payload_sha256,
                                 &app_bank_0_crc);
    if (status != ILABS_FOTA_STATUS_OK) return status;

    update_bootloader_settings(app_bank_0_crc, backup_hdr.payload_size);

    settings->current_app_fw_version = backup_hdr.fw_version;
    return ILABS_FOTA_STATUS_OK;
}

/* The settings-resident logic of check_and_apply: handles both the
 * update-pending path and the watchdog path. Split out so the public
 * function can own QSPI init/deinit symmetrically without goto. */
static uint8_t dispatch(ilabs_fota_settings_t *settings)
{
    /* Update-pending path takes precedence. A fresh UPDATE_PENDING from
     * the app implicitly supersedes a still-unconfirmed prior FOTA: the
     * new image's confirmation budget restarts at zero. */
    if (settings->flags & ILABS_FOTA_FLAG_UPDATE_PENDING)
    {
        if (settings->swap_retry_count >= ILABS_FOTA_MAX_SWAP_RETRY)
        {
            settings->flags             &= ~ILABS_FOTA_FLAG_UPDATE_PENDING;
            settings->swap_retry_count   = 0;
            settings->last_status_code   = ILABS_FOTA_STATUS_RETRY_EXHAUSTED;
            ilabs_fota_settings_write(settings);
            return ILABS_FOTA_STATUS_RETRY_EXHAUSTED;
        }

        settings->swap_retry_count++;
        if (!ilabs_fota_settings_write(settings))
        {
            return ILABS_FOTA_STATUS_QSPI_ERROR;
        }

        bool    backup_saved = false;
        uint8_t result       = do_swap(settings, &backup_saved);

        if (result == ILABS_FOTA_STATUS_OK)
        {
            settings->flags             &= ~ILABS_FOTA_FLAG_UPDATE_PENDING;
            settings->flags             |=  ILABS_FOTA_FLAG_BOOT_CONFIRM_REQUIRED;
            settings->swap_retry_count   = 0;
            settings->boot_attempt_count = 0;  /* watchdog starts fresh */
            settings->last_status_code   = ILABS_FOTA_STATUS_OK;
        }
        else
        {
            settings->last_status_code = result;
        }

        ilabs_fota_settings_write(settings);
        return result;
    }

    /* Watchdog path: prior FOTA succeeded but the app hasn't yet
     * confirmed boot. Each boot increments the counter; if it hits MAX,
     * roll back to the backup slot. */
    if (settings->flags & ILABS_FOTA_FLAG_BOOT_CONFIRM_REQUIRED)
    {
        settings->boot_attempt_count++;

        if (settings->boot_attempt_count >= ILABS_FOTA_MAX_BOOT_ATTEMPTS)
        {
            uint8_t rb_status = do_rollback(settings);

            /* Clear the flag regardless of rollback success: if the backup
             * is gone or corrupt, the operator needs to recover via
             * SWD / BLE-DFU — keeping the flag set would loop us on the
             * rollback attempt forever. */
            settings->flags             &= ~ILABS_FOTA_FLAG_BOOT_CONFIRM_REQUIRED;
            settings->boot_attempt_count = 0;
            settings->last_status_code   = (rb_status == ILABS_FOTA_STATUS_OK)
                                               ? ILABS_FOTA_STATUS_ROLLED_BACK
                                               : rb_status;
            ilabs_fota_settings_write(settings);
            return (rb_status == ILABS_FOTA_STATUS_OK)
                       ? ILABS_FOTA_STATUS_ROLLED_BACK
                       : rb_status;
        }

        /* Under the threshold — just bump and persist. */
        ilabs_fota_settings_write(settings);
        return ILABS_FOTA_STATUS_OK;
    }

    /* Nothing to do — no update pending, no watchdog state. */
    return ILABS_FOTA_STATUS_OK;
}

uint8_t ilabs_fota_check_and_apply(void)
{
    if (!qspi_flash_init())
    {
        return ILABS_FOTA_STATUS_QSPI_ERROR;
    }

    ilabs_fota_settings_t settings;
    if (!ilabs_fota_settings_read(&settings))
    {
        ilabs_fota_settings_init_default(&settings);
    }

    uint8_t rc = dispatch(&settings);

    qspi_flash_deinit();
    return rc;
}

/* ---- Shared-backup entry points for the BLE-DFU path -------------------- */

bool ilabs_fota_backup_save_current_app(void)
{
    /* Only back up a known-good app (preserves the legacy guard). */
    bootloader_settings_t const *p_dfu;
    bootloader_util_settings_get(&p_dfu);
    if (p_dfu->bank_0 != BANK_VALID_APP)
    {
        return false;
    }

    if (!qspi_flash_init())
    {
        return false;
    }

    /* Stamp the backup with the app's FOTA version if we know it. 0 is
     * fine — restore and watchdog rollback both verify with version
     * floor 0. We intentionally do NOT update settings.backup_slot_fw_version
     * here: it's informational only (restore reads the ISLO header
     * directly), and writing it would add a settings-sector erase into the
     * live DFU path. */
    uint32_t fw_version = 0u;
    ilabs_fota_settings_t s;
    if (ilabs_fota_settings_read(&s))
    {
        fw_version = s.current_app_fw_version;
    }

    bool    saved = false;
    uint8_t rc    = save_current_app_to_backup_slot(fw_version, &saved);

    qspi_flash_deinit();
    return (rc == ILABS_FOTA_STATUS_OK) && saved;
}

bool ilabs_fota_backup_restore(void)
{
    if (!qspi_flash_init())
    {
        return false;
    }

    /* slot_verify streams + SHA-256-checks the whole payload BEFORE we
     * touch internal flash, so a corrupt backup leaves the running app
     * intact (we simply don't restore). */
    ilabs_fota_slot_header_t hdr;
    uint8_t status = ilabs_fota_slot_verify(ILABS_FOTA_BACKUP_SLOT_ADDR,
                                            ILABS_SLOT_TYPE_BACKUP,
                                            0u, &hdr);
    if (status != ILABS_FOTA_STATUS_OK || hdr.payload_size > APP_SLOT_CAPACITY)
    {
        qspi_flash_deinit();
        return false;
    }

    status = copy_qspi_slot_to_internal_app(ILABS_FOTA_BACKUP_SLOT_ADDR,
                                            hdr.payload_size);
    if (status != ILABS_FOTA_STATUS_OK)
    {
        qspi_flash_deinit();
        return false;
    }

    uint16_t bank_0_crc = 0;
    status = verify_internal_app(hdr.payload_size, hdr.payload_sha256,
                                 &bank_0_crc);
    if (status != ILABS_FOTA_STATUS_OK)
    {
        qspi_flash_deinit();
        return false;
    }

    update_bootloader_settings(bank_0_crc, hdr.payload_size);

    qspi_flash_deinit();
    return true;
}
