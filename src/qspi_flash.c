/*
 * QSPI external-flash app backup for BLE DFU rollback.
 *
 * Implements the public API in qspi_flash.h. Compiled only when
 * HAVE_QSPI_BACKUP=1 (Makefile gates the C_SRC entry).
 *
 * Target part: Winbond W25Q64JV (JEDEC EF 40 17). The QE bit in
 * Status Register-2 must be set before any quad I/O — see qspi_open().
 */

#include "qspi_flash.h"

#include <stddef.h>
#include <string.h>

#include "boards.h"

#include "nrfx_qspi.h"
#include "nrfx_nvmc.h"
#include "nrf_wdt.h"

#include "dfu_types.h"
#include "bootloader_types.h"
#include "bootloader_settings.h"
#include "crc16.h"

/* Lockstep contract with the iLabs nRF52 Arduino BSP.
 *
 * The BSP's InternalFileSystem places its LittleFS partition immediately below
 * the bootloader, sized to use the full DFU_APP_DATA_RESERVED region, with the
 * partition END equal to BOOTLOADER_REGION_START. Concretely it expects:
 *
 *   LFS_FLASH_ADDR        == 0xE6000
 *   LFS_FLASH_TOTAL_SIZE  == 40 KB  (10 pages)
 *   LFS partition end     == 0xF0000   (== BOOTLOADER_REGION_START)
 *
 * If BOOTLOADER_REGION_START or DFU_APP_DATA_RESERVED ever drift from these
 * values without a coordinated BSP update, the first LittleFS write from the
 * application will erase the bootloader's reset vector and brick the unit
 * (recoverable only via SWD). Catch the drift at build time.
 *
 * The mirror of this check lives in:
 *   <BSP>/libraries/InternalFileSytem/src/InternalFileSystem.cpp
 * under the ARDUINO_CONNECTIVITY_840 / ARDUINO_CHALLENGER_840_BLE conditional.
 * Update BOTH sides in lockstep. */
#if defined(NRF52840_XXAA)
_Static_assert(BOOTLOADER_REGION_START == 0x000F0000u,
               "iLabs BSP expects QSPI-variant bootloader at 0x000F0000. "
               "If you shift BOOTLOADER_REGION_START, also update "
               "LFS_FLASH_ADDR in the BSP's InternalFileSystem.cpp.");
_Static_assert(DFU_APP_DATA_RESERVED == 10u * 4096u,
               "iLabs BSP allocates 40 KB to LittleFS at 0xE6000-0xF0000. "
               "DFU_APP_DATA_RESERVED must equal 40 KB (10 pages).");
#endif

#define QSPI_SECTOR_SIZE   4096u
#define QSPI_PROG_CHUNK    4096u   /* staging buffer / program granularity */

#define W25Q_JEDEC_BYTE0   0xEFu   /* Winbond manufacturer ID */
#define W25Q_JEDEC_BYTE1   0x40u   /* memory type */
#define W25Q_JEDEC_BYTE2   0x17u   /* W25Q64JV (8 MB) */

/* W25Q opcodes (issued via QSPI custom-instruction interface) */
#define W25Q_CMD_JEDEC_ID         0x9Fu
#define W25Q_CMD_READ_SR2         0x35u
#define W25Q_CMD_WRITE_SR2        0x31u
#define W25Q_CMD_WRITE_ENABLE_VOL 0x50u
#define W25Q_SR2_QE_BIT           0x02u

/* RAM staging buffer for flash <-> QSPI copies. Must be 32-bit aligned and
 * placed in Data RAM (nrfx_qspi DMA constraint). */
static uint8_t s_buf[QSPI_PROG_CHUNK] __attribute__((aligned(4)));

static bool s_qspi_active = false;

static void feed_wdt(void)
{
    if ( nrf_wdt_started(NRF_WDT) )
    {
        for (uint8_t i = 0; i < 8; i++) nrf_wdt_reload_request_set(NRF_WDT, i);
    }
}

static bool cinstr_xfer(uint8_t opcode, nrf_qspi_cinstr_len_t len,
                        void const *tx, void *rx)
{
    /* In standard SPI mode the W25Q64JV's IO2/IO3 act as WP#/HOLD#. They must
     * be driven HIGH or the chip can refuse writes / hold the bus. */
    nrf_qspi_cinstr_conf_t cfg = {
        .opcode    = opcode,
        .length    = len,
        .io2_level = true,
        .io3_level = true,
        .wipwait   = false,
        .wren      = false,
    };
    return nrfx_qspi_cinstr_xfer(&cfg, tx, rx) == NRFX_SUCCESS;
}

