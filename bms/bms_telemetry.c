/**
 * @file  bms_telemetry.c
 * @brief BMS GATT service and compact telemetry (see bms_telemetry.h).
 *
 * The GATT write callback queues one command. The BLE application timer
 * processes it and owns all NVM writes. Readings come from the BMS
 * software interrupt through BmsCore_GetReading (a seqlocked copy).
 */
#include "bms_telemetry.h"
#include "bms_usage.h"

#include <stdbool.h>
#include <FreeRTOS.h>
#include <task.h>
#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/pmctl.h)
#include DeviceFamily_constructPath(driverlib/rtc.h)
/* clang-format on */
#include <ti/drivers/dpl/HwiP.h>
#include <string.h>

#include "ti/ble/stack_util/icall/app/icall.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"
#include "ti/ble/app_util/framework/bleapputil_api.h"

#include "bms_core.h"
#include "bms_fault_log.h"
#include "bms_advertise.h"
#include "bms_version.h"
#include "bms_soc_display.h"
#include "bms_config.h"
#include "bms_models.h"
#include "ti_ble_config.h"
#include "bms_telemetry_clock.h"

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

#define BMS_TLM_SERV_UUID (0xFFF0u)
#define BMS_TLM_CMD_UUID  (0xFFF3u)
#define BMS_TLM_DATA_UUID (0xFFF4u)

#define BMS_TLM_FRAME_LEN    (20u)
#define BMS_TLM_CMD_LEN      (4u)
#define BMS_TLM_SYNC_TIME    (0x13u)
#define BMS_TLM_READ_TIME    (0x14u)
#define BMS_TLM_SYNC_LEN     (9u)
#define BMS_TLM_CMD_MAX      (20u)   /* 0x19: 4 header bytes + up to 16 data bytes */
#define BMS_TLM_LP_PERIOD_MS (2000u) /* BLE task service in low power (no central) */
_Static_assert(BMS_TLM_FRAME_LEN <= 23u - 3u, "notification exceeds default ATT payload");
#define BMS_TLM_TX_ATTEMPTS (3u)
_Static_assert(MAX_NUM_BLE_CONNS == 1, "telemetry streams to a single central");

#define BMS_TLM_FRAME_CELLS_A (0xA1u)
#define BMS_TLM_FRAME_CELLS_B (0xA2u)
#define BMS_TLM_FRAME_STATUS  (0xA3u)
#define BMS_TLM_FRAME_THR_A   (0xA4u)
#define BMS_TLM_FRAME_THR_B   (0xA5u)
#define BMS_TLM_FRAME_NTC     (0xAAu)
#define BMS_TLM_FRAME_MODEL   (0xA9u)
#define BMS_TLM_FRAME_MEMORY  (0xA8u)
#define BMS_TLM_FRAME_HEALTH  (0xA7u)
#define BMS_TLM_FRAME_ACK     (0xA6u)

#define BMS_TLM_CMD_READ_THR   (0x10u)
#define BMS_TLM_CMD_SET_THR    (0x11u)
#define BMS_TLM_CMD_DEFAULTS   (0x12u)
#define BMS_TLM_CMD_REG2       (0x15u)
#define BMS_TLM_CMD_FAULT_LOG  (0x16u)
#define BMS_TLM_CMD_INFO       (0x17u)
#define BMS_TLM_CMD_CFG_READ   (0x18u)
#define BMS_TLM_CMD_CFG_WRITE  (0x19u)
#define BMS_TLM_CMD_CFG_COMMIT (0x1Au)
#define BMS_TLM_FRAME_CFG      (0xAEu)
#define BMS_TLM_CFG_PARTS      ((sizeof(BmsConfig) + 15u) / 16u)
#define BMS_TLM_CFG_SUMMARY    (0xFFu)
_Static_assert(BMS_TLM_CMD_MAX == 4u + BMS_CFG_WRITE_MAX, "config write fits one command");
#define BMS_TLM_FRAME_INFO  (0xADu)
#define BMS_TLM_FRAME_LOG   (0xACu)
#define BMS_TLM_LOG_PARTS   (3u)    /* 48-byte record, 16 bytes per frame */
#define BMS_TLM_LOG_NONE    (0x80u) /* part byte: record missing or damaged */
#define BMS_TLM_LOG_SUMMARY (0xFFu) /* age: summary in the ACK only */
_Static_assert(sizeof(BmsFaultLog_Record) == BMS_TLM_LOG_PARTS * 16u, "log record frames");

#define BMS_TLM_OK          (0u)
#define BMS_TLM_ERR_LENGTH  (1u)
#define BMS_TLM_ERR_ID      (2u)
#define BMS_TLM_ERR_RANGE   (3u)
#define BMS_TLM_ERR_NVM     (4u)
#define BMS_TLM_ERR_COMMAND (5u)

#define BMS_TLM_FIELDS (12u)

/*============================================================================*/
/*                            GATT ATTRIBUTES                                 */
/*============================================================================*/

GATT_BT_UUID(bmsTlm_servUuid, BMS_TLM_SERV_UUID);
GATT_BT_UUID(bmsTlm_cmdUuid, BMS_TLM_CMD_UUID);
GATT_BT_UUID(bmsTlm_dataUuid, BMS_TLM_DATA_UUID);

static const gattAttrType_t bmsTlm_service = {ATT_BT_UUID_SIZE, bmsTlm_servUuid};

