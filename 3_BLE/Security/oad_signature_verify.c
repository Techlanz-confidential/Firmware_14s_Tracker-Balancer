/**
 * @file  oad_signature_verify.c
 * @brief ECDSA-P256 verification of a received MCUboot image or rotation packet.
 */
#include "oad_signature_verify.h"

#include <stddef.h>
#include <string.h>

#include "key_storage.h"

#ifndef OADSIG_HOST_TEST
#include <ti/drivers/ECDSA.h>
#include <ti/drivers/SHA2.h>
#include <ti/drivers/cryptoutils/cryptokey/CryptoKeyPlaintext.h>
#include <ti/drivers/cryptoutils/ecc/ECCParams.h>

#include "ti_drivers_config.h"

static ECDSA_Handle ecdsaHandle;
static SHA2_Handle  sha2Handle;
#endif /* OADSIG_HOST_TEST */

static bool decodeDerLength(const uint8_t **pp, const uint8_t *end, uint16_t *outLen)
{
    const uint8_t *p = *pp;
    uint16_t       len;
    uint8_t        lenByte;

    if (p >= end)
    {
        return false;
    }

    lenByte = *p++;
    if ((lenByte & 0x80u) == 0u)
    {
        len = lenByte;
    }
    else
    {
        uint8_t count = (uint8_t)(lenByte & 0x7Fu);
        if ((count == 0u) || (count > 2u) || ((size_t)(end - p) < count))
        {
            return false;
        }
        len = 0u;
        while (count > 0u)
        {
            len = (uint16_t)((len << 8) | *p++);
            count--;
        }
    }

    if ((size_t)(end - p) < len)
    {
        return false;
    }

    *pp     = p;
    *outLen = len;
    return true;
}

static bool copyDerInteger(const uint8_t *val, uint16_t len, uint8_t out[32])
{
    if ((len > 0u) && (val[0] == 0x00u))
    {
        val++;
        len--;
    }
    if ((len == 0u) || (len > 32u))
    {
        return false;
    }
    (void)memset(out, 0, 32);
    (void)memcpy(&out[32u - len], val, len);
    return true;
}

bool OadSigVerify_DecodeDer(const uint8_t *derSig, uint16_t derSigLen, uint8_t rawSig[64])
{
    const uint8_t *p;
    const uint8_t *end;
    uint16_t       seqLen;
    uint16_t       intLen;

    if ((derSig == NULL) || (rawSig == NULL) || (derSigLen < 8u))
    {
        return false;
    }

    p   = derSig;
    end = derSig + derSigLen;

    if (*p++ != 0x30u)
    {
        return false;
    }
    if (!decodeDerLength(&p, end, &seqLen))
    {
        return false;
    }
    if ((size_t)(end - p) != seqLen)
    {
        return false;
    }
    end = p + seqLen;

    if ((p >= end) || (*p++ != 0x02u) || !decodeDerLength(&p, end, &intLen))
    {
        return false;
    }
    if (!copyDerInteger(p, intLen, &rawSig[0]))
    {
        return false;
    }
    p += intLen;

    if ((p >= end) || (*p++ != 0x02u) || !decodeDerLength(&p, end, &intLen))
    {
        return false;
    }
    if (!copyDerInteger(p, intLen, &rawSig[32]))
    {
        return false;
    }
    p += intLen;

    return (p == end);
}

#ifndef OADSIG_HOST_TEST

static bool findTlvEntry(uint32_t tlvAreaAddr, uint16_t tlvTotalLen,
                         uint16_t targetType, const uint8_t **outData, uint16_t *outLen)
{
    uint32_t offset = (uint32_t)sizeof(ImageTlvInfo_t);

    while ((offset + sizeof(ImageTlvHdr_t)) <= (uint32_t)tlvTotalLen)
    {
        const ImageTlvHdr_t *hdr = (const ImageTlvHdr_t *)(tlvAreaAddr + offset);
        uint32_t valueOffset     = offset + (uint32_t)sizeof(ImageTlvHdr_t);

        if ((valueOffset + (uint32_t)hdr->it_len) > (uint32_t)tlvTotalLen)
        {
            return false;
        }
        if (hdr->it_type == targetType)
        {
            *outData = (const uint8_t *)(tlvAreaAddr + valueOffset);
            *outLen  = hdr->it_len;
            return true;
        }
        offset = valueOffset + (uint32_t)hdr->it_len;
    }

    return false;
}

static int verifyHashWithKey(const uint8_t hash[32], const uint8_t *derSig,
                             uint16_t derSigLen, const uint8_t *pubKeyRaw)
{
    ECDSA_OperationVerify op;
    CryptoKey             pubKey;
    uint8_t               uncompressed[65];
    uint8_t               rawSig[64];
    int_fast16_t          status;

    if (ecdsaHandle == NULL)
    {
        return OAD_SIG_ERR_CRYPTO;
    }
    if (!OadSigVerify_DecodeDer(derSig, derSigLen, rawSig))
    {
        return OAD_SIG_ERR_NO_SIG;
    }

    uncompressed[0] = 0x04u;
    (void)memcpy(&uncompressed[1], pubKeyRaw, ECDSA_P256_KEY_LEN);

    CryptoKeyPlaintext_initKey(&pubKey, uncompressed, sizeof(uncompressed));

    ECDSA_OperationVerify_init(&op);
    op.curve          = &ECCParams_NISTP256;
    op.theirPublicKey = &pubKey;
    op.hash           = hash;
    op.r              = &rawSig[0];
    op.s              = &rawSig[32];

    status = ECDSA_verify(ecdsaHandle, &op);
    return (status == ECDSA_STATUS_SUCCESS) ? OAD_SIG_OK : OAD_SIG_ERR_VERIFY;
}