static bool qspi_open(nrf_qspi_readoc_t readoc, nrf_qspi_writeoc_t writeoc)
{
    nrfx_qspi_config_t cfg = NRFX_QSPI_DEFAULT_CONFIG(
        QSPI_PIN_SCK, QSPI_PIN_CS,
        QSPI_PIN_IO0, QSPI_PIN_IO1, QSPI_PIN_IO2, QSPI_PIN_IO3);
    cfg.prot_if.readoc  = readoc;
    cfg.prot_if.writeoc = writeoc;
    cfg.phy_if.sck_freq = NRF_QSPI_FREQ_32MDIV4;  /* 8 MHz */

    return nrfx_qspi_init(&cfg, NULL, NULL) == NRFX_SUCCESS;
}

bool qspi_flash_init(void)
{
    if (s_qspi_active) return true;

    /* Phase 1: single-line SPI for JEDEC + QE-bit setup. */
    if (!qspi_open(NRF_QSPI_READOC_FASTREAD, NRF_QSPI_WRITEOC_PP))
    {
        return false;
    }

    uint8_t jedec[3] = { 0 };
    if (!cinstr_xfer(W25Q_CMD_JEDEC_ID, NRF_QSPI_CINSTR_LEN_4B, NULL, jedec) ||
        jedec[0] != W25Q_JEDEC_BYTE0 ||
        jedec[1] != W25Q_JEDEC_BYTE1 ||
        jedec[2] != W25Q_JEDEC_BYTE2)
    {
        dbg_printf("qspi: JEDEC mismatch %02X %02X %02X\r\n",
                   jedec[0], jedec[1], jedec[2]);
        nrfx_qspi_uninit();
        return false;
    }

    /* Set QE bit volatile (no flash wear). Skip if already set. */
    uint8_t sr2 = 0;
    if (!cinstr_xfer(W25Q_CMD_READ_SR2, NRF_QSPI_CINSTR_LEN_2B, NULL, &sr2))
    {
        nrfx_qspi_uninit();
        return false;
    }
    if (!(sr2 & W25Q_SR2_QE_BIT))
    {
        if (!cinstr_xfer(W25Q_CMD_WRITE_ENABLE_VOL, NRF_QSPI_CINSTR_LEN_1B, NULL, NULL))
        {
            nrfx_qspi_uninit();
            return false;
        }
        uint8_t new_sr2 = sr2 | W25Q_SR2_QE_BIT;
        if (!cinstr_xfer(W25Q_CMD_WRITE_SR2, NRF_QSPI_CINSTR_LEN_2B, &new_sr2, NULL))
        {
            nrfx_qspi_uninit();
            return false;
        }
        if (!cinstr_xfer(W25Q_CMD_READ_SR2, NRF_QSPI_CINSTR_LEN_2B, NULL, &sr2) ||
            !(sr2 & W25Q_SR2_QE_BIT))
        {
            nrfx_qspi_uninit();
            return false;
        }
    }

    /* Phase 2: re-init in quad mode. */
    nrfx_qspi_uninit();
    if (!qspi_open(NRF_QSPI_READOC_READ4O, NRF_QSPI_WRITEOC_PP4O))
    {
        dbg_printf("qspi: quad re-init failed\r\n");
        return false;
    }

    dbg_printf("qspi: init ok (W25Q JEDEC %02X %02X %02X)\r\n",
               jedec[0], jedec[1], jedec[2]);
    s_qspi_active = true;
    return true;
}

void qspi_flash_deinit(void)
{
    if (!s_qspi_active) return;
    nrfx_qspi_uninit();
    s_qspi_active = false;
}

bool qspi_flash_read(uint32_t addr, void *buf, uint32_t len)
{
    if (!s_qspi_active || (len & 3u) || ((uintptr_t)buf & 3u)) return false;
    return nrfx_qspi_read(buf, len, addr) == NRFX_SUCCESS;
}

bool qspi_flash_program(uint32_t addr, void const *buf, uint32_t len)
{
    if (!s_qspi_active || (len & 3u) || ((uintptr_t)buf & 3u)) return false;
    return nrfx_qspi_write(buf, len, addr) == NRFX_SUCCESS;
}

bool qspi_flash_erase_4k(uint32_t addr)
{
    if (!s_qspi_active) return false;
    return nrfx_qspi_erase(NRF_QSPI_ERASE_LEN_4KB, addr) == NRFX_SUCCESS;
}

bool qspi_flash_erase_range(uint32_t addr, uint32_t len)
{
    if (!s_qspi_active) return false;
    /* Round up to next sector. addr expected to be sector-aligned. */
    uint32_t end = addr + ((len + QSPI_SECTOR_SIZE - 1) & ~(QSPI_SECTOR_SIZE - 1));
    for (uint32_t a = addr; a < end; a += QSPI_SECTOR_SIZE)
    {
        if (!qspi_flash_erase_4k(a)) return false;
        feed_wdt();
    }
    return true;
}