static uint8 bmsTlm_cmdProps = GATT_PROP_WRITE;
static uint8 bmsTlm_cmdValue[BMS_TLM_CMD_MAX];
static uint16_t bmsTlm_cmdLen;

static uint8 bmsTlm_dataProps = GATT_PROP_NOTIFY;
static uint8 bmsTlm_dataValue[BMS_TLM_FRAME_LEN];
static gattCharCfg_t bmsTlm_cfgEntry;
/* TI's CCC descriptor stores a pointer to the configuration table. */
static gattCharCfg_t *const bmsTlm_dataCfg = &bmsTlm_cfgEntry;

enum
{
    BMS_TLM_DATA_VALUE_INDEX = 4
};

static gattAttribute_t bmsTlm_attrTbl[] = {
    GATT_BT_ATT(primaryServiceUUID, GATT_PERMIT_READ, (uint8 *)&bmsTlm_service),

    GATT_BT_ATT(characterUUID, GATT_PERMIT_READ, &bmsTlm_cmdProps),
    GATT_BT_ATT(bmsTlm_cmdUuid, GATT_PERMIT_WRITE, bmsTlm_cmdValue),

    GATT_BT_ATT(characterUUID, GATT_PERMIT_READ, &bmsTlm_dataProps),
    [BMS_TLM_DATA_VALUE_INDEX] = GATT_BT_ATT(bmsTlm_dataUuid, 0, bmsTlm_dataValue),
    GATT_BT_ATT(clientCharCfgUUID, GATT_PERMIT_READ | GATT_PERMIT_WRITE, (uint8 *)&bmsTlm_dataCfg),
};

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsThresholds bmsTlm_thresholds;
static BmsThresholds_Source bmsTlm_source;
static uint16_t bmsTlm_storedCrc;
static uint8_t bmsTlm_slot;
static uint8_t bmsTlm_setSeq;
static bool bmsTlm_sendThr;
static bool bmsTlm_thrSecond; /* THR_A sent, THR_B next */
static volatile bool bmsTlm_commandPending;
static uint16_t bmsTlm_commandOwner;
static uint32_t bmsTlm_notifyFails;
static uint8_t bmsTlm_faults;
static uint16_t bmsTlm_disconnects;
static uint8_t bmsTlm_lastReason;
static uint8_t bmsTlm_healthCount;
static bool bmsTlm_modelDue;
static bool bmsTlm_ntcDue;
static bool bmsTlm_faultMapDue;
static uint8_t bmsTlm_txAttemptsLeft;
static uint8_t bmsTlm_logAge;
static uint8_t bmsTlm_logPart; /* next part to send */
static bool bmsTlm_logSending;
static const BmsFaultLog_Record *bmsTlm_logRecord; /* NULL: send one "none" frame */
static bool bmsTlm_infoDue;                        /* 0xAD after a 0x17 ACK */
static bool bmsTlm_cfgSending;                     /* 0xAE parts after a 0x18 ACK */
static bool bmsTlm_lowPower;                       /* service at BMS_TLM_LP_PERIOD_MS */
static bool bmsTlm_cfgStaged;                      /* send the staged copy, not the live one */
static uint8_t bmsTlm_cfgPart;

static void BmsTlm_StopLog(void)
{
    if (bmsTlm_logSending == true)
    {
        BmsFaultLog_Release();
    }

    bmsTlm_logSending = false;
    bmsTlm_logRecord = NULL;
}

static void BmsTlm_ResetStream(void)
{
    bmsTlm_txAttemptsLeft = 0u;
    bmsTlm_slot = 0u;
    bmsTlm_modelDue = false;
    bmsTlm_ntcDue = false;
    bmsTlm_faultMapDue = false;
    bmsTlm_healthCount = 0u;
    bmsTlm_infoDue = false;
    bmsTlm_cfgSending = false;
    BmsTlm_StopLog();
}

void BmsTelemetry_LinkTerminated(uint16_t handle, uint8_t reason)
{
    uintptr_t key = HwiP_disable();

    if (bmsTlm_commandOwner == handle)
    {
        bmsTlm_commandPending = false;
        bmsTlm_sendThr = false;
        bmsTlm_thrSecond = false;
    }

    HwiP_restore(key);
    GATTServApp_InitCharCfg(handle, bmsTlm_dataCfg);
    BmsTlm_ResetStream();
    bmsTlm_lastReason = reason;

    if (bmsTlm_disconnects < UINT16_MAX)
    {
        bmsTlm_disconnects++;
    }
}

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

static void BmsTlm_Put16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

/* Threshold fields in protocol order (see bms_telemetry.h). */
static uint16_t *BmsTlm_Field(BmsThresholds *t, uint8_t id)
{
    switch (id)
    {
        case 0u:
            return &t->covTripMv;
        case 1u:
            return &t->covClearMv;
        case 2u:
            return &t->cuvTripMv;
        case 3u:
            return &t->cuvClearMv;
        case 4u:
            return &t->covDelayMs;
        case 5u:
            return &t->cuvDelayMs;
        case 6u:
            return &t->fullChargeMv;
        case 7u:
            return (uint16_t *)&t->otTripDc;
        case 8u:
            return (uint16_t *)&t->otClearDc;
        case 9u:
            return (uint16_t *)&t->utTripDc;
        case 10u:
            return (uint16_t *)&t->utClearDc;
        case 11u:
            return &t->cellMap;
        default:
            return NULL;
    }
}

