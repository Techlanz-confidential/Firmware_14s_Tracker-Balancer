/**
 * @file  key_rotation_service.c
 * @brief GATT service 0xFFB0 (0xFFB1 write, 0xFFB2 notify) for L1->L2 key rotation.
 *
 * Matches oad_updater.py framing: 2-byte little-endian length prefix followed by
 * keyVersion[4 BE] || newPubKey[64] || DER_sig. Verified keys stay staged in RAM
 * (no premature reboot that would discard them) until an OAD image signed with
 * the new L2 key passes KeyRotation_VerifyImage() and commits KEY_STORE.
 */
#include <string.h>

#include "ti/ble/stack_util/comdef.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

#include "key_rotation.h"
#include "key_rotation_service.h"

#ifdef OAD_BLE_SECURITY
#define KEY_ROT_WRITE_PERMIT GATT_PERMIT_AUTHEN_WRITE
#else
#define KEY_ROT_WRITE_PERMIT GATT_PERMIT_WRITE
#endif

#define KEY_ROTATION_SERVICE_UUID   (0xFFB0u)
#define KEY_ROTATION_DATA_UUID      (0xFFB1u)
#define KEY_ROTATION_STATUS_UUID    (0xFFB2u)

#define KEY_ROT_CHAR_CNT            (2u)
#define KEY_ROT_ACC_MAX             (152u) /* 2-byte length + KEY_ROT_MAX_PACKET (148 B) + 2 B spare */

typedef enum
{
    KEY_ROT_SRV_DATA   = 0,
    KEY_ROT_SRV_STATUS = 1,
} keyRotServiceChar_e;

static uint8_t keyRotServUUID[ATT_UUID_SIZE] = {
    TI_BASE_UUID_128(KEY_ROTATION_SERVICE_UUID)
};

static uint8_t keyRotCharUUID[KEY_ROT_CHAR_CNT][ATT_UUID_SIZE] = {
    { TI_BASE_UUID_128(KEY_ROTATION_DATA_UUID) },
    { TI_BASE_UUID_128(KEY_ROTATION_STATUS_UUID) },
};

static gattAttrType_t keyRotService     = { ATT_UUID_SIZE, keyRotServUUID };
static uint8_t        keyRotDataProps   = GATT_PROP_WRITE_NO_RSP | GATT_PROP_WRITE;
static uint8_t        keyRotStatusProps = GATT_PROP_NOTIFY;
static uint8_t        keyRotCharVals[KEY_ROT_CHAR_CNT] = { 0u, 0u };
static gattCharCfg_t *keyRotStatusConfig;
static gattCharCfg_t *keyRotCCCDTable;
static uint8_t        keyRotDataDesc[]   = "Key rot data";
static uint8_t        keyRotStatusDesc[] = "Key rot status";

static gattAttribute_t keyRotAttrTbl[] = {
    GATT_BT_ATT(primaryServiceUUID,               GATT_PERMIT_READ,                        (uint8 *)&keyRotService),
    GATT_BT_ATT(characterUUID,                    GATT_PERMIT_READ,                        &keyRotDataProps),
    GATT_ATT   (keyRotCharUUID[KEY_ROT_SRV_DATA], KEY_ROT_WRITE_PERMIT,                    keyRotCharVals),
    GATT_BT_ATT(charUserDescUUID,                 GATT_PERMIT_READ,                        keyRotDataDesc),
    GATT_BT_ATT(characterUUID,                    GATT_PERMIT_READ,                        &keyRotStatusProps),
    GATT_ATT   (keyRotCharUUID[KEY_ROT_SRV_STATUS], GATT_PERMIT_READ,                      keyRotCharVals + KEY_ROT_SRV_STATUS),
    GATT_BT_ATT(clientCharCfgUUID,                GATT_PERMIT_READ | KEY_ROT_WRITE_PERMIT, (uint8_t *)&keyRotStatusConfig),
    GATT_BT_ATT(charUserDescUUID,                 GATT_PERMIT_READ,                        keyRotStatusDesc),
};

static uint16_t activeKeyRotCxnHandle = LINKDB_CONNHANDLE_INVALID;
static bool   (*keyRotPolicyFn)(void);
static uint8_t  s_acc[KEY_ROT_ACC_MAX];
static uint16_t s_accHighWater;
static uint16_t s_payloadNeed;

static void keyRotResetAcc(void)
{
    s_accHighWater = 0u;
    s_payloadNeed  = 0u;
    (void)memset(s_acc, 0, sizeof(s_acc));
}

static bStatus_t keyRotNotifyStatus(uint16 connHandle, uint8_t statusByte)
{
    uint16               target = (connHandle != LINKDB_CONNHANDLE_INVALID) ? connHandle : activeKeyRotCxnHandle;
    uint16               notify;
    attHandleValueNoti_t n;
    gattAttribute_t     *pAttr;
    bStatus_t            st;

    if (target == LINKDB_CONNHANDLE_INVALID)
    {
        return bleIncorrectMode;
    }

    notify = GATTServApp_ReadCharCfg(target, keyRotStatusConfig);
    if (notify != GATT_CLIENT_CFG_NOTIFY)
    {
        return bleIncorrectMode;
    }

    n.pValue = GATT_bm_alloc(target, ATT_HANDLE_VALUE_NOTI, 1u, NULL);
    if (n.pValue == NULL)
    {
        return ATT_ERR_INSUFFICIENT_RESOURCES;
    }

    n.pValue[0] = statusByte;
    n.len       = 1u;

    pAttr = GATTServApp_FindAttr(keyRotAttrTbl, GATT_NUM_ATTRS(keyRotAttrTbl),
                                 keyRotCharVals + KEY_ROT_SRV_STATUS);
    if (pAttr == NULL)
    {
        GATT_bm_free((gattMsg_t *)&n, ATT_HANDLE_VALUE_NOTI);
        return ATT_ERR_ATTR_NOT_FOUND;
    }

    n.handle = pAttr->handle;
    st = GATT_Notification(target, &n, FALSE);
    if (st != SUCCESS)
    {
        GATT_bm_free((gattMsg_t *)&n, ATT_HANDLE_VALUE_NOTI);
    }
    return st;
}