/*--------------------------------------------------------------------------
 * High-level backup operations.
 *------------------------------------------------------------------------*/

static uint32_t round_up_4k(uint32_t v)
{
    return (v + QSPI_SECTOR_SIZE - 1) & ~(QSPI_SECTOR_SIZE - 1);
}

bool qspi_backup_save_current_app(void)
{
    bootloader_settings_t const *p_settings;
    bootloader_util_settings_get(&p_settings);

    if (p_settings->bank_0 != BANK_VALID_APP)
    {
        dbg_printf("qspi: backup skip — bank_0 not valid (0x%X)\r\n",
                   p_settings->bank_0);
        return false;
    }
    uint32_t app_size = p_settings->bank_0_size;
    if (app_size == 0 || app_size > QSPI_BACKUP_IMAGE_MAX)
    {
        dbg_printf("qspi: backup skip — bad size %lu\r\n",
                   (unsigned long)app_size);
        return false;
    }

    dbg_printf("qspi: backup start, app_size=%lu\r\n", (unsigned long)app_size);

    if (!qspi_flash_init())
    {
        dbg_printf("qspi: backup abort — init failed\r\n");
        return false;
    }

    /* Erase header sector first — partial writes after this point are
     * automatically invalidated by the missing magic on next boot. */
    if (!qspi_flash_erase_range(QSPI_BACKUP_HEADER_ADDR,
                                QSPI_BACKUP_IMAGE_ADDR + round_up_4k(app_size)))
    {
        dbg_printf("qspi: backup abort — erase failed\r\n");
        qspi_flash_deinit();
        return false;
    }

    uint16_t crc = 0;
    bool first = true;
    for (uint32_t off = 0; off < app_size; off += QSPI_PROG_CHUNK)
    {
        uint32_t chunk = (app_size - off >= QSPI_PROG_CHUNK)
                            ? QSPI_PROG_CHUNK : (app_size - off);
        /* Round chunk up to 4-byte multiple for QSPI write alignment.
         * Trailing bytes beyond app_size will be 0xFF (erased state) — they
         * are not included in the CRC. */
        uint32_t wlen = (chunk + 3u) & ~3u;

        memcpy(s_buf, (void const *)(DFU_BANK_0_REGION_START + off), chunk);
        if (wlen > chunk) memset(s_buf + chunk, 0xFF, wlen - chunk);

        if (!qspi_flash_program(QSPI_BACKUP_IMAGE_ADDR + off, s_buf, wlen))
        {
            dbg_printf("qspi: backup abort — program failed at off=%lu\r\n",
                       (unsigned long)off);
            qspi_flash_deinit();
            return false;
        }
        crc = first ? crc16_compute(s_buf, chunk, NULL)
                    : crc16_compute(s_buf, chunk, &crc);
        first = false;
        feed_wdt();
    }

    /* Build header. sizeof must be a multiple of 4 (QSPI alignment). */
    qspi_backup_header_t hdr = { 0 };
    hdr.magic    = QSPI_BACKUP_MAGIC;
    hdr.version  = QSPI_BACKUP_VERSION;
    hdr.app_size = app_size;
    hdr.app_crc16    = crc;
    hdr.header_crc16 = crc16_compute((uint8_t const *)&hdr,
                                     offsetof(qspi_backup_header_t, header_crc16),
                                     NULL);
    hdr.sentinel = QSPI_BACKUP_SENTINEL;

    /* Header struct is 20 B (multiple of 4). Stage it through the aligned
     * static buffer to be doubly sure of DMA alignment. */
    memcpy(s_buf, &hdr, sizeof(hdr));
    bool ok = qspi_flash_program(QSPI_BACKUP_HEADER_ADDR, s_buf, sizeof(hdr));

    dbg_printf("qspi: backup %s (size=%lu crc=0x%04X)\r\n",
               ok ? "ok" : "header-write failed",
               (unsigned long)app_size, crc);

    qspi_flash_deinit();
    return ok;
}

