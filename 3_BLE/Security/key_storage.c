/**
 * @file  key_storage.c
 * @brief Dual-sector store for the rotatable L2 firmware public key.
 *
 * Writes backup (0x7F000) before primary (0x7F800) so a power loss mid-write
 * is repaired on the next KeyStore_Init() without losing the key.
 */
#include "key_storage.h"

#include <string.h>

#include "5_Storage/bms_flash.h"
#include "public_key_bytes.h"

_Static_assert(KEY_STORE_BACKUP_BASE >= (BMS_FLASH_LOG_BASE + BMS_FLASH_LOG_SIZE),
               "KEY_STORE_BACKUP overlaps fault log");
_Static_assert(KEY_STORE_FLASH_BASE >= (KEY_STORE_BACKUP_BASE + KEY_STORE_FLASH_SIZE),
               "KEY_STORE overlaps KEY_STORE_BACKUP");
_Static_assert((KEY_STORE_FLASH_BASE + KEY_STORE_FLASH_SIZE) <= 0x80000u,
               "KEY_STORE exceeds 512 KB flash");
_Static_assert((sizeof(KeySlot_t) == 80u) && (sizeof(KeySlot_t) <= KEY_STORE_PREVIOUS),
               "key record: whole 16-byte flash words, as MCUboot reads it");

#ifdef KEY_STORE_HOST_TEST
#include "flash_fake.h"
#define HwiP_disable()  (0u)
#define HwiP_restore(k) ((void)(k))
#else
#include <ti/devices/DeviceFamily.h>
#include <ti/drivers/dpl/HwiP.h>
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/flash.h)
/* clang-format on */
#endif

static const void *slotAt(uint32_t base)
{
#ifdef KEY_STORE_HOST_TEST
    return flashFake_Ptr(base);
#else
    return (const void *)base;
#endif
}

static uint8_t  cachedKey[ECDSA_P256_KEY_LEN];
static uint32_t cachedSeq;
static bool     cacheValid;

