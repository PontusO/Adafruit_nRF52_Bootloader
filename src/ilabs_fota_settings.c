/*
 * iLabs FOTA settings block — bootloader read path.
 *
 * Reads the active block out of the two double-buffered 4 KB QSPI sectors
 * at ILABS_FOTA_SETTINGS_A_ADDR / _B_ADDR. See ilabs_fota_settings.h
 * for the wire format and validation rules.
 *
 * Phase 1 ships read-only. The write path lands with the swap state
 * machine (task #5); it will live in this file too.
 */

#include "ilabs_fota_settings.h"

#include <string.h>

#include "qspi_flash.h"
#include "crc32.h"

static bool read_and_validate(uint32_t addr, ilabs_fota_settings_t *out)
{
    /* qspi_flash_read requires 4-byte aligned buf and len-multiple-of-4.
     * ilabs_fota_settings_t is naturally 4-byte aligned (max field
     * alignment is uint32_t) and ILABS_FOTA_SETTINGS_SIZE is 64. */
    if (!qspi_flash_read(addr, out, ILABS_FOTA_SETTINGS_SIZE))
    {
        return false;
    }

    if (out->magic          != ILABS_FOTA_SETTINGS_MAGIC)   return false;
    if (out->struct_size    != ILABS_FOTA_SETTINGS_SIZE)    return false;
    if (out->struct_version != ILABS_FOTA_SETTINGS_VERSION) return false;

    /* CRC covers everything except the trailing crc32 field itself. */
    uint32_t expected = crc32(out, ILABS_FOTA_SETTINGS_SIZE - sizeof(out->crc32));
    if (out->crc32 != expected) return false;

    return true;
}

bool ilabs_fota_settings_read(ilabs_fota_settings_t *out)
{
    ilabs_fota_settings_t a;
    ilabs_fota_settings_t b;

    bool a_ok = read_and_validate(ILABS_FOTA_SETTINGS_A_ADDR, &a);
    bool b_ok = read_and_validate(ILABS_FOTA_SETTINGS_B_ADDR, &b);

    if (a_ok && b_ok)
    {
        /* Both valid - pick the higher sequence. Tiebreak goes to A; an
         * identical sequence in both blocks is a writer bug (the writer
         * always programs the inactive block with sequence = active + 1),
         * so the tiebreak only matters for one-in-a-billion corruption
         * pathologies. Sequence is uint32_t -> wraparound after ~4G
         * writes, which is many device lifetimes. */
        *out = (a.sequence >= b.sequence) ? a : b;
        return true;
    }

    if (a_ok) { *out = a; return true; }
    if (b_ok) { *out = b; return true; }

    return false;
}

void ilabs_fota_settings_init_default(ilabs_fota_settings_t *out)
{
    memset(out, 0, sizeof(*out));
    out->magic          = ILABS_FOTA_SETTINGS_MAGIC;
    out->struct_size    = ILABS_FOTA_SETTINGS_SIZE;
    out->struct_version = ILABS_FOTA_SETTINGS_VERSION;
    /* sequence = 0; the first persisted write will start at 1 so a freshly
     * erased + cold-start in-RAM default can never compare-equal to a
     * valid on-disk block. */
}

bool ilabs_fota_settings_write(ilabs_fota_settings_t *new_settings)
{
    ilabs_fota_settings_t a;
    ilabs_fota_settings_t b;

    bool a_ok = read_and_validate(ILABS_FOTA_SETTINGS_A_ADDR, &a);
    bool b_ok = read_and_validate(ILABS_FOTA_SETTINGS_B_ADDR, &b);

    uint32_t target_addr;
    uint32_t next_seq;

    if (a_ok && b_ok)
    {
        /* Write the older block (lower sequence). Tiebreak overwrites B so
         * A wins on equality, mirroring the read tiebreak. */
        if (a.sequence >= b.sequence)
        {
            target_addr = ILABS_FOTA_SETTINGS_B_ADDR;
            next_seq    = a.sequence + 1u;
        }
        else
        {
            target_addr = ILABS_FOTA_SETTINGS_A_ADDR;
            next_seq    = b.sequence + 1u;
        }
    }
    else if (a_ok)
    {
        target_addr = ILABS_FOTA_SETTINGS_B_ADDR;
        next_seq    = a.sequence + 1u;
    }
    else if (b_ok)
    {
        target_addr = ILABS_FOTA_SETTINGS_A_ADDR;
        next_seq    = b.sequence + 1u;
    }
    else
    {
        /* Cold start or both corrupt — seed A at sequence 1. */
        target_addr = ILABS_FOTA_SETTINGS_A_ADDR;
        next_seq    = 1u;
    }

    if (!qspi_flash_erase_4k(target_addr)) return false;

    new_settings->magic          = ILABS_FOTA_SETTINGS_MAGIC;
    new_settings->struct_size    = ILABS_FOTA_SETTINGS_SIZE;
    new_settings->struct_version = ILABS_FOTA_SETTINGS_VERSION;
    new_settings->sequence       = next_seq;
    new_settings->crc32          = crc32(new_settings,
                                         ILABS_FOTA_SETTINGS_SIZE - sizeof(new_settings->crc32));

    return qspi_flash_program(target_addr, new_settings, ILABS_FOTA_SETTINGS_SIZE);
}