/* The frame is already zero-filled. Compact selected channels directly into it. */
static void BmsTlm_PackCells(const BmsAfe_Reading *r, uint8_t first, uint8_t count, uint8_t *out)
{
    uint8_t cell = 0u;

    for (uint8_t channel = 0u; channel < BMS_AFE_CHANNELS; channel++)
    {
        if ((r->cellMap & (1u << channel)) == 0u)
        {
            continue;
        }

        if (cell >= first && cell < first + count && r->channelMv[channel] > 0)
        {
            BmsTlm_Put16(&out[2u * (cell - first)], (uint16_t)r->channelMv[channel]);
        }

        cell++;
    }
}

/*============================================================================*/
/*                                 FRAMES                                     */
/*============================================================================*/

static void BmsTlm_BuildReading(uint8_t type, const BmsAfe_Reading *r, uint8_t *out)
{
    uint32_t uptimeS;

    switch (type)
    {
        case BMS_TLM_FRAME_CELLS_A:
            BmsTlm_PackCells(r, 0u, 8u, &out[2]);
            BmsTlm_Put16(&out[18], (uint16_t)((r->stackMv / 10u > 65535u) ? 65535u : r->stackMv / 10u));
            break;

        case BMS_TLM_FRAME_CELLS_B:
            BmsTlm_PackCells(r, 8u, 6u, &out[2]);
            BmsTlm_Put16(&out[14], (uint16_t)r->dieTempDc);
            BmsTlm_Put16(&out[16], r->batteryStatus);
            BmsTlm_Put16(&out[18], r->alarmStatus);
            break;

        case BMS_TLM_FRAME_STATUS:
        default:
            uptimeS = BmsCore_UptimeSeconds();
            out[2] = r->safety[1]; /* Safety Status A */
            out[3] = r->safety[3]; /* Safety Status B */
            out[4] = r->safety[5]; /* Safety Status C */
            out[5] = r->state;
            out[6] = r->lastError;
            out[7] = r->configFlags;
            BmsTlm_Put16(&out[8], r->appliedCrc);
            BmsTlm_Put16(&out[10], bmsTlm_storedCrc);
            out[12] = (uint8_t)bmsTlm_source;
            out[13] = r->busRecoveries;
            BmsTlm_Put16(&out[14], (uint16_t)((r->readsFailed > 65535u) ? 65535u : r->readsFailed));
            BmsTlm_Put16(&out[16], (uint16_t)uptimeS);
            BmsTlm_Put16(&out[18], (uint16_t)(uptimeS >> 16));
            break;
    }
}

/* Independent of AFE completion. The simulated current is diagnostic only. */
static void BmsTlm_Put32(uint8_t *out, uint32_t value)
{
    BmsTlm_Put16(out, (uint16_t)value);
    BmsTlm_Put16(out + 2, (uint16_t)(value >> 16));
}

static void BmsTlm_BuildMemory(void)
{
    TaskStatus_t task;
    vTaskGetInfo(NULL, &task, pdTRUE, eRunning);
    bmsTlm_dataValue[0] = BMS_TLM_FRAME_MEMORY;
    bmsTlm_dataValue[1] = bmsTlm_setSeq;
    BmsTlm_Put32(&bmsTlm_dataValue[2], xPortGetFreeHeapSize());
    BmsTlm_Put32(&bmsTlm_dataValue[6], xPortGetMinimumEverFreeHeapSize());
    BmsTlm_Put16(&bmsTlm_dataValue[10], (uint16_t)(task.usStackHighWaterMark * sizeof(StackType_t)));
    BmsTlm_Put16(&bmsTlm_dataValue[12], bmsTlm_disconnects);
    bmsTlm_dataValue[14] = bmsTlm_lastReason;
    bmsTlm_dataValue[15] = BmsUsage_StorageStatus();
    BmsTlm_Put32(&bmsTlm_dataValue[16], PMCTLGetResetReason());
}

static void BmsTlm_BuildHealth(uint32_t cycles)
{
    uint32_t ms = BmsCore_UptimeMs();

    bmsTlm_dataValue[0] = BMS_TLM_FRAME_HEALTH;
    bmsTlm_dataValue[1] = bmsTlm_setSeq;
    BmsTlm_Put32(&bmsTlm_dataValue[16], bmsTlm_notifyFails);
    BmsTlm_Put32(&bmsTlm_dataValue[2], ms);
    BmsTlm_Put32(&bmsTlm_dataValue[6], cycles);
    BmsTlm_Put32(&bmsTlm_dataValue[10], BmsCore_PeakSwiUs());
    BmsTlm_Put16(&bmsTlm_dataValue[14], (uint16_t)((RTCGet32BitTime8Us() / 12500u) % 1000u));
}

static void BmsTlm_BuildThresholds(uint8_t type, uint8_t *out)
{
    uint8_t first = (type == BMS_TLM_FRAME_THR_A) ? 0u : 9u;
    uint8_t last = (type == BMS_TLM_FRAME_THR_A) ? 9u : BMS_TLM_FIELDS;
    uint8_t id;

    for (id = first; id < last; id++)
    {
        BmsTlm_Put16(&out[2u + 2u * (id - first)], *BmsTlm_Field(&bmsTlm_thresholds, id));
    }
}