uint32_t KeyStore_ComputeCRC32(const uint8_t *data, uint32_t len)
{
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t i;

    for (i = 0u; i < len; i++)
    {
        uint8_t bit;
        crc ^= (uint32_t)data[i];
        for (bit = 0u; bit < 8u; bit++)
        {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }

    return crc ^ 0xFFFFFFFFu;
}

static int eraseSector(uint32_t base)
{
    uintptr_t key = HwiP_disable();
    uint32_t  rc  = FlashEraseSector(base);
    HwiP_restore(key);

    return (rc == 0u) ? KEY_STORE_SUCCESS : KEY_STORE_ERR_FLASH;
}

static int programSlot(uint32_t base, const KeySlot_t *slot)
{
    uintptr_t key = HwiP_disable();
    uint32_t  rc  = FlashProgram((uint8_t *)slot, base, (uint32_t)sizeof(*slot));
    HwiP_restore(key);

    return (rc == 0u) ? KEY_STORE_SUCCESS : KEY_STORE_ERR_FLASH;
}

/** @brief Erase a sector, then write the key and (unless NULL) the one before it. */
static int writeSlotVerified(uint32_t base, const KeySlot_t *slot, const KeySlot_t *previous)
{
    int rc = eraseSector(base);
    if (rc != KEY_STORE_SUCCESS)
    {
        return rc;
    }

    rc = programSlot(base, slot);
    if (rc != KEY_STORE_SUCCESS)
    {
        return rc;
    }

    if (memcmp(slotAt(base), slot, sizeof(*slot)) != 0)
    {
        return KEY_STORE_ERR_FLASH;
    }

    if (previous != NULL)
    {
        rc = programSlot(base + KEY_STORE_PREVIOUS, previous);
        if ((rc != KEY_STORE_SUCCESS) || (memcmp(slotAt(base + KEY_STORE_PREVIOUS), previous, sizeof(*previous)) != 0))
        {
            return KEY_STORE_ERR_FLASH;
        }
    }

    return KEY_STORE_SUCCESS;
}

static bool headerPlausible(uint32_t magic, uint8_t keyType, uint8_t keyLen)
{
    return (magic == KEY_STORE_MAGIC) &&
           (keyType == KEY_TYPE_ECDSA_P256) &&
           (keyLen == ECDSA_P256_KEY_LEN);
}

static bool readSlot(uint32_t base, uint8_t *keyBuf, uint32_t *seqOut)
{
    const KeySlot_t   *v2 = (const KeySlot_t *)slotAt(base);
    const KeySlotV1_t *v1 = (const KeySlotV1_t *)slotAt(base);

    if ((v2 == NULL) || !headerPlausible(v2->magic, v2->keyType, v2->keyLen))
    {
        return false;
    }

    if (v2->version == KEY_STORE_VERSION_V2)
    {
        uint32_t want = KeyStore_ComputeCRC32((const uint8_t *)v2,
                                              (uint32_t)(sizeof(*v2) - sizeof(uint32_t)));
        if (want != v2->crc32)
        {
            return false;
        }
        (void)memcpy(keyBuf, v2->keyData, ECDSA_P256_KEY_LEN);
        *seqOut = v2->keySeq;
        return true;
    }

    if (v1->version == KEY_STORE_VERSION_V1)
    {
        uint32_t want = KeyStore_ComputeCRC32((const uint8_t *)v1,
                                              (uint32_t)(sizeof(*v1) - sizeof(uint32_t)));
        if (want != v1->crc32)
        {
            return false;
        }
        (void)memcpy(keyBuf, v1->keyData, ECDSA_P256_KEY_LEN);
        *seqOut = 0u;
        return true;
    }

    return false;
}

static void buildSlot(KeySlot_t *slot, const uint8_t *keyData, uint32_t keySeq)
{
    (void)memset(slot, 0, sizeof(*slot));
    slot->magic   = KEY_STORE_MAGIC;
    slot->version = KEY_STORE_VERSION_V2;
    slot->keyType = KEY_TYPE_ECDSA_P256;
    slot->keyLen  = ECDSA_P256_KEY_LEN;
    slot->keySeq  = keySeq;
    (void)memcpy(slot->keyData, keyData, ECDSA_P256_KEY_LEN);
    slot->crc32 = KeyStore_ComputeCRC32((const uint8_t *)slot,
                                        (uint32_t)(sizeof(*slot) - sizeof(uint32_t)));
}

void KeyStore_Init(void)
{
    uint8_t  key[ECDSA_P256_KEY_LEN];
    uint32_t seq = 0u;

    cacheValid = false;
    (void)memset(cachedKey, 0, sizeof(cachedKey));
    cachedSeq = 0u;

    if (readSlot(KEY_STORE_FLASH_BASE, key, &seq))
    {
        (void)memcpy(cachedKey, key, sizeof(cachedKey));
        cachedSeq  = seq;
        cacheValid = true;
        return;
    }

    if (readSlot(KEY_STORE_BACKUP_BASE, key, &seq))
    {
        KeySlot_t repair;
        KeySlot_t previous;
        uint8_t   oldKey[ECDSA_P256_KEY_LEN];
        uint32_t  oldSeq     = 0u;
        bool      hasOldKey  = readSlot(KEY_STORE_BACKUP_BASE + KEY_STORE_PREVIOUS, oldKey, &oldSeq);

        (void)memcpy(cachedKey, key, sizeof(cachedKey));
        cachedSeq  = seq;
        cacheValid = true;
        buildSlot(&repair, key, seq);
        buildSlot(&previous, oldKey, oldSeq);
        (void)writeSlotVerified(KEY_STORE_FLASH_BASE, &repair, hasOldKey ? &previous : NULL);
    }
}

int KeyStore_ReadPublicKey(uint8_t *keyBuf, uint16_t bufLen)
{
    if ((keyBuf == NULL) || (bufLen < ECDSA_P256_KEY_LEN))
    {
        return KEY_STORE_ERR_ARG;
    }
    if (!cacheValid)
    {
        return KEY_STORE_ERR_NO_KEY;
    }
    (void)memcpy(keyBuf, cachedKey, ECDSA_P256_KEY_LEN);
    return KEY_STORE_SUCCESS;
}

int KeyStore_ReadKeySeq(uint32_t *seqOut)
{
    if (seqOut == NULL)
    {
        return KEY_STORE_ERR_ARG;
    }
    if (!cacheValid)
    {
        return KEY_STORE_ERR_NO_KEY;
    }
    *seqOut = cachedSeq;
    return KEY_STORE_SUCCESS;
}

bool KeyStore_HasValidKey(void)
{
    return cacheValid;
}

int KeyStore_WritePublicKeyWithSeq(const uint8_t *keyData, uint16_t keyLen, uint32_t keySeq)
{
    KeySlot_t slot;
    KeySlot_t previous;
    int       rc;

    if ((keyData == NULL) || (keyLen != ECDSA_P256_KEY_LEN))
    {
        return KEY_STORE_ERR_ARG;
    }
    if (cacheValid && (keySeq <= cachedSeq))
    {
        return KEY_STORE_ERR_SEQ;
    }

    buildSlot(&slot, keyData, keySeq);
    buildSlot(&previous, cacheValid ? cachedKey : OAD_PUBLIC_KEY_DEFAULT, cachedSeq); /* signed what runs now */

    rc = writeSlotVerified(KEY_STORE_BACKUP_BASE, &slot, &previous);
    if (rc != KEY_STORE_SUCCESS)
    {
        return rc;
    }
    rc = writeSlotVerified(KEY_STORE_FLASH_BASE, &slot, &previous);
    if (rc != KEY_STORE_SUCCESS)
    {
        return rc;
    }

    (void)memcpy(cachedKey, keyData, ECDSA_P256_KEY_LEN);
    cachedSeq  = keySeq;
    cacheValid = true;
    return KEY_STORE_SUCCESS;
}

int KeyStore_ProvisionDefaultKey(void)
{
    KeySlot_t slot;
    int       rc;

    if (cacheValid)
    {
        return KEY_STORE_ERR_SEQ;
    }

    buildSlot(&slot, OAD_PUBLIC_KEY_DEFAULT, 0u);

    rc = writeSlotVerified(KEY_STORE_BACKUP_BASE, &slot, NULL);
    if (rc != KEY_STORE_SUCCESS)
    {
        return rc;
    }
    rc = writeSlotVerified(KEY_STORE_FLASH_BASE, &slot, NULL);
    if (rc != KEY_STORE_SUCCESS)
    {
        return rc;
    }

    (void)memcpy(cachedKey, OAD_PUBLIC_KEY_DEFAULT, ECDSA_P256_KEY_LEN);
    cachedSeq  = 0u;
    cacheValid = true;
    return KEY_STORE_SUCCESS;
}
