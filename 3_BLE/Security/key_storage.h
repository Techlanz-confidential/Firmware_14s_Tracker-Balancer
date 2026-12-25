/**
 * @file  key_storage.h
 * @brief Dual-sector raw flash store for the rotatable L2 firmware public key.
 *
 * CC2340R53 Dual-Image OAD flash map:
 *   MCUboot           0x00000..0x05FFF   24 KB
 *   Primary OAD slot  0x06000..0x3DFFF  224 KB
 *   Secondary slot    0x3E000..0x75FFF  224 KB
 *   NVOCMP            0x76000..0x78FFF   12 KB (6 pages)
 *   Fault log         0x79000..0x7DFFF   20 KB (10 pages)
 *   Unused            0x7E000..0x7EFFF    4 KB
 *   KEY_STORE_BACKUP  0x7F000..0x7F7FF    2 KB
 *   KEY_STORE         0x7F800..0x7FFFF    2 KB
 *
 * Each sector holds the key in use at +0 and the one before it at KEY_STORE_PREVIOUS (the same
 * record). MCUboot needs the previous key to go back to the old image when the first image
 * signed with a new key does not start.
 *
 * Shared byte-for-byte with mcuboot_standalone/keys.c.
 */
#ifndef KEY_STORAGE_H_
#define KEY_STORAGE_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KEY_STORE_FLASH_BASE        (0x7F800u)
#define KEY_STORE_BACKUP_BASE       (0x7F000u)
#define KEY_STORE_FLASH_SIZE        (0x800u)
#define KEY_STORE_PREVIOUS          (0x100u) /* offset of the previous key in each sector */

#define KEY_STORE_MAGIC             (0x4B455953u) /* "KEYS" */
#define KEY_STORE_VERSION_V1        (0x01u)
#define KEY_STORE_VERSION_V2        (0x02u)

#define ECDSA_P256_KEY_LEN          (64u)
#define KEY_TYPE_NONE               (0x00u)
#define KEY_TYPE_ECDSA_P256         (0x01u)

#define KEY_STORE_SUCCESS           (0)
#define KEY_STORE_ERR_NO_KEY        (-1)
#define KEY_STORE_ERR_CORRUPT       (-2)
#define KEY_STORE_ERR_FLASH         (-3)
#define KEY_STORE_ERR_ARG           (-4)
#define KEY_STORE_ERR_SEQ           (-5)

typedef struct __attribute__((packed))
{
    uint32_t magic;
    uint8_t  version;
    uint8_t  keyType;
    uint8_t  keyLen;
    uint8_t  reserved;
    uint32_t keySeq;
    uint8_t  keyData[ECDSA_P256_KEY_LEN];
    uint32_t crc32;
} KeySlot_t;

typedef struct __attribute__((packed))
{
    uint32_t magic;
    uint8_t  version;
    uint8_t  keyType;
    uint8_t  keyLen;
    uint8_t  reserved;
    uint8_t  keyData[ECDSA_P256_KEY_LEN];
    uint32_t crc32;
} KeySlotV1_t;

void     KeyStore_Init(void);
int      KeyStore_ReadPublicKey(uint8_t *keyBuf, uint16_t bufLen);
int      KeyStore_ReadKeySeq(uint32_t *seqOut);
int      KeyStore_WritePublicKeyWithSeq(const uint8_t *keyData, uint16_t keyLen, uint32_t keySeq);
bool     KeyStore_HasValidKey(void);
int      KeyStore_ProvisionDefaultKey(void);
uint32_t KeyStore_ComputeCRC32(const uint8_t *data, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* KEY_STORAGE_H_ */