bool qspi_backup_check_and_restore(void)
{
    dbg_printf("qspi: restore check\r\n");
    if (!qspi_flash_init()) return false;

    qspi_backup_header_t hdr;
    memset(&hdr, 0, sizeof hdr);
    memcpy(s_buf, &hdr, sizeof hdr);
    if (!qspi_flash_read(QSPI_BACKUP_HEADER_ADDR, s_buf, sizeof(hdr)))
    {
        dbg_printf("qspi: restore — header read failed\r\n");
        qspi_flash_deinit();
        return false;
    }
    memcpy(&hdr, s_buf, sizeof hdr);

    uint16_t hdr_crc_expected = crc16_compute(
        (uint8_t const *)&hdr,
        offsetof(qspi_backup_header_t, header_crc16),
        NULL);

    if (hdr.magic    != QSPI_BACKUP_MAGIC    ||
        hdr.sentinel != QSPI_BACKUP_SENTINEL ||
        hdr.version  != QSPI_BACKUP_VERSION  ||
        hdr.app_size == 0                    ||
        hdr.app_size >  QSPI_BACKUP_IMAGE_MAX ||
        hdr.header_crc16 != hdr_crc_expected)
    {
        dbg_printf("qspi: no valid backup (magic=0x%08lX size=%lu)\r\n",
                   (unsigned long)hdr.magic, (unsigned long)hdr.app_size);
        qspi_flash_deinit();
        return false;
    }
    dbg_printf("qspi: backup found, size=%lu crc=0x%04X — restoring\r\n",
               (unsigned long)hdr.app_size, (unsigned)hdr.app_crc16);

    /* Stream-validate app CRC before we touch internal flash. */
    uint16_t crc = 0;
    bool first = true;
    for (uint32_t off = 0; off < hdr.app_size; off += QSPI_PROG_CHUNK)
    {
        uint32_t chunk = (hdr.app_size - off >= QSPI_PROG_CHUNK)
                            ? QSPI_PROG_CHUNK : (hdr.app_size - off);
        uint32_t rlen = (chunk + 3u) & ~3u;
        if (!qspi_flash_read(QSPI_BACKUP_IMAGE_ADDR + off, s_buf, rlen))
        {
            qspi_flash_deinit();
            return false;
        }
        crc = first ? crc16_compute(s_buf, chunk, NULL)
                    : crc16_compute(s_buf, chunk, &crc);
        first = false;
        feed_wdt();
    }
    if (crc != hdr.app_crc16)
    {
        dbg_printf("qspi: backup CRC mismatch (got 0x%04X want 0x%04X)\r\n",
                   (unsigned)crc, (unsigned)hdr.app_crc16);
        qspi_flash_deinit();
        return false;
    }

    /* Erase internal app region. */
    uint32_t page_count = (hdr.app_size + CODE_PAGE_SIZE - 1) / CODE_PAGE_SIZE;
    for (uint32_t i = 0; i < page_count; i++)
    {
        nrfx_nvmc_page_erase(DFU_BANK_0_REGION_START + i * CODE_PAGE_SIZE);
        feed_wdt();
    }

    /* Stream from QSPI -> internal flash. */
    for (uint32_t off = 0; off < hdr.app_size; off += QSPI_PROG_CHUNK)
    {
        uint32_t chunk = (hdr.app_size - off >= QSPI_PROG_CHUNK)
                            ? QSPI_PROG_CHUNK : (hdr.app_size - off);
        uint32_t rlen = (chunk + 3u) & ~3u;
        if (!qspi_flash_read(QSPI_BACKUP_IMAGE_ADDR + off, s_buf, rlen))
        {
            qspi_flash_deinit();
            return false;
        }
        /* nrfx_nvmc_words_write takes word count; round up to whole words.
         * The trailing 0xFF padding is harmless (flash is already 0xFF). */
        nrfx_nvmc_words_write(DFU_BANK_0_REGION_START + off, s_buf, rlen / 4);
        feed_wdt();
    }

    /* Write bootloader settings synchronously. SoftDevice isn't enabled yet
     * at this stage in main.c — mirror the non-OTA branch of
     * bootloader_settings_save() at bootloader.c:215-218. */
    bootloader_settings_t s;
    memset(&s, 0, sizeof s);
    s.bank_0      = BANK_VALID_APP;
    s.bank_0_crc  = hdr.app_crc16;
    s.bank_0_size = hdr.app_size;

    nrfx_nvmc_page_erase(BOOTLOADER_SETTINGS_ADDRESS);
    nrfx_nvmc_words_write(BOOTLOADER_SETTINGS_ADDRESS, &s, sizeof(s) / 4);

    dbg_printf("qspi: restore done\r\n");
    qspi_flash_deinit();
    return true;
}

void qspi_backup_invalidate(void)
{
    if (!qspi_flash_init())
    {
        dbg_printf("qspi: invalidate skipped — init failed\r\n");
        return;
    }
    bool ok = qspi_flash_erase_4k(QSPI_BACKUP_HEADER_ADDR);
    dbg_printf("qspi: backup invalidated (%s)\r\n", ok ? "ok" : "erase failed");
    qspi_flash_deinit();
}