int OadSigVerify_Init(void)
{
    ECDSA_Params ecdsaParams;
    SHA2_Params  sha2Params;

    if ((ecdsaHandle != NULL) && (sha2Handle != NULL))
    {
        return OAD_SIG_OK;
    }

    ECDSA_init();
    SHA2_init();

    ECDSA_Params_init(&ecdsaParams);
    ecdsaParams.returnBehavior = ECDSA_RETURN_BEHAVIOR_BLOCKING;
    ecdsaHandle = ECDSA_open(CONFIG_ECDSA_0, &ecdsaParams);
    if (ecdsaHandle == NULL)
    {
        return OAD_SIG_ERR_CRYPTO;
    }

    SHA2_Params_init(&sha2Params);
    sha2Params.returnBehavior = SHA2_RETURN_BEHAVIOR_BLOCKING;
    sha2Handle = SHA2_open(CONFIG_SHA2_0, &sha2Params);
    if (sha2Handle == NULL)
    {
        ECDSA_close(ecdsaHandle);
        ecdsaHandle = NULL;
        return OAD_SIG_ERR_CRYPTO;
    }

    return OAD_SIG_OK;
}

int OadSigVerify_Sha256AndVerifyWithKey(const uint8_t *message, uint32_t messageLen,
                                        const uint8_t *derSig, uint16_t derSigLen,
                                        const uint8_t *pubKeyRaw)
{
    uint8_t      hash[32];
    int_fast16_t status;

    if ((message == NULL) || (derSig == NULL) || (pubKeyRaw == NULL))
    {
        return OAD_SIG_ERR_BAD_IMAGE;
    }
    if (sha2Handle == NULL)
    {
        return OAD_SIG_ERR_CRYPTO;
    }

    status = SHA2_hashData(sha2Handle, message, messageLen, hash);
    if (status != SHA2_STATUS_SUCCESS)
    {
        return OAD_SIG_ERR_HASH;
    }

    return verifyHashWithKey(hash, derSig, derSigLen, pubKeyRaw);
}

int OadSigVerify_VerifyImage(uint32_t imageAddr)
{
    uint8_t pubKey[ECDSA_P256_KEY_LEN];

    if (KeyStore_ReadPublicKey(pubKey, (uint16_t)sizeof(pubKey)) != KEY_STORE_SUCCESS)
    {
        return OAD_SIG_ERR_NO_KEY;
    }

    return OadSigVerify_VerifyImageWithKey(imageAddr, pubKey);
}

int OadSigVerify_VerifyImageWithKey(uint32_t imageAddr, const uint8_t *pubKeyRaw)
{
    const McuBootHdr_t   *hdr = (const McuBootHdr_t *)imageAddr;
    const ImageTlvInfo_t *tlvInfo;
    const uint8_t        *sigData = NULL;
    uint32_t              tlvAreaAddr;
    uint32_t              signedLen;
    uint16_t              sigLen = 0u;
    uint16_t              tlvTotalLen;
    uint8_t               hash[32];
    int_fast16_t          status;

    if (pubKeyRaw == NULL)
    {
        return OAD_SIG_ERR_NO_KEY;
    }
    if ((hdr->ih_magic != OADSIG_IMAGE_MAGIC) || (hdr->ih_hdr_size < (uint16_t)sizeof(McuBootHdr_t)))
    {
        return OAD_SIG_ERR_BAD_IMAGE;
    }
    if (hdr->ih_img_size > OADSIG_SLOT_SIZE)
    {
        return OAD_SIG_ERR_BAD_IMAGE;
    }

    signedLen = (uint32_t)hdr->ih_hdr_size + (uint32_t)hdr->ih_protect_tlv_size + hdr->ih_img_size;
    if (signedLen > (OADSIG_SLOT_SIZE - (uint32_t)sizeof(ImageTlvInfo_t)))
    {
        return OAD_SIG_ERR_BAD_IMAGE;
    }

    tlvAreaAddr = imageAddr + signedLen;
    tlvInfo     = (const ImageTlvInfo_t *)tlvAreaAddr;
    if (tlvInfo->it_magic != OADSIG_TLV_INFO_MAGIC)
    {
        return OAD_SIG_ERR_NO_SIG;
    }

    tlvTotalLen = tlvInfo->it_tlv_tot;
    if ((tlvTotalLen < (uint16_t)(sizeof(ImageTlvInfo_t) + sizeof(ImageTlvHdr_t))) ||
        ((uint32_t)tlvTotalLen > (OADSIG_SLOT_SIZE - signedLen)))
    {
        return OAD_SIG_ERR_BAD_IMAGE;
    }
    if ((signedLen + (uint32_t)tlvTotalLen) > OADSIG_MAX_INSTALL_SIZE)
    {
        return OAD_SIG_ERR_BAD_IMAGE;
    }

    if (!findTlvEntry(tlvAreaAddr, tlvTotalLen, OADSIG_TLV_ECDSA256, &sigData, &sigLen))
    {
        return OAD_SIG_ERR_NO_SIG;
    }
    if (sha2Handle == NULL)
    {
        return OAD_SIG_ERR_CRYPTO;
    }

    status = SHA2_hashData(sha2Handle, (const void *)imageAddr, signedLen, hash);
    if (status != SHA2_STATUS_SUCCESS)
    {
        return OAD_SIG_ERR_HASH;
    }

    return verifyHashWithKey(hash, sigData, sigLen, pubKeyRaw);
}

#endif /* OADSIG_HOST_TEST */
