/*
 * Low-level QSPI external-flash driver.
 *
 * Implements the public API in qspi_flash.h (init/deinit/read/program/
 * erase). Compiled when HAVE_QSPI_BACKUP=1 (Makefile gates the C_SRC
 * entry); the FOTA apply + verify code depends on this driver. The
 * high-level app-backup operations now live in ilabs_fota_apply.c.
 *
 * Target part: Winbond W25Q64JV (JEDEC EF 40 17). The QE bit in
 * Status Register-2 must be set before any quad I/O — see qspi_open().
 */

#include "qspi_flash.h"

#include <stddef.h>
#include <string.h>

#include "boards.h"

#include "nrfx_qspi.h"
#include "nrf_wdt.h"
#include "nrf_gpio.h"

#include "dfu_types.h"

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
#define QSPI_BLOCK_SIZE    0x10000u /* 64 KB block-erase granularity */
#define QSPI_PROG_CHUNK    4096u   /* staging buffer / program granularity */

#define W25Q_JEDEC_BYTE0   0xEFu   /* Winbond manufacturer ID */
#define W25Q_JEDEC_BYTE1   0x40u   /* memory type */
#define W25Q_JEDEC_BYTE2   0x17u   /* W25Q64JV (8 MB) */

/* W25Q opcodes (issued via QSPI custom-instruction interface) */
#define W25Q_CMD_JEDEC_ID         0x9Fu
#define W25Q_CMD_READ_SR2         0x35u
#define W25Q_CMD_WRITE_SR2        0x31u
#define W25Q_CMD_WRITE_ENABLE_VOL 0x50u
#define W25Q_CMD_RELEASE_DPD      0xABu   /* Release from Deep Power-Down */
#define W25Q_SR2_QE_BIT           0x02u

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

    nrfx_err_t rc = nrfx_qspi_init(&cfg, NULL, NULL);
    if ( rc != NRFX_SUCCESS )
    {
        /* DIAGNOSTIC (Issue 3): nrfx_qspi_init fails after a software reset
         * (RESETREAS=SREQ -- NVIC_SystemReset / pyOCD) but succeeds after a
         * pin reset. The chip is fine (JEDEC reads on pin reset); the nRF QSPI
         * peripheral is left in a bad state across SYSRESETREQ. Print the rc so
         * a failing soft-reset boot localizes it before we apply the targeted
         * fix: NRFX_ERROR_INVALID_STATE (0x0BAD0004) => peripheral left enabled
         * -> fix is a defensive disable/uninit before init. */
        dbg_printf("qspi: nrfx_qspi_init failed rc=0x%08lX\r\n",
                   (unsigned long)rc);
        return false;
    }
    return true;
}

/* Wake the external W25Q from Deep Power-Down by bit-banging the 0xAB
 * (Release Power-Down) command on the QSPI pins as plain GPIO, BEFORE
 * nrfx_qspi_init runs.
 *
 * The application parks the chip in DPD (0xB9) for its low-power steady state,
 * and DPD persists across the MCU soft reset that enters the bootloader. In
 * DPD the chip ignores every opcode except 0xAB. We cannot send 0xAB via the
 * QSPI custom-instruction path because nrfx_qspi_init has to run first and it
 * itself TIMES OUT (rc = NRFX_ERROR_TIMEOUT, 0x0BAD0007) when the chip is
 * asleep -- its ACTIVATE never reaches EVENTS_READY. So drive the byte by
 * hand: disable the QSPI peripheral (so it isn't holding the pins), then clock
 * out 0xAB in SPI mode 0 (clock idle low, sample on rising edge), MSB first,
 * on SCK/CS/IO0. After CS rises the chip leaves DPD (tRES1 ~3 us; 50 us
 * margin). nrfx_qspi_init then re-assigns the pins to the peripheral. 0xAB is
 * a no-op on an already-awake chip, so this is always safe (e.g. pin reset). */
