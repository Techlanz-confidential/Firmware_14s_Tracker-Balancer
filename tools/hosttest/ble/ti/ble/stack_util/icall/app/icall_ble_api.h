/* The part of TI's GATT/GAP API that bms_telemetry.c uses, for the PC tests (values as in SDK 9.23). */
#ifndef TEST_GATT_API_H
#define TEST_GATT_API_H
#include "../../../../../../ti/ble/stack_util/icall/app/icall_ble_api.h"
#include <stdbool.h>
#include <stddef.h>
typedef uint8_t uint8;
typedef uint16_t uint16;
typedef uint32_t uint32;
#define TRUE 1
#define FALSE 0
#define FAILURE 1
#define bleMemAllocError 0x13
#define bleNoResources 0x15
#define INVALIDPARAMETER 2
#define LO_UINT16(a) ((uint8_t)((a) & 0xFFu))
#define HI_UINT16(a) ((uint8_t)(((a) >> 8) & 0xFFu))
#define BUILD_UINT16(lo, hi) ((uint16_t)((lo) | ((hi) << 8)))
#define MAX_NUM_BLE_CONNS 1
#define LINKDB_CONNHANDLE_INVALID 0xFFFF
#define ATT_BT_UUID_SIZE 2
#define ATT_HANDLE_VALUE_NOTI 0x1B
#define ATT_ERR_INVALID_HANDLE 0x01
#define ATT_ERR_ATTR_NOT_FOUND 0x0A
#define ATT_ERR_ATTR_NOT_LONG 0x0B
#define ATT_ERR_INVALID_VALUE_SIZE 0x0D
#define ATT_ERR_INSUFFICIENT_RESOURCES 0x11
#define GATT_PROP_WRITE 0x08
#define GATT_PROP_NOTIFY 0x10
#define GATT_PERMIT_READ 0x01
#define GATT_PERMIT_WRITE 0x02
#define GATT_CLIENT_CFG_NOTIFY 0x0001
#define GATT_CLIENT_CHAR_CFG_UUID 0x2902
#define GATT_MAX_ENCRYPT_KEY_SIZE 16
#define GGS_DEVICE_NAME_ATT 0
#define GAP_DEVICE_NAME_LEN 31
#define GATT_BT_UUID(name, uuid) static const uint8_t name[2] = {LO_UINT16(uuid), HI_UINT16(uuid)}
typedef struct { uint8_t len; const uint8_t *uuid; } gattAttrType_t;
typedef struct { gattAttrType_t type; uint8_t permissions; uint16_t handle; uint8_t *pValue; } gattAttribute_t;
typedef struct { uint16_t connHandle; uint8_t value; } gattCharCfg_t;
typedef struct { uint16_t handle; uint16_t len; uint8_t *pValue; } attHandleValueNoti_t;
typedef union { attHandleValueNoti_t handleValueNoti; } gattMsg_t;
#define GATT_BT_ATT(uuid, permit, value) {{ATT_BT_UUID_SIZE, (uuid)}, (permit), 0, (uint8_t *)(value)}
#define GATT_NUM_ATTRS(table) (sizeof(table) / sizeof((table)[0]))
typedef bStatus_t (*pfnGATTReadAttrCB_t)(uint16_t, gattAttribute_t *, uint8_t *, uint16_t *, uint16_t, uint16_t, uint8_t);
typedef bStatus_t (*pfnGATTWriteAttrCB_t)(uint16_t, gattAttribute_t *, uint8_t *, uint16_t, uint16_t, uint8_t);
typedef struct { pfnGATTReadAttrCB_t pfnReadAttrCB; pfnGATTWriteAttrCB_t pfnWriteAttrCB; void *pfnAuthorizeAttrCB; } gattServiceCBs_t;
extern const uint8_t primaryServiceUUID[2], characterUUID[2], clientCharCfgUUID[2];
void *GATT_bm_alloc(uint16_t handle, uint8_t opcode, uint16_t size, uint16_t *allocated);
void GATT_bm_free(gattMsg_t *msg, uint8_t opcode);
bStatus_t GATT_Notification(uint16_t handle, attHandleValueNoti_t *packet, uint8_t authenticated);
void GATTServApp_InitCharCfg(uint16_t handle, gattCharCfg_t *table);
bStatus_t GATTServApp_ProcessCCCWriteReq(uint16_t handle, gattAttribute_t *attr, uint8_t *value, uint16_t len, uint16_t offset, uint16_t valid);
bStatus_t GATTServApp_RegisterService(gattAttribute_t *table, uint16_t count, uint8_t keySize, const gattServiceCBs_t *callbacks);
bStatus_t GGS_SetParameter(uint8_t param, uint8_t len, void *value);
uint8_t linkDB_NumActive(void);
bStatus_t HCI_EXT_DisconnectImmedCmd(uint16_t handle);
#endif