/* Request the actual 20-byte payload. The SDK's general-purpose
 * ProcessCharCfg helper requests GATT_MAX_MTU for each notification. */
static void BmsTlm_Notify(void)
{
    attHandleValueNoti_t packet = {0};
    uint16_t handle = bmsTlm_cfgEntry.connHandle;
    uint16_t allocated = 0u;
    bStatus_t status = bleNoResources;
    packet.pValue = GATT_bm_alloc(handle, ATT_HANDLE_VALUE_NOTI, BMS_TLM_FRAME_LEN, &allocated);

    if (packet.pValue != NULL && allocated >= BMS_TLM_FRAME_LEN)
    {
        packet.len = BMS_TLM_FRAME_LEN;
        packet.handle = bmsTlm_attrTbl[BMS_TLM_DATA_VALUE_INDEX].handle;
        memcpy(packet.pValue, bmsTlm_dataValue, packet.len);
        status = GATT_Notification(handle, &packet, FALSE);
    }

    if (status != SUCCESS)
    {
        if (packet.pValue != NULL)
        {
            GATT_bm_free((gattMsg_t *)&packet, ATT_HANDLE_VALUE_NOTI);
        }

        bmsTlm_txAttemptsLeft--;
        bmsTlm_notifyFails++;
        bmsTlm_faults |= 0x44u;
    }
    else
    {
        bmsTlm_txAttemptsLeft = 0u;
        bmsTlm_faults &= (uint8_t)~4u;
    }
}

/*============================================================================*/
/*                                COMMANDS                                    */
/*============================================================================*/

/* Validate, store, then hand to the AFE engine (applied and read back there). */
static uint8_t BmsTlm_Apply(const BmsThresholds *candidate)
{
    if (BmsThresholds_Valid(candidate) == false)
    {
        return BMS_TLM_ERR_RANGE;
    }

    if (BmsThresholds_Save(candidate) == false)
    {
        return BMS_TLM_ERR_NVM;
    }

    bmsTlm_thresholds = *candidate;
    bmsTlm_storedCrc = BmsThresholds_Crc(candidate);
    bmsTlm_source = BMS_THRESHOLDS_FROM_NVM;
    BmsAfe_RequestConfig(candidate);

    return BMS_TLM_OK;
}

/* Expected length of a command from its first bytes; 0 = not acceptable. */
static uint16_t BmsTlm_CommandLength(const uint8_t *cmd, uint16_t len)
{
    if (len == 0u)
    {
        return 0u;
    }

    if (cmd[0] == BMS_TLM_SYNC_TIME)
    {
        return BMS_TLM_SYNC_LEN;
    }

    if (cmd[0] == BMS_TLM_CMD_CFG_WRITE)
    {
        return ((len >= 4u) && (cmd[3] <= BMS_CFG_WRITE_MAX)) ? (uint16_t)(4u + cmd[3]) : 0u;
    }

    return BMS_TLM_CMD_LEN;
}

/* The configured name to the GAP name attribute and the scan response. */
static void BmsTlm_ApplyName(void)
{
    const char *name = BmsConfig_Live()->deviceName;
    size_t length = strlen(name);

    if ((length == 0u) || (length >= GAP_DEVICE_NAME_LEN))
    {
        return;
    }

    (void)memset(attDeviceName, 0, GAP_DEVICE_NAME_LEN);
    (void)memcpy(attDeviceName, name, length);
    (void)GGS_SetParameter(GGS_DEVICE_NAME_ATT, GAP_DEVICE_NAME_LEN, attDeviceName);
    BmsAdv_SetName(name);
}

