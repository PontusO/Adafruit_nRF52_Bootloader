# nRF52 Bootloader FOTA Architecture

## Overview

Extension of the existing Adafruit nRF52 bootloader fork to support over-the-air firmware updates via LTE/WiFi, alongside the existing BLE DFU. The design adds a download staging area in QSPI flash and uses a unified slot format so the bootloader treats backup and download partitions identically.

## Signing Scheme

- **Algorithm:** ECDSA P-256 (µECC) + SHA-256
- **Private key:** Never on device — used only by the signing tool at build time
- **Public key:** Stored in protected flash (UICR customer registers or ACL-protected page), raw 64 bytes
- **Binary storage:** Plain machine code in flash, executed in place (XIP). The image is NOT stored hashed — the hash is computed and verified at runtime.

## Verification Points

1. **At DFU time:** Hash and verify the received/staged image before committing it to the app slot.
2. **At boot:** Re-hash the app slot image in flash and verify the signature before jumping. Catches bitrot or tampering. Expect ~100–200ms for a 256K image on M4 at 64 MHz.

## QSPI Flash Partitions

Three partitions in QSPI flash:

| Partition | Size | Purpose |
|-----------|------|---------|
| Backup slot | ~1 MB | Snapshot of current app before a swap. Used for rollback on failed update or corrupt app. |
| Download slot | 1 MB | Staging area for new firmware downloaded by the application over LTE/WiFi. |
| Settings block | 2 × 4 KB | Bootloader persistent state (double-buffered for transactional writes). |

### Unified Slot Format

The backup slot and download slot use **the same format**: a header (image length, version, flags, signature block) followed by the raw binary payload. This allows the bootloader to use a single set of routines (`slot_verify()`, `slot_copy_to_app()`) for both partitions.

## Internal Flash

| Region | Purpose |
|--------|---------|
| App slot | Running firmware, executed in place |
| Bootloader | Resident bootloader with BLE DFU support |
| UICR | Boot flag only — signals "there's work to do" |

## Settings Block — Double-Buffered Design

Two 4K blocks (one QSPI erase sector each) provide transactional metadata updates:

- Each block contains a **sequence/generation counter** and a **CRC32** over its contents.
- Writes go to the **inactive** block. The higher valid sequence number determines the active block.
- Power failure mid-write leaves the previous block intact.
- If both blocks are corrupt, fall back to hardcoded defaults and enter DFU mode.

### Settings block contents

- Update-pending flag
- Retry counter (for swap attempts)
- Slot validity flags
- Version information
- Any other persistent bootloader state

The UICR boot flag is the only mutable state outside QSPI. It tells the bootloader to check the settings block for details.

## Update Flow (LTE/WiFi FOTA)

1. **Application** downloads new firmware image over LTE/WiFi and writes it into the QSPI download slot (using the standard slot format, including header and signature).
2. **Application** sets the update-pending flag in the settings block and resets the MCU.
3. **Bootloader** sees the UICR boot flag, reads the settings block, finds update-pending.
4. **Bootloader** calls `slot_verify(download_slot)` — verifies signature of the staged image.
   - If verification **fails**: clear the update-pending flag, boot the current app normally. The app can report the failure upstream on next boot.
5. **Bootloader** copies current app slot → QSPI backup slot (same format).
6. **Bootloader** copies download slot → app slot.
7. **Bootloader** verifies the app slot in place (catches copy errors).
8. **Boot** the new firmware.

## Power Failure Recovery

The design is idempotent at every stage:

| Failure point | App slot state | Recovery |
|---------------|---------------|----------|
| During step 5 (backup copy) | Valid (untouched) | UICR flag still set → bootloader retries from step 4 on next boot |
| During step 6 (app slot overwrite) | Corrupt (partial) | Backup slot is valid (step 5 completed), download slot is valid (untouched) → bootloader restores from backup |
| After step 7, before app confirms | Valid (new image) | Boot-count watchdog triggers rollback if app fails to confirm (see below) |

**Key invariant:** The download slot is never erased until the full update process succeeds. During the swap, the backup slot serves as the safety net. At least one known-good image is always available in QSPI.

## Retry Counter

- **Max retries:** 3 swap attempts
- Stored in the settings block (double-buffered).
- Incremented before each swap attempt, cleared on successful boot confirmation from the app.
- After 3 failed attempts: clear the update-pending flag, boot from backup, let the app report the failure over LTE.

## Boot-Count Watchdog (Post-Update Rollback)

Handles images that are validly signed but crash on init:

- Bootloader increments a counter in retained RAM (or settings block) on each boot.
- Application confirms successful boot and clears the counter.
- If the counter reaches the threshold (3) without confirmation, the bootloader restores the backup image automatically.

## Existing BLE DFU

The LTE/WiFi FOTA lives alongside the existing bootloader-resident BLE DFU. BLE DFU continues to work as before — it writes directly to the app slot via the bootloader's existing code path. The QSPI backup mechanism (backup before overwrite, restore on failure) applies to both update paths.

## Integration with QSPI Restore-on-Boot

The existing QSPI restore-on-boot state machine runs first. If the app slot has no valid image, the bootloader restores from the backup slot. Signature verification happens **after** restore, so a restored image is also verified. If the restored image fails verification, the bootloader enters DFU mode rather than booting an unverified image.

## Signing Toolchain (Build-Side)

A host-side signing tool (Python script or similar) that:

1. Takes the raw application binary as input.
2. Computes SHA-256 over the image.
3. Signs the hash with the private key (ECDSA P-256).
4. Produces the slot-format output: header + payload + signature block.

This output is what the application downloads and writes to the QSPI download slot, and what the BLE DFU tooling packages for OTA.

## Summary of Slot Operations

```
slot_verify(slot_base_addr)
  → Read header (length, version, signature)
  → SHA-256 over payload in streaming chunks (512B–1K)
  → uECC_verify() with stored public key
  → Return pass/fail

slot_copy_to_app(slot_base_addr)
  → Read payload from QSPI slot
  → Write to internal flash app region
  → Verify in place after copy
```

Both functions are slot-agnostic — they work identically for backup and download slots.
