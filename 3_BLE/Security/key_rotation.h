/**
 * @file  key_rotation.h
 * @brief Two-phase L1->L2 signing key rotation (matches oad_updater.py).
 *
 * Packet format (no length prefix; BLE transport prepends uint16_le length):
 *   0x00   4    keyVersion (big-endian, strictly > stored keySeq)
 *   0x04  64    newPubKey (raw X[32] || Y[32])
 *   0x44  var   DER ECDSA-P256 signature by L1 root key over SHA-256(bytes 0..67)
 */
#ifndef KEY_ROTATION_H_
#define KEY_ROTATION_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define KEY_ROT_VERSION_OFFSET  (0u)
#define KEY_ROT_PUBKEY_OFFSET   (4u)
#define KEY_ROT_SIG_OFFSET      (68u)
#define KEY_ROT_SIGNED_BYTES    (68u)
#define KEY_ROT_MIN_DER_SIG     (8u)
#define KEY_ROT_MAX_DER_SIG     (80u)
#define KEY_ROT_MIN_PACKET      (KEY_ROT_SIGNED_BYTES + KEY_ROT_MIN_DER_SIG)
#define KEY_ROT_MAX_PACKET      (KEY_ROT_SIGNED_BYTES + KEY_ROT_MAX_DER_SIG)

typedef enum
{
    KEY_ROT_OK        = 0,
    KEY_ROT_ERR_ARG   = 1,
    KEY_ROT_ERR_SEQ   = 2,
    KEY_ROT_ERR_SIG   = 3,
    KEY_ROT_ERR_STORE = 4,
    KEY_ROT_ERR_STATE = 5
} KeyRotationResult_e;

int  KeyRotation_ProcessPacket(const uint8_t *pkt, uint16_t len);
bool KeyRotation_HasPendingKey(void);
bool KeyRotation_GetPendingKey(uint8_t outKey[64], uint32_t *outSeq);
int  KeyRotation_VerifyImage(uint32_t imageAddr);
int  KeyRotation_CommitPendingKey(void);
void KeyRotation_ClearPendingKey(void);

#ifdef __cplusplus
}
#endif

#endif /* KEY_ROTATION_H_ */
