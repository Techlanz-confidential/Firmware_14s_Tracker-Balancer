/**
 * @file  key_rotation.c
 * @brief Two-phase L1->L2 signed key-rotation packet handling.
 *
 *   service 0xFFB0 (or the key service) -> KeyRotation_ProcessPacket(): new public key, signed by the root key
 *        | signature and sequence number good
 *   pending key in RAM only
 *        |
 *   an OAD image arrives: KeyRotation_VerifyImage(): stored key fits? -> take it
 *                                                    pending key fits? -> store the key, take the image
 *                                                    neither -> refuse the image, keep the old key
 */
#include "key_rotation.h"

#include <stddef.h>
#include <string.h>

#include "key_storage.h"
#include "oad_signature_verify.h"
#include "root_public_key.h"

static uint8_t  pendingKey[ECDSA_P256_KEY_LEN];
static uint32_t pendingSeq;
static bool     pendingValid;

static uint32_t readVersion(const uint8_t *pkt)
{
    return ((uint32_t)pkt[KEY_ROT_VERSION_OFFSET] << 24) |
           ((uint32_t)pkt[KEY_ROT_VERSION_OFFSET + 1u] << 16) |
           ((uint32_t)pkt[KEY_ROT_VERSION_OFFSET + 2u] << 8) |
           ((uint32_t)pkt[KEY_ROT_VERSION_OFFSET + 3u]);
}

int KeyRotation_ProcessPacket(const uint8_t *pkt, uint16_t len)
{
    uint32_t version;
    uint32_t storedSeq = 0u;
    uint16_t sigLen;
    int      rc;

    if ((pkt == NULL) || (len < (uint16_t)KEY_ROT_MIN_PACKET) || (len > (uint16_t)KEY_ROT_MAX_PACKET))
    {
        return KEY_ROT_ERR_ARG;
    }

    version = readVersion(pkt);
    sigLen  = (uint16_t)(len - KEY_ROT_SIG_OFFSET);

    if (KeyStore_ReadKeySeq(&storedSeq) == KEY_STORE_SUCCESS)
    {
        if (version <= storedSeq)
        {
            return KEY_ROT_ERR_SEQ;
        }
    }

    if (pendingValid && (version <= pendingSeq))
    {
        return KEY_ROT_ERR_SEQ;
    }

    /* Always verify against the compiled-in L1 root public key, never L2. */
    rc = OadSigVerify_Sha256AndVerifyWithKey(pkt, (uint32_t)KEY_ROT_SIGNED_BYTES,
                                             &pkt[KEY_ROT_SIG_OFFSET], sigLen,
                                             ROOT_PUBLIC_KEY);
    if (rc == OAD_SIG_ERR_CRYPTO)
    {
        return KEY_ROT_ERR_STATE;
    }
    if (rc != OAD_SIG_OK)
    {
        return KEY_ROT_ERR_SIG;
    }

    (void)memcpy(pendingKey, &pkt[KEY_ROT_PUBKEY_OFFSET], sizeof(pendingKey));
    pendingSeq   = version;
    pendingValid = true;
    return KEY_ROT_OK;
}

bool KeyRotation_HasPendingKey(void)
{
    return pendingValid;
}

bool KeyRotation_GetPendingKey(uint8_t outKey[64], uint32_t *outSeq)
{
    if (!pendingValid || (outKey == NULL) || (outSeq == NULL))
    {
        return false;
    }
    (void)memcpy(outKey, pendingKey, sizeof(pendingKey));
    *outSeq = pendingSeq;
    return true;
}

void KeyRotation_ClearPendingKey(void)
{
    (void)memset(pendingKey, 0, sizeof(pendingKey));
    pendingSeq   = 0u;
    pendingValid = false;
}

int KeyRotation_CommitPendingKey(void)
{
    int rc;

    if (!pendingValid)
    {
        return KEY_ROT_ERR_STATE;
    }
    rc = KeyStore_WritePublicKeyWithSeq(pendingKey, (uint16_t)sizeof(pendingKey), pendingSeq);
    if (rc != KEY_STORE_SUCCESS)
    {
        return KEY_ROT_ERR_STORE;
    }
    KeyRotation_ClearPendingKey();
    return KEY_ROT_OK;
}

int KeyRotation_VerifyImage(uint32_t imageAddr)
{
    int rc = OadSigVerify_VerifyImage(imageAddr);
    if (rc == OAD_SIG_OK)
    {
        /* Old key still live: discard any stale staged rotation. */
        KeyRotation_ClearPendingKey();
        return OAD_SIG_OK;
    }

    if (!pendingValid)
    {
        return rc;
    }

    /* Commit the staged L2 key only once a real image verifies under it. */
    if (OadSigVerify_VerifyImageWithKey(imageAddr, pendingKey) == OAD_SIG_OK)
    {
        if (KeyRotation_CommitPendingKey() != KEY_ROT_OK)
        {
            return OAD_SIG_ERR_NO_KEY;
        }
        return OAD_SIG_OK;
    }

    return OAD_SIG_ERR_VERIFY;
}
