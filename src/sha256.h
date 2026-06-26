/*
 * SHA-256 public-domain reference implementation by Brad Conte
 *   (brad AT bradconte.com), from https://github.com/B-Con/crypto-algorithms.
 * Vendored verbatim, minor adaptations marked in sha256.c. License: public
 * domain — see upstream README.
 *
 * Used by the iLabs FOTA verify path to hash slot payloads against the
 * SHA-256 in ilabs_fota_slot_header_t. Suitable for boot-time use on
 * Cortex-M4 (~80–120 ms for a 250 KB payload at 64 MHz).
 */

/*********************************************************************
* Filename:   sha256.h
* Author:     Brad Conte (brad AT bradconte.com)
* Copyright:
* Disclaimer: This code is presented "as is" without any guarantees.
* Details:    Defines the API for the corresponding SHA-256 implementation.
*********************************************************************/

#ifndef SHA256_H
#define SHA256_H

/*************************** HEADER FILES ***************************/
#include <stddef.h>

/****************************** MACROS ******************************/
#define SHA256_BLOCK_SIZE  32           // SHA256 outputs a 32 byte digest
#define SHA256_DIGEST_SIZE SHA256_BLOCK_SIZE  // alias — the canonical name

/**************************** DATA TYPES ****************************/
typedef unsigned char BYTE;             // 8-bit byte
typedef unsigned int  WORD;             // 32-bit word, change to "long" for 16-bit machines

typedef struct {
	BYTE data[64];
	WORD datalen;
	unsigned long long bitlen;
	WORD state[8];
} SHA256_CTX;

/*********************** FUNCTION DECLARATIONS **********************/
void sha256_init(SHA256_CTX *ctx);
void sha256_update(SHA256_CTX *ctx, const BYTE data[], size_t len);
void sha256_final(SHA256_CTX *ctx, BYTE hash[]);

#endif   // SHA256_H
