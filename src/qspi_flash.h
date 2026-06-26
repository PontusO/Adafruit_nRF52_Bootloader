/*
 * Low-level QSPI external-flash driver.
 *
 * Compiled into the bootloader on boards that set HAVE_QSPI_BACKUP=1 (see
 * boards.h fallback and per-board board.h / board.mk). HAVE_FOTA=1 requires
 * it (the FOTA apply + verify code uses this driver). The high-level
 * app-backup operations now live in ilabs_fota_apply.c, which writes the
 * backup in ISLO format to the shared FOTA backup slot.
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

/* Low-level QSPI wrapper. All ops are synchronous (blocking). */
bool qspi_flash_init(void);
void qspi_flash_deinit(void);
bool qspi_flash_read(uint32_t addr, void *buf, uint32_t len);
bool qspi_flash_program(uint32_t addr, void const *buf, uint32_t len);
bool qspi_flash_erase_4k(uint32_t addr);
bool qspi_flash_erase_range(uint32_t addr, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* QSPI_FLASH_H__ */