static void keyRotProcessAcc(uint16 connHandle)
{
    int r;

    if (s_payloadNeed < 2u)
    {
        (void)keyRotNotifyStatus(connHandle, (uint8_t)KEY_ROT_ERR_ARG);
        keyRotResetAcc();
        return;
    }
    if (s_accHighWater < (uint16_t)(2u + s_payloadNeed))
    {
        return;
    }

    if ((keyRotPolicyFn != NULL) && (keyRotPolicyFn() == false))
    {
        (void)keyRotNotifyStatus(connHandle, (uint8_t)KEY_ROT_ERR_STATE);
        keyRotResetAcc();
        return;
    }

    r = KeyRotation_ProcessPacket(s_acc + 2u, s_payloadNeed);
    (void)keyRotNotifyStatus(connHandle, (uint8_t)r);
    keyRotResetAcc();
}

static bStatus_t KeyRotReadAttrCB(uint16 connHandle, gattAttribute_t *pAttr,
                                  uint8 *pValue, uint16 *pLen, uint16 offset,
                                  uint16 maxLen, uint8 method)
{
    (void)connHandle; (void)pAttr; (void)pValue; (void)pLen;
    (void)offset; (void)maxLen; (void)method;
    return ATT_ERR_ATTR_NOT_FOUND;
}

static bStatus_t KeyRotWriteAttrCB(uint16 connHandle, gattAttribute_t *pAttr,
                                   uint8 *pValue, uint16 len, uint16 offset,
                                   uint8 method)
{
    (void)method;

    if (pAttr->type.len == ATT_BT_UUID_SIZE)
    {
        uint16 uuid = BUILD_UINT16(pAttr->type.uuid[0], pAttr->type.uuid[1]);
        if (uuid == GATT_CLIENT_CHAR_CFG_UUID)
        {
            return GATTServApp_ProcessCCCWriteReq(connHandle, pAttr, pValue, len, offset,
                                                  GATT_CLIENT_CFG_NOTIFY);
        }
        return ATT_ERR_ATTR_NOT_FOUND;
    }

    if (memcmp(pAttr->type.uuid, keyRotCharUUID[KEY_ROT_SRV_DATA], ATT_UUID_SIZE) != 0)
    {
        return ATT_ERR_ATTR_NOT_FOUND;
    }

    if ((uint32_t)offset + len > KEY_ROT_ACC_MAX)
    {
        keyRotResetAcc();
        return ATT_ERR_INVALID_VALUE;
    }

    if (offset == 0u)
    {
        keyRotResetAcc();
    }

    (void)memcpy(s_acc + offset, pValue, len);
    if ((uint16_t)(offset + len) > s_accHighWater)
    {
        s_accHighWater = (uint16_t)(offset + len);
    }

    if ((offset == 0u) && (s_accHighWater >= 2u))
    {
        s_payloadNeed = (uint16_t)s_acc[0] | ((uint16_t)s_acc[1] << 8);
        if (s_payloadNeed > (KEY_ROT_ACC_MAX - 2u))
        {
            keyRotResetAcc();
            return ATT_ERR_INVALID_VALUE;
        }
    }

    if ((s_payloadNeed > 0u) && (s_accHighWater >= (uint16_t)(2u + s_payloadNeed)))
    {
        keyRotProcessAcc(connHandle);
    }

    return SUCCESS;
}

static const gattServiceCBs_t keyRotServiceCBs = {
    KeyRotReadAttrCB,
    KeyRotWriteAttrCB,
    NULL
};

bStatus_t KeyRotation_AddService(void)
{
    uint8_t tblSize = (uint8_t)(sizeof(gattCharCfg_t) * linkDBNumConns);

    keyRotCCCDTable = (gattCharCfg_t *)ICall_malloc(tblSize);
    if (keyRotCCCDTable == NULL)
    {
        return bleMemAllocError;
    }

    keyRotStatusConfig = keyRotCCCDTable;
    GATTServApp_InitCharCfg(LINKDB_CONNHANDLE_INVALID, keyRotStatusConfig);
    keyRotResetAcc();

    return GATTServApp_RegisterService(keyRotAttrTbl, GATT_NUM_ATTRS(keyRotAttrTbl),
                                       GATT_MAX_ENCRYPT_KEY_SIZE, &keyRotServiceCBs);
}

void KeyRotation_SetPolicyCheck(bool (*policyFn)(void))
{
    keyRotPolicyFn = policyFn;
}

void KeyRotation_setActiveConnHandle(uint16 connHandle)
{
    activeKeyRotCxnHandle = connHandle;
}