static void qspi_wake_from_dpd_gpio(void)
{
    /* Release the pins from the QSPI peripheral so GPIO writes reach them. */
    nrf_qspi_disable(NRF_QSPI);

    nrf_gpio_pin_set(QSPI_PIN_CS);          /* CS idle high */
    nrf_gpio_cfg_output(QSPI_PIN_CS);
    nrf_gpio_pin_clear(QSPI_PIN_SCK);       /* SCK idle low (mode 0) */
    nrf_gpio_cfg_output(QSPI_PIN_SCK);
    nrf_gpio_cfg_output(QSPI_PIN_IO0);      /* IO0 = MOSI in single-line mode */
    NRFX_DELAY_US(2);

    nrf_gpio_pin_clear(QSPI_PIN_CS);        /* select */
    NRFX_DELAY_US(1);

    for (int i = 7; i >= 0; i--)            /* shift out 0xAB, MSB first */
    {
        if ((0xABu >> i) & 1u) nrf_gpio_pin_set(QSPI_PIN_IO0);
        else                   nrf_gpio_pin_clear(QSPI_PIN_IO0);
        NRFX_DELAY_US(1);
        nrf_gpio_pin_set(QSPI_PIN_SCK);     /* rising edge: chip samples IO0 */
        NRFX_DELAY_US(1);
        nrf_gpio_pin_clear(QSPI_PIN_SCK);   /* falling edge */
    }

    nrf_gpio_pin_set(QSPI_PIN_CS);          /* deselect: command takes effect */
    NRFX_DELAY_US(50);                      /* tRES1 margin before re-init */
}

bool qspi_flash_init(void)
{
    if (s_qspi_active) return true;

    /* Wake the flash from Deep Power-Down via GPIO BEFORE nrfx_qspi_init --
     * otherwise init times out (NRFX_ERROR_TIMEOUT) when the chip is asleep
     * across a soft reset. See qspi_wake_from_dpd_gpio(). */
    qspi_wake_from_dpd_gpio();

    /* Phase 1: single-line SPI for JEDEC + QE-bit setup. */
    if (!qspi_open(NRF_QSPI_READOC_FASTREAD, NRF_QSPI_WRITEOC_PP))
    {
        return false;
    }

    /* Belt-and-braces second DPD release via the QSPI cinstr path. The GPIO
     * bit-bang in qspi_wake_from_dpd_gpio() (run before nrfx_qspi_init) is what
     * actually wakes the chip across a soft reset now -- nrfx_qspi_init would
     * otherwise time out before this line was ever reached. By here the chip
     * is already awake, so this 0xAB is a no-op; kept harmless + cheap. */
    (void)cinstr_xfer(W25Q_CMD_RELEASE_DPD, NRF_QSPI_CINSTR_LEN_1B, NULL, NULL);
    NRFX_DELAY_US(50);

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

    /* Prefer 64 KB block erases over 4 KB sector erases wherever the address
     * is block-aligned and a full block remains. A ~250 KB backup-save erase
     * is ~4 block erases (~0.6 s) + a handful of sector erases instead of
     * ~62 sector erases (up to ~25 s). This matters a lot: the erase runs
     * synchronously in the bootloader during the BLE OTA prepare step, so a
     * multi-second erase starves the in-progress DFU connection and the
     * controller times out / the link drops. */
    uint32_t a = addr;
    while (a < end)
    {
        if ((a & (QSPI_BLOCK_SIZE - 1u)) == 0u && (end - a) >= QSPI_BLOCK_SIZE)
        {
            if (nrfx_qspi_erase(NRF_QSPI_ERASE_LEN_64KB, a) != NRFX_SUCCESS) return false;
            a += QSPI_BLOCK_SIZE;
        }
        else
        {
            if (!qspi_flash_erase_4k(a)) return false;
            a += QSPI_SECTOR_SIZE;
        }
        feed_wdt();
    }
    return true;
}

/*--------------------------------------------------------------------------
 * The high-level app-backup operations (save / restore / invalidate) that
 * used to live here have moved to ilabs_fota_apply.c, which writes the
 * backup in ISLO format to the shared FOTA backup slot
 * (ILABS_FOTA_BACKUP_SLOT_ADDR) instead of a separate region at QSPI 0x0.
 * This file is now purely the low-level QSPI driver used by the FOTA apply
 * + verify code (and is still gated by HAVE_QSPI_BACKUP in the Makefile,
 * which now means "compile the QSPI driver").
 *------------------------------------------------------------------------*/