static uint8_t BmsTlm_Command(const uint8_t *cmd, uint16_t len)
{
    BmsThresholds candidate;
    uint16_t *field;

    if (cmd[0] == BMS_TLM_SYNC_TIME && len == BMS_TLM_SYNC_LEN)
    {
        uint64_t value = 0;

        for (unsigned i = 0; i < 8u; ++i)
        {
            value |= (uint64_t)cmd[1u + i] << (8u * i);
        }

        return BmsUsage_SetEpoch(value) ? BMS_TLM_OK : BMS_TLM_ERR_RANGE;
    }

    if (cmd[0] == BMS_TLM_CMD_CFG_WRITE)
    {
        /* 0x19 field index len data[len] (see bms_config.h for the field ids). */
        if ((len < 4u) || (len != (uint16_t)(4u + cmd[3])))
        {
            return BMS_TLM_ERR_LENGTH;
        }

        return (uint8_t)BmsConfig_Write(cmd[1], cmd[2], &cmd[4], cmd[3], BmsCore_UptimeMs());
    }

    if (len != BMS_TLM_CMD_LEN)
    {
        return BMS_TLM_ERR_LENGTH;
    }

    switch (cmd[0])
    {
        case BMS_TLM_READ_TIME:
            return BMS_TLM_OK;
        case BMS_TLM_CMD_READ_THR:
            bmsTlm_sendThr = true;

            return BMS_TLM_OK;

        case BMS_TLM_CMD_SET_THR:
            candidate = bmsTlm_thresholds;
            field = BmsTlm_Field(&candidate, cmd[1]);

            if (field == NULL)
            {
                return BMS_TLM_ERR_ID;
            }

            *field = (uint16_t)((uint16_t)cmd[2] | ((uint16_t)cmd[3] << 8));
            return BmsTlm_Apply(&candidate);

        case BMS_TLM_CMD_DEFAULTS:
            BmsThresholds_Defaults(&candidate);

            return BmsTlm_Apply(&candidate);

        case BMS_TLM_CMD_FAULT_LOG:
            /* 0x16 age 0 0: age 0 newest .. depth-1, or 0xFF for the summary only. */
            if (((cmd[1] >= BMS_FAULT_LOG_DEPTH) && (cmd[1] != BMS_TLM_LOG_SUMMARY)) || (cmd[2] != 0u) ||
                (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            BmsTlm_StopLog();

            if (cmd[1] != BMS_TLM_LOG_SUMMARY)
            {
                bmsTlm_logAge = cmd[1];
                bmsTlm_logPart = 0u;
                bmsTlm_logRecord = BmsFaultLog_Read(cmd[1]);
                bmsTlm_logSending = true;
            }

            return BMS_TLM_OK;

        case BMS_TLM_CMD_CFG_READ:
            /* 0x18 w 0 0: w 0 live, 1 staged (live when nothing is staged), 0xFF summary only. */
            if (((cmd[1] > 1u) && (cmd[1] != BMS_TLM_CFG_SUMMARY)) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            bmsTlm_cfgSending = (cmd[1] != BMS_TLM_CFG_SUMMARY);
            bmsTlm_cfgStaged = (cmd[1] == 1u);
            bmsTlm_cfgPart = 0u;

            return BMS_TLM_OK;

        case BMS_TLM_CMD_CFG_COMMIT:
            /* 0x1A 1 0 0 submit (then hold SW1 3 s), 0x1A 0 0 0 discard. */
            if ((cmd[1] > 1u) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            if (cmd[1] == 0u)
            {
                BmsConfig_Discard();

                return BMS_TLM_OK;
            }

            return (uint8_t)BmsConfig_Submit(&bmsTlm_thresholds, BmsCore_UptimeMs());

        case BMS_TLM_CMD_INFO:
            /* Read only: 0x17 0 0 0. */
            if ((cmd[1] != 0u) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            bmsTlm_infoDue = true;

            return BMS_TLM_OK;

        case BMS_TLM_CMD_REG2:
            /* Exactly 0x15 0|1 0 0: anything else switches nothing. */
            if ((cmd[1] > 1u) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            BmsAfe_RequestReg2(cmd[1] == 1u);

            return BMS_TLM_OK;

        default:
            return BMS_TLM_ERR_COMMAND;
    }
}

/*============================================================================*/
/*                             GATT CALLBACKS                                 */
/*============================================================================*/

static bStatus_t BmsTlm_ReadAttr(uint16_t connHandle, gattAttribute_t *pAttr, uint8_t *pValue, uint16_t *pLen,
                                 uint16_t offset, uint16_t maxLen, uint8_t method)
{
    (void)connHandle;
    (void)method;

    if (offset > 0u)
    {
        return ATT_ERR_ATTR_NOT_LONG;
    }

    if ((pAttr->type.len == ATT_BT_UUID_SIZE) &&
        (BUILD_UINT16(pAttr->type.uuid[0], pAttr->type.uuid[1]) == BMS_TLM_DATA_UUID))
    {
        *pLen = (maxLen < BMS_TLM_FRAME_LEN) ? maxLen : BMS_TLM_FRAME_LEN;
        (void)memcpy(pValue, bmsTlm_dataValue, *pLen);

        return SUCCESS;
    }

    *pLen = 0u;
    return ATT_ERR_ATTR_NOT_FOUND;
}

static bStatus_t BmsTlm_WriteAttr(uint16_t connHandle, gattAttribute_t *pAttr, uint8_t *pValue, uint16_t len,
                                  uint16_t offset, uint8_t method)
{
    uint16_t uuid;

    (void)method;

    if (pAttr->type.len != ATT_BT_UUID_SIZE)
    {
        return ATT_ERR_INVALID_HANDLE;
    }

    uuid = BUILD_UINT16(pAttr->type.uuid[0], pAttr->type.uuid[1]);

    if (uuid == GATT_CLIENT_CHAR_CFG_UUID)
    {
        return GATTServApp_ProcessCCCWriteReq(connHandle, pAttr, pValue, len, offset, GATT_CLIENT_CFG_NOTIFY);
    }

    if (uuid == BMS_TLM_CMD_UUID)
    {
        if (offset != 0u)
        {
            return ATT_ERR_ATTR_NOT_LONG;
        }

        uintptr_t key;

        if ((len == 0u) || (len > BMS_TLM_CMD_MAX) || (len != BmsTlm_CommandLength(pValue, len)))
        {
            return ATT_ERR_INVALID_VALUE_SIZE;
        }

        key = HwiP_disable();

        if (bmsTlm_commandPending == true)
        {
            HwiP_restore(key);

            return ATT_ERR_INSUFFICIENT_RESOURCES;
        }

        memcpy(bmsTlm_cmdValue, pValue, len);
        bmsTlm_cmdLen = len;
        bmsTlm_commandOwner = connHandle;
        bmsTlm_commandPending = true;
        HwiP_restore(key);

        return SUCCESS;
    }

    return ATT_ERR_ATTR_NOT_FOUND;
}

static const gattServiceCBs_t bmsTlm_cbs = {BmsTlm_ReadAttr, BmsTlm_WriteAttr, NULL};

/*============================================================================*/
/*                                  TIMER                                     */
/*============================================================================*/

/* Every 333 ms, BLE task: task-only BMS work, then one frame. */
static void BmsTlm_Service(void)
{
    static BmsAfe_Reading reading;
    uint8_t type;

    if (BmsCore_IsRunning() == false)
    {
        /* Retry resource acquisition from the BLE task, even without an AFE reading. */
        (void)BmsCore_Start(&bmsTlm_thresholds);
    }

    BmsCore_ServiceFromTask();
    BmsUsage_Update(RTCGet48BitTime8Us());

    /* Low power (chart Sleep, no central): slow advertising and this service. */
    if (BmsCore_LowPower() != bmsTlm_lowPower)
    {
        bmsTlm_lowPower = BmsCore_LowPower();
        BmsAdv_SetSlow(bmsTlm_lowPower);
        BmsTlm_SetClockPeriod((bmsTlm_lowPower == true) ? BMS_TLM_LP_PERIOD_MS : BMS_TLM_PERIOD_MS);
    }

    /* Fault log: always, connected or not. Only between telemetry sets, so
     * refreshing the shared reading never splits a CELLS_A/B/STATUS set. */
    BmsFaultLog_Note(BmsAfe_TakeFaultEdges());

    if ((bmsTlm_slot == 0u) && (BmsFaultLog_Due(BmsCore_UptimeSeconds()) == true))
    {
        bool have = BmsCore_GetReading(&reading);
        (void)BmsFaultLog_Write((have == true) ? &reading : NULL, BmsUsage_Epoch(), BmsCore_UptimeSeconds(),
                                (uint8_t)(bmsTlm_faults | BmsAfe_FaultBits()));
    }

    /* Configuration: SW1 confirmation and expiry; the chart shows the request. */
    if (BmsConfig_Step(BmsCore_UptimeMs(), BmsCore_ButtonSeconds(), linkDB_NumActive() != 0u) == true)
    {
        BmsTlm_ApplyName();
    }

    BmsChart_SetConfigRequest(BmsConfig_Awaiting());

    /* SOC display (compiled out unless BMS_SOC_DISPLAY_UART). */
    BmsSocDisplay_Service(linkDB_NumActive() != 0u, BmsCore_UptimeMs());

    /* Advertising data: only with no central connected (then no telemetry
     * set is in progress, so the shared reading may be refreshed). */
    if ((linkDB_NumActive() == 0u) && (bmsTlm_slot == 0u))
    {
        bool have = BmsCore_GetReading(&reading);
        BmsAdv_Service((have == true) ? &reading : NULL, (uint8_t)(bmsTlm_faults | BmsAfe_FaultBits()), false,
                       BmsCore_UptimeMs());
    }

    if (BmsUsage_StorageStatus() != 0u)
    {
        bmsTlm_faults |= 0x88u;
    }
    else
    {
        bmsTlm_faults &= (uint8_t)~8u;
    }

    bool subscribed = bmsTlm_cfgEntry.connHandle != LINKDB_CONNHANDLE_INVALID &&
                      (bmsTlm_cfgEntry.value & GATT_CLIENT_CFG_NOTIFY) != 0u;
    if (!subscribed)
    {
        BmsTlm_ResetStream();

        if (!bmsTlm_commandPending)
        {
            return;
        }
    }
    else if (bmsTlm_txAttemptsLeft != 0u)
    {
        /* Retry the exact payload on a later tick, without reapplying a command. */
        BmsTlm_Notify();

        return;
    }

    bmsTlm_txAttemptsLeft = subscribed ? BMS_TLM_TX_ATTEMPTS : 0u;
    (void)memset(bmsTlm_dataValue, 0, sizeof(bmsTlm_dataValue));

    if (bmsTlm_commandPending == true)
    {
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_ACK;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        bmsTlm_dataValue[2] = bmsTlm_cmdValue[0];
        bmsTlm_dataValue[3] = BmsTlm_Command(bmsTlm_cmdValue, bmsTlm_cmdLen);

        if ((bmsTlm_cmdValue[0] == BMS_TLM_CMD_FAULT_LOG) && (bmsTlm_dataValue[3] == BMS_TLM_OK))
        {
            BmsFaultLog_Summary summary;
            BmsFaultLog_GetSummary(&summary);
            BmsTlm_Put32(&bmsTlm_dataValue[4], summary.lastSeq);
            bmsTlm_dataValue[8] = summary.stored;
            bmsTlm_dataValue[9] = (uint8_t)BMS_FAULT_LOG_DEPTH;
            BmsTlm_Put16(&bmsTlm_dataValue[10], summary.writeFailures);
            BmsTlm_Put16(&bmsTlm_dataValue[12], summary.mergedTotal);
            bmsTlm_dataValue[14] = summary.tokens;
            bmsTlm_dataValue[15] = summary.status;
            BmsTlm_Put32(&bmsTlm_dataValue[16], summary.pendingFaults);
        }
        else if (bmsTlm_cmdValue[0] == BMS_TLM_CMD_CFG_READ)
        {
            BmsConfig_Status cfg;
            BmsConfig_GetStatus(&cfg, BmsCore_UptimeMs());
            bmsTlm_dataValue[4] = cfg.state;
            bmsTlm_dataValue[5] = cfg.result;
            bmsTlm_dataValue[6] = cfg.source;
            bmsTlm_dataValue[7] = cfg.secondsLeft;
            BmsTlm_Put32(&bmsTlm_dataValue[8], cfg.sequence);
            BmsTlm_Put16(&bmsTlm_dataValue[12], cfg.crc);
            BmsTlm_Put16(&bmsTlm_dataValue[14], (uint16_t)sizeof(BmsConfig));
            bmsTlm_dataValue[16] = (uint8_t)BMS_TLM_CFG_PARTS;
            bmsTlm_dataValue[17] = (BmsConfig_Live()->password[0] != '\0') ? 1u : 0u;
            bmsTlm_dataValue[18] = (uint8_t)BMS_CFG_SHUNT_CAL_ENABLE;
            bmsTlm_dataValue[19] = (uint8_t)BMS_CFG_VERSION;
        }
        else if ((bmsTlm_cmdValue[0] == BMS_TLM_CMD_INFO) && (bmsTlm_dataValue[3] == BMS_TLM_OK))
        {
            /* From the last consistent telemetry snapshot (never refreshed
             * here, so a cells set in progress is not split). */
            bmsTlm_dataValue[4] = (uint8_t)BMS_FW_VERSION_MAJOR;
            bmsTlm_dataValue[5] = (uint8_t)BMS_FW_VERSION_MINOR;
            bmsTlm_dataValue[6] = (uint8_t)BMS_FW_VERSION_PATCH;
            bmsTlm_dataValue[7] = (uint8_t)BMS_TLM_PROTOCOL;
            BmsTlm_Put16(&bmsTlm_dataValue[8], reading.deviceNumber);
            BmsTlm_Put16(&bmsTlm_dataValue[10], bmsTlm_thresholds.cellMap);
            bmsTlm_dataValue[12] = reading.configFlags;
            bmsTlm_dataValue[13] = reading.reg12Config;
            BmsTlm_Put16(&bmsTlm_dataValue[14], reading.appliedCrc);
            BmsTlm_Put16(&bmsTlm_dataValue[16], bmsTlm_storedCrc);
            bmsTlm_dataValue[18] = (uint8_t)bmsTlm_source;
            bmsTlm_dataValue[19] = reading.state;
        }
        else if (bmsTlm_cmdValue[0] == BMS_TLM_SYNC_TIME || bmsTlm_cmdValue[0] == BMS_TLM_READ_TIME)
        {
            uint64_t value = BmsUsage_Epoch();
            BmsTlm_Put32(&bmsTlm_dataValue[4], (uint32_t)value);
            BmsTlm_Put32(&bmsTlm_dataValue[8], (uint32_t)(value >> 32));
        }

        bmsTlm_commandPending = false;
    }
    else if (bmsTlm_cfgSending == true)
    {
        /* 16 bytes of the record per frame; the password never leaves the board. */
        const uint8_t *record = (const uint8_t *)BmsConfig_View(bmsTlm_cfgStaged);
        uint16_t first = (uint16_t)(16u * bmsTlm_cfgPart);
        uint16_t i;

        bmsTlm_dataValue[0] = BMS_TLM_FRAME_CFG;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        bmsTlm_dataValue[2] = bmsTlm_cfgStaged ? 1u : 0u;
        bmsTlm_dataValue[3] = bmsTlm_cfgPart;

        for (i = 0u; (i < 16u) && ((first + i) < sizeof(BmsConfig)); i++)
        {
            bool secret = ((first + i) >= offsetof(BmsConfig, password)) &&
                          ((first + i) < (offsetof(BmsConfig, password) + BMS_CFG_PASSWORD_LEN));
            bmsTlm_dataValue[4u + i] = secret ? 0u : record[first + i];
        }

        bmsTlm_cfgPart++;
        bmsTlm_cfgSending = (bmsTlm_cfgPart < BMS_TLM_CFG_PARTS);
    }
    else if (bmsTlm_infoDue == true)
    {
        BmsAdv_Stats adv;
        bmsTlm_infoDue = false;
        BmsAdv_GetStats(&adv);
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_INFO;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        BmsTlm_Put16(&bmsTlm_dataValue[2], adv.published);
        BmsTlm_Put16(&bmsTlm_dataValue[4], adv.failures);
        BmsTlm_Put16(&bmsTlm_dataValue[6], adv.reenables);
        bmsTlm_dataValue[8] = adv.lastStatus;
        bmsTlm_dataValue[9] = adv.attached;
        bmsTlm_dataValue[10] = (uint8_t)BMS_ADV_FORMAT_VERSION;
        bmsTlm_dataValue[11] = (uint8_t)BMS_FAULT_LOG_DEPTH;
    }
    else if (bmsTlm_logSending == true)
    {
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_LOG;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        bmsTlm_dataValue[2] = bmsTlm_logAge;

        if (bmsTlm_logRecord == NULL)
        {
            bmsTlm_dataValue[3] = BMS_TLM_LOG_NONE;
            bmsTlm_logSending = false; /* nothing was held */
        }
        else
        {
            bmsTlm_dataValue[3] = bmsTlm_logPart;
            (void)memcpy(&bmsTlm_dataValue[4], (const uint8_t *)bmsTlm_logRecord + (16u * bmsTlm_logPart), 16u);
            bmsTlm_logPart++;

            if (bmsTlm_logPart >= BMS_TLM_LOG_PARTS)
            {
                BmsTlm_StopLog();
            }
        }
    }
    else if (bmsTlm_sendThr == true)
    {
        /* Both threshold frames, one per tick: A, then B. */
        type = (bmsTlm_thrSecond == true) ? BMS_TLM_FRAME_THR_B : BMS_TLM_FRAME_THR_A;
        bmsTlm_dataValue[0] = type;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        BmsTlm_BuildThresholds(type, bmsTlm_dataValue);

        bmsTlm_thrSecond = (bmsTlm_thrSecond == false);
        bmsTlm_sendThr = bmsTlm_thrSecond; /* done after THR_B */
    }
    else if (bmsTlm_faultMapDue)
    {
        bmsTlm_faultMapDue = false;
        bmsTlm_dataValue[0] = 0xABu;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        BmsTlm_Put32(&bmsTlm_dataValue[2], reading.activeAfeFaults);
        BmsTlm_Put32(&bmsTlm_dataValue[6], reading.latchedAfeFaults);
        BmsTlm_Put32(&bmsTlm_dataValue[10], reading.faultSampleCycle);
        bmsTlm_dataValue[14] = reading.reg2Outcome;
        bmsTlm_dataValue[15] = reading.reg2Live;
        bmsTlm_dataValue[16] = reading.reg12Config;
        bmsTlm_dataValue[17] = reading.reg12Sent;
        {
            BmsFaultLog_Summary summary;
            BmsFaultLog_GetSummary(&summary);
            BmsTlm_Put16(&bmsTlm_dataValue[18], (uint16_t)summary.lastSeq);
        }
    }
    else if (bmsTlm_ntcDue == true)
    {
        uint8_t pin;
        bmsTlm_ntcDue = false;
        bmsTlm_faultMapDue = true;
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_NTC;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;

        for (pin = 0; pin < 6u; pin++)
        {
            BmsTlm_Put16(&bmsTlm_dataValue[2u + 2u * pin], (uint16_t)reading.ntcDc[pin]);
        }

        bmsTlm_dataValue[15] = bmsTlm_faults | BmsAfe_FaultBits();
        bmsTlm_dataValue[14] = reading.ntcMeasured ? 0x3Du : 0u;
        BmsTlm_Put32(&bmsTlm_dataValue[16], reading.cycles);
    }
    else if (bmsTlm_modelDue == true)
    {
        bmsTlm_modelDue = false;
        bmsTlm_ntcDue = true;
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_MODEL;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        bmsTlm_dataValue[2] = reading.model.socPercent;
        bmsTlm_dataValue[3] = reading.model.estimatorState;
        bmsTlm_dataValue[4] = reading.model.batteryState;
        bmsTlm_dataValue[5] = reading.model.ready;
        BmsTlm_Put32(&bmsTlm_dataValue[6], reading.cycles);
        BmsTlm_Put32(&bmsTlm_dataValue[10], BmsCore_AlertEdges());
        BmsTlm_Put16(&bmsTlm_dataValue[14], BmsCore_ButtonSeconds());
        BmsTlm_Put32(&bmsTlm_dataValue[16], BmsUsage_Seconds());
    }
    else if (bmsTlm_healthCount >= 4u)
    {
        BmsTlm_BuildMemory();
        bmsTlm_modelDue = true;
        bmsTlm_healthCount = 0u;
    }
    else
    {
        if ((bmsTlm_slot == 3u) || ((bmsTlm_slot == 0u) && (BmsCore_GetReading(&reading) == false)))
        {
            BmsTlm_BuildHealth(reading.cycles);
            bmsTlm_healthCount++;
            bmsTlm_slot = 0u;
            BmsTlm_Notify();

            return;
        }

        type = (bmsTlm_slot == 0u) ? BMS_TLM_FRAME_CELLS_A
                                   : ((bmsTlm_slot == 1u) ? BMS_TLM_FRAME_CELLS_B : BMS_TLM_FRAME_STATUS);

        if (bmsTlm_slot == 0u)
        {
            bmsTlm_setSeq++;
        }

        bmsTlm_dataValue[0] = type;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        BmsTlm_BuildReading(type, &reading, bmsTlm_dataValue);
        bmsTlm_slot = (uint8_t)((bmsTlm_slot + 1u) % 4u);
    }

    if (subscribed)
    {
        BmsTlm_Notify();
    }
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

uint8_t BmsTelemetry_Start(const BmsThresholds *thresholds, BmsThresholds_Source source)
{
    bStatus_t status;

    if (thresholds == NULL)
    {
        return INVALIDPARAMETER;
    }

    BmsUsage_Start(RTCGet48BitTime8Us());
    BmsFaultLog_Init(BmsCore_UptimeSeconds());
    (void)BmsConfig_Load();
    BmsTlm_ApplyName();
    BmsSocDisplay_Start();
    bmsTlm_thresholds = *thresholds;
    bmsTlm_source = source;
    bmsTlm_storedCrc = BmsThresholds_Crc(thresholds);

    GATTServApp_InitCharCfg(LINKDB_CONNHANDLE_INVALID, bmsTlm_dataCfg);

    status = GATTServApp_RegisterService(bmsTlm_attrTbl, GATT_NUM_ATTRS(bmsTlm_attrTbl), GATT_MAX_ENCRYPT_KEY_SIZE,
                                         &bmsTlm_cbs);

    if (status != SUCCESS)
    {
        return status;
    }

    return BmsTlm_StartClock() ? SUCCESS : FAILURE;
}
