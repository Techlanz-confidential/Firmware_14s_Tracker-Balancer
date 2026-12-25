/**
 * @file  oad_signature_verify.h
 * @brief ECDSA-P256 verification of MCUboot images and key-rotation packets.
 */
#ifndef OAD_SIGNATURE_VERIFY_H_
#define OAD_SIGNATURE_VERIFY_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define OADSIG_IMAGE_MAGIC          (0x96F3B83Du)
#define OADSIG_TLV_INFO_MAGIC       (0x6907u)
#define OADSIG_TLV_PROT_INFO_MAGIC  (0x6908u)
#define OADSIG_TLV_SHA256           (0x10u)
#define OADSIG_TLV_ECDSA256         (0x22u)

#define OADSIG_SLOT_SIZE            (0x38000u)
#define OADSIG_MAX_INSTALL_SIZE     (OADSIG_SLOT_SIZE - (2u * 0x800u))

#define OAD_SIG_OK                  (0)
#define OAD_SIG_ERR_NO_KEY          (-1)
#define OAD_SIG_ERR_NO_SIG          (-2)
#define OAD_SIG_ERR_HASH            (-3)
#define OAD_SIG_ERR_VERIFY          (-4)
#define OAD_SIG_ERR_BAD_IMAGE       (-5)
#define OAD_SIG_ERR_CRYPTO          (-6)

typedef struct __attribute__((packed))
{
    uint16_t it_type;
    uint16_t it_len;
} ImageTlvHdr_t;

typedef struct __attribute__((packed))
{
    uint16_t it_magic;
    uint16_t it_tlv_tot;
} ImageTlvInfo_t;

typedef struct __attribute__((packed))
{
    uint32_t ih_magic;
    uint32_t ih_load_addr;
    uint16_t ih_hdr_size;
    uint16_t ih_protect_tlv_size;
    uint32_t ih_img_size;
    uint32_t ih_flags;
    uint8_t  ih_ver_major;
    uint8_t  ih_ver_minor;
    uint16_t ih_ver_revision;
    uint32_t ih_ver_build;
} McuBootHdr_t;

int  OadSigVerify_Init(void);
int  OadSigVerify_VerifyImage(uint32_t imageAddr);
int  OadSigVerify_VerifyImageWithKey(uint32_t imageAddr, const uint8_t *pubKeyRaw);
int  OadSigVerify_Sha256AndVerifyWithKey(const uint8_t *message, uint32_t messageLen,
                                         const uint8_t *derSig, uint16_t derSigLen,
                                         const uint8_t *pubKeyRaw);
bool OadSigVerify_DecodeDer(const uint8_t *derSig, uint16_t derSigLen, uint8_t rawSig[64]);

#ifdef __cplusplus
}
#endif

#endif /* OAD_SIGNATURE_VERIFY_H_ */
