MCU_SUB_VARIANT = nrf52840
HAVE_QSPI_BACKUP = 1
# iLabs FOTA receive path (LTE-pushed firmware). See
# doc/nrf52-fota-architecture.md. Pulls SHA-256 + the settings/swap state
# machine into the bootloader; phase 2 will add µECC P-256 verify.
HAVE_FOTA = 1
# Keep P0.09/P0.10 in NFC mode (don't define CONFIG_NFCT_PINS_AS_GPIOS).
# The application uses the NFCT peripheral on this board.
USE_NFCT = yes
