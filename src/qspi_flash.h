/*
 * QSPI external-flash app backup for BLE DFU rollback.
 *
 * Compiled into the bootloader only on boards that set HAVE_QSPI_BACKUP=1
 * (see boards.h fallback and per-board board.h / board.mk).
 *
 * Target part: Winbond W25Q64JV (JEDEC EF 40 17, 8 MB, 4 KB sectors).
 * Other parts will need the JEDEC check relaxed and the QE-bit dance
 * adjusted in qspi_flash.c.
 */

#ifndef QSPI_FLASH_H__
#define QSPI_FLASH_H__

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Backup layout on QSPI:
 *   0x000000..0x000FFF : header sector (struct below; rest reserved)
 *   0x001000..0x040FFF : app image (256 KB cap; covers 244 KB app region + slack)
 */
#define QSPI_BACKUP_HEADER_ADDR   0x00000000u
#define QSPI_BACKUP_IMAGE_ADDR    0x00001000u
#define QSPI_BACKUP_IMAGE_MAX     0x00040000u  /* 256 KB */

#define QSPI_BACKUP_MAGIC         0x42414B50u  /* 'BAKP' little-endian */
#define QSPI_BACKUP_SENTINEL      0x46544F4Fu  /* 'FOOT' little-endian */
#define QSPI_BACKUP_VERSION       1u

/* 20 bytes, naturally aligned. nrfx_qspi requires 32-bit alignment on both
 * the buffer address and length — sizeof must therefore be a multiple of 4. */
typedef struct
{
    uint32_t magic;          /* QSPI_BACKUP_MAGIC */
    uint32_t version;        /* QSPI_BACKUP_VERSION (full word for alignment) */
    uint32_t app_size;       /* bytes; <= QSPI_BACKUP_IMAGE_MAX */
    uint16_t app_crc16;      /* crc16_compute over app_size bytes at QSPI_BACKUP_IMAGE_ADDR */
    uint16_t header_crc16;   /* crc16_compute over preceding 14 bytes */
    uint32_t sentinel;       /* QSPI_BACKUP_SENTINEL */
} qspi_backup_header_t;

/* Low-level QSPI wrapper. All ops are synchronous (blocking). */
bool qspi_flash_init(void);
void qspi_flash_deinit(void);
bool qspi_flash_read(uint32_t addr, void *buf, uint32_t len);
bool qspi_flash_program(uint32_t addr, void const *buf, uint32_t len);
bool qspi_flash_erase_4k(uint32_t addr);
bool qspi_flash_erase_range(uint32_t addr, uint32_t len);

/* High-level backup operations.
 *
 *   qspi_backup_save_current_app   — called by dfu_single_bank.c before the
 *                                    DFU erase loop. Best-effort; never aborts
 *                                    the DFU on failure.
 *   qspi_backup_check_and_restore  — called from main.c when the internal app
 *                                    is invalid. Returns true if restore ran
 *                                    successfully.
 *   qspi_backup_invalidate         — called from bootloader.c after a fresh
 *                                    DFU has been durably committed.
 */
bool qspi_backup_save_current_app(void);
bool qspi_backup_check_and_restore(void);
void qspi_backup_invalidate(void);

#ifdef __cplusplus
}
#endif

#endif /* QSPI_FLASH_H__ */
