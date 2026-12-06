/**
 * @file  bms_telemetry.c
 * @brief BMS GATT service and compact telemetry (see bms_telemetry.h).
 *
 * The GATT write callback queues one command. The BLE application timer
 * processes it and owns all NVM writes. Readings come from the BMS
 * software interrupt through BmsCore_GetReading (a seqlocked copy).
 */
#include "bms_telemetry.h"
#include "5_Storage/bms_usage.h"

#include <stdbool.h>
#include <FreeRTOS.h> /* heap figures for frame 0xA8           */
#include <task.h>     /* BLE task stack high-water mark (0xA8) */
#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/pmctl.h)
#include DeviceFamily_constructPath(driverlib/rtc.h)
/* clang-format on */
#include <ti/drivers/dpl/HwiP.h> /* short critical sections with the GATT callback */
#include <ti/drivers/GPIO.h>
#include "ti_drivers_config.h"
#include <string.h>              /* memcpy, memset, strlen                         */

#include "ti/ble/stack_util/icall/app/icall.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h" /* GATT, GGS, linkDB through ICall */
#include "ti/ble/app_util/framework/bleapputil_api.h"  /* BLEAppUtil timer dispatch        */

#include "2_AFE_Layer/bms_core.h"            /* readings, uptime, button, low power  */
#include "5_Storage/bms_fault_log.h"       /* fault log (0x16 / 0xAC)              */
#include "bms_advertise.h"       /* advertising data and name            */
#include "1_Init/bms_version.h"         /* firmware / protocol version (0x17)   */
#include "6_SOC_Indicator/bms_soc_display.h"     /* SOC display and timed REG2 power */
#include "5_Storage/bms_config.h"          /* configuration record (0x18..0x1A)    */
#include "4_Models/bms/bms_models.h"          /* state chart config request input     */
#include "ti_ble_config.h"       /* attDeviceName (GAP name buffer)      */
#include "bms_telemetry_clock.h" /* the 333 ms BLE task timer            */
#include "bms_link_guard.h"      /* stalled-link recovery                */
#include "7_Recovery/bms_recovery.h"        /* watchdog, reset record, legitimate resets */

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

#define BMS_TLM_SERV_UUID (0xFFF0u) /* BMS service                      */
#define BMS_TLM_CMD_UUID  (0xFFF3u) /* commands, write                  */
#define BMS_TLM_DATA_UUID (0xFFF4u) /* frames, notify                   */

/* 20-byte frames: the default ATT MTU is 23, minus 3 bytes of notification
 * header = 20, so one frame is exactly one link-layer packet at 27-byte PDUs. */
#define BMS_TLM_FRAME_LEN    (20u)
#define BMS_TLM_CMD_LEN      (4u)    /* most commands: id + 3 bytes        */
#define BMS_TLM_SYNC_TIME    (0x13u) /* time sync: id + uint64 seconds    */
#define BMS_TLM_READ_TIME    (0x14u) /* read the clock                     */
#define BMS_TLM_SYNC_LEN     (9u)    /* 1 + 8                              */
#define BMS_TLM_CMD_MAX      (20u)   /* 0x19: 4 header bytes + up to 16 data bytes */
#define BMS_TLM_LP_PERIOD_MS (2000u) /* BLE task service in low power (no central) */
_Static_assert(BMS_TLM_FRAME_LEN <= 23u - 3u, "notification exceeds default ATT payload");
#define BMS_TLM_TX_ATTEMPTS (3u) /* a refused notification is retried on the next 2 ticks */
_Static_assert(MAX_NUM_BLE_CONNS == 1, "telemetry streams to a single central");

/* Frame types: byte 0 of every 20-byte notification (layouts in bms_telemetry.h). */
#define BMS_TLM_FRAME_CELLS_A (0xA1u) /* cells 1..8 + stack                  */
#define BMS_TLM_FRAME_CELLS_B (0xA2u) /* cells 9..14, die temp, status words */
#define BMS_TLM_FRAME_STATUS  (0xA3u) /* safety, engine, config, uptime      */
#define BMS_TLM_FRAME_THR_A   (0xA4u) /* threshold fields 0..8               */
#define BMS_TLM_FRAME_THR_B   (0xA5u) /* threshold fields 9..11              */
#define BMS_TLM_FRAME_NTC     (0xAAu) /* thermistors + peripheral faults     */
#define BMS_TLM_FRAME_MODEL   (0xA9u) /* SOC, chart, ALERT, SW1, usage       */
#define BMS_TLM_FRAME_MEMORY  (0xA8u) /* heap, stack, disconnects, reset     */
#define BMS_TLM_FRAME_HEALTH  (0xA7u) /* uptime, cycles, SWI peak, failures  */
#define BMS_TLM_FRAME_CELL_STATS (0xAFu) /* AFE max/min cell, delta V, cell sum */
#define BMS_TLM_FRAME_INPUTS     (0xB0u) /* model inputs: mean, SOC input, chart V/slope, step */
#define BMS_TLM_FRAME_MODEL_CYC  (0xB1u) /* MATLAB V003 cycle count, capacity sum, steps     */
#define BMS_TLM_FRAME_OTP        (0xB2u) /* regulator OTP provisioning report (provisioning images) */
#define BMS_TLM_SET_SLOTS        (6u)    /* CELLS_A, CELLS_B, STATUS, CELL_STATS, INPUTS, HEALTH */
#define BMS_TLM_FRAME_ACK     (0xA6u) /* answer to one command               */

/* Command ids: byte 0 written to 0xFFF3. */
#define BMS_TLM_CMD_READ_THR   (0x10u) /* read thresholds                    */
#define BMS_TLM_CMD_SET_THR    (0x11u) /* set one threshold field            */
#define BMS_TLM_CMD_DEFAULTS   (0x12u) /* thresholds to defaults             */
#define BMS_TLM_CMD_REG2       (0x15u) /* REG2 on/off                        */
#define BMS_TLM_CMD_FAULT_LOG  (0x16u) /* read a fault log record            */
#define BMS_TLM_CMD_INFO       (0x17u) /* configuration / version read       */
#define BMS_TLM_CMD_CFG_READ   (0x18u) /* read the configuration record      */
#define BMS_TLM_CMD_CFG_WRITE  (0x19u) /* write one configuration field      */
#define BMS_TLM_CMD_CFG_COMMIT (0x1Au) /* submit / discard the staged record */
#define BMS_TLM_FRAME_CFG      (0xAEu) /* configuration record part          */
/* 152-byte record in 16-byte frame payloads: 10 parts (the last half full). */
#define BMS_TLM_CFG_PARTS   ((sizeof(BmsConfig) + 15u) / 16u)
#define BMS_TLM_CFG_SUMMARY (0xFFu) /* 0x18 argument: summary only, no parts */
_Static_assert(BMS_TLM_CMD_MAX == 4u + BMS_CFG_WRITE_MAX, "config write fits one command");
#define BMS_TLM_FRAME_INFO  (0xADu) /* advertising counters after 0x17 */
#define BMS_TLM_FRAME_LOG   (0xACu) /* fault log record part             */
#define BMS_TLM_LOG_PARTS   (3u)    /* 48-byte record, 16 bytes per frame */
#define BMS_TLM_LOG_NONE    (0x80u) /* part byte: record missing or damaged */
#define BMS_TLM_LOG_SUMMARY (0xFFu) /* age: summary in the ACK only */
_Static_assert(sizeof(BmsFaultLog_Record) == BMS_TLM_LOG_PARTS * 16u, "log record frames");

/* ACK result codes (byte 3 of 0xA6); 6 and 7 come from bms_config. */
#define BMS_TLM_OK          (0u)
#define BMS_TLM_ERR_LENGTH  (1u)
#define BMS_TLM_ERR_ID      (2u)
#define BMS_TLM_ERR_RANGE   (3u)
#define BMS_TLM_ERR_NVM     (4u)
#define BMS_TLM_ERR_COMMAND (5u)

#define BMS_TLM_FIELDS (12u) /* threshold fields 0..11 */

/*============================================================================*/
/*                            GATT ATTRIBUTES                                 */
/*============================================================================*/

GATT_BT_UUID(bmsTlm_servUuid, BMS_TLM_SERV_UUID); /* 2-byte UUIDs (Bluetooth base UUID) */
GATT_BT_UUID(bmsTlm_cmdUuid, BMS_TLM_CMD_UUID);
GATT_BT_UUID(bmsTlm_dataUuid, BMS_TLM_DATA_UUID);

static const gattAttrType_t bmsTlm_service = {ATT_BT_UUID_SIZE, bmsTlm_servUuid};

static uint8 bmsTlm_cmdProps = GATT_PROP_WRITE; /* write with response              */
static uint8 bmsTlm_cmdValue[BMS_TLM_CMD_MAX];  /* the queued command, 20 bytes max  */
static uint16_t bmsTlm_cmdLen;                  /* its length                        */

static uint8 bmsTlm_dataProps = GATT_PROP_NOTIFY; /* notify only                       */
static uint8 bmsTlm_dataValue[BMS_TLM_FRAME_LEN]; /* the frame being sent, 20 bytes    */
static gattCharCfg_t bmsTlm_cfgEntry;             /* CCC for the one central           */
/* TI's CCC descriptor stores a pointer to the configuration table. */
static gattCharCfg_t *const bmsTlm_dataCfg = &bmsTlm_cfgEntry;

/* Index of the 0xFFF4 value attribute in the table (its handle is needed to notify). */
enum
{
    BMS_TLM_DATA_VALUE_INDEX = 4
};

/* Service declaration, command characteristic (declaration + value),
 * data characteristic (declaration + value + CCC). */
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

static BmsThresholds bmsTlm_thresholds;     /* thresholds as stored (and applied)          */
static BmsThresholds_Source bmsTlm_source;  /* where they came from                        */
static uint16_t bmsTlm_storedCrc;           /* their CRC (0xA3 [10..11])                   */
static uint8_t bmsTlm_slot;                 /* index in the regular telemetry rotation */
static uint8_t bmsTlm_setSeq;               /* set sequence, byte 1 of every frame         */
static bool bmsTlm_sendThr;                 /* THR_A/THR_B requested by 0x10               */
static bool bmsTlm_thrSecond;               /* THR_A sent, THR_B next */
static volatile bool bmsTlm_commandPending; /* a command waits (GATT callback -> timer)     */
static uint16_t bmsTlm_commandOwner;        /* connection that wrote it                    */
static uint32_t bmsTlm_notifyFails;         /* refused notifications (0xA7 [16..19])       */
static uint8_t bmsTlm_faults;               /* peripheral faults: low nibble active, high latched */
static uint16_t bmsTlm_disconnects;         /* links ended since boot (0xA8)               */
static uint8_t bmsTlm_lastReason;           /* last GAP termination reason (0xA8)          */
static uint8_t bmsTlm_healthCount = 3u;     /* send slow pages after the first HEALTH */
static bool bmsTlm_modelDue;                /* 0xA9 next                                   */
static bool bmsTlm_ntcDue;                  /* 0xAA next                                   */
static bool bmsTlm_faultMapDue;             /* 0xAB next                                   */
static bool bmsTlm_benchDue;
#if BMS_AFE_OTP_PROVISION
static bool bmsTlm_otpDue;                  /* 0xB2 next (after 0xB3), provisioning images  */
#endif
static bool bmsTlm_modelCycDue;             /* 0xB1 next (after 0xAB)                      */
static bool bmsTlm_liveStatusNext;          /* no AFE reading yet: live 0xA3 next, else 0xA7 */
static uint8_t bmsTlm_txAttemptsLeft;       /* retries left for the current frame          */
static uint8_t bmsTlm_logAge;               /* fault log record being sent (0 = newest)    */
static uint8_t bmsTlm_logPart;              /* next part to send */
static bool bmsTlm_logSending;
static const BmsFaultLog_Record *bmsTlm_logRecord; /* NULL: send one "none" frame */
static bool bmsTlm_infoDue;                        /* 0xAD after a 0x17 ACK */
static bool bmsTlm_cfgSending;                     /* 0xAE parts after a 0x18 ACK */
static bool bmsTlm_lowPower;                       /* service at BMS_TLM_LP_PERIOD_MS */
static bool bmsTlm_cfgStaged;                      /* send the staged copy, not the live one */
static uint8_t bmsTlm_cfgPart;                     /* next 0xAE part, 0..9 */
static BmsLinkGuard bmsTlm_guard;                  /* stalled-link recovery (bms_link_guard.h) */
static bool bmsTlm_wdtRunning;                     /* hardware watchdog armed (0xAD [19] bit 0) */

/* End a fault log read-out (sent, or link lost) and free the log's buffer. */
static void BmsTlm_StopLog(void)
{
    if (bmsTlm_logSending == true) /* a record is held by the log */
    {
        BmsFaultLog_Release();
    }

    bmsTlm_logSending = false;
    bmsTlm_logRecord = NULL;
}

/* No subscriber (or a new one): restart the rotation and drop queued multi-frame answers. */
static void BmsTlm_ResetStream(void)
{
    bmsTlm_txAttemptsLeft = 0u;
    bmsTlm_slot = 0u;
    bmsTlm_modelDue = false;
    bmsTlm_ntcDue = false;
    bmsTlm_faultMapDue = false;
    bmsTlm_benchDue = false;
    bmsTlm_modelCycDue = false;
#if BMS_AFE_OTP_PROVISION
    bmsTlm_otpDue = false;
#endif
    bmsTlm_healthCount = 3u;
    bmsTlm_infoDue = false;
    bmsTlm_cfgSending = false;
    BmsTlm_StopLog();
}

/* BLE task: the link ended. Drop its command, clear its CCC, count the disconnect. */
void BmsTelemetry_LinkTerminated(uint16_t handle, uint8_t reason)
{
    uintptr_t key = HwiP_disable(); /* the GATT write callback also touches these */

    if (bmsTlm_commandOwner == handle) /* the command came from this link: never answer a new one with it */
    {
        bmsTlm_commandPending = false;
        bmsTlm_sendThr = false;
        bmsTlm_thrSecond = false;
    }

    HwiP_restore(key);
    GATTServApp_InitCharCfg(handle, bmsTlm_dataCfg); /* notifications off for that link */
    BmsTlm_ResetStream();
    BmsLinkGuard_LinkEnded(&bmsTlm_guard); /* the next link is timed from its own start */
    bmsTlm_lastReason = reason;            /* 0xA8 [14] */

    if (bmsTlm_disconnects < UINT16_MAX) /* saturating */
    {
        bmsTlm_disconnects++;
    }
}

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

/* Little-endian 16-bit store into a frame. */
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
        case 7u: /* signed 0.1 degC fields travel as their 16-bit pattern */
            return (uint16_t *)&t->otTripDc;
        case 8u:
            return (uint16_t *)&t->otClearDc;
        case 9u:
            return (uint16_t *)&t->utTripDc;
        case 10u:
            return (uint16_t *)&t->utClearDc;
        case 11u:
            return &t->cellMap;
        default: /* unknown id */
            return NULL;
    }
}

/* The frame is already zero-filled. Compact selected channels directly into it. */
static void BmsTlm_PackCells(const BmsAfe_Reading *r, uint8_t first, uint8_t count, uint8_t *out)
{
    uint8_t cell = 0u; /* index among the used cells */

    for (uint8_t channel = 0u; channel < BMS_AFE_CHANNELS; channel++)
    {
        if ((r->cellMap & (1u << channel)) == 0u) /* channel not used on this pack */
        {
            continue;
        }

        /* Cells first..first+count-1 only (8 in CELLS_A, 6 in CELLS_B: 16 and 12 bytes);
         * a non-positive reading (open wire) stays 0. */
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

static void BmsTlm_Put32(uint8_t *out, uint32_t value); /* defined below */

/* Bytes 2..19 of a CELLS_A / CELLS_B / STATUS / CELL_STATS frame (bytes 0..1 set by the caller). */
static void BmsTlm_BuildReading(uint8_t type, const BmsAfe_Reading *r, uint8_t *out)
{
    uint32_t uptimeS; /* STATUS only */

    switch (type)
    {
        case BMS_TLM_FRAME_CELLS_A:
            BmsTlm_PackCells(r, 0u, 8u, &out[2]); /* [2..17] cells 1..8, mV: 8 x 2 = 16 bytes */
            /* [18..19] stack in 10 mV: 16 bits reach 655 V */
            BmsTlm_Put16(&out[18], (uint16_t)((r->stackMv / 10u > 65535u) ? 65535u : r->stackMv / 10u));
            break;

        case BMS_TLM_FRAME_CELLS_B:
            BmsTlm_PackCells(r, 8u, 6u, &out[2]);           /* [2..13] cells 9..14, mV: 6 x 2 = 12 bytes */
            BmsTlm_Put16(&out[14], (uint16_t)r->dieTempDc); /* [14..15] die temperature, 0.1 degC signed */
            
            BmsTlm_Put16(&out[16], r->batteryStatus);       /* [16..17] Battery Status (0x12)            */
            BmsTlm_Put16(&out[18], r->alarmStatus);         /* [18..19] Alarm Status (0x62)              */
            break;

        case BMS_TLM_FRAME_CELL_STATS:
        {
            /* The AFE's own DASTATUS5 figures (slow cycles: 1 s awake, 5 s low power). */
            int32_t delta = (int32_t)r->afeMaxCellMv - (int32_t)r->afeMinCellMv; /* max - min, mV */
            uint8_t flags = 0u;

            if (r->cellStatsCycle != 0u) /* read at least once this boot */
            {
                flags |= 0x01u;
            }

            if ((r->configFlags & BMS_AFE_CFG_VERIFIED) != 0u) /* Vcell Mode 0xCFFF on the AFE: 14 cells only */
            {
                flags |= 0x02u;
            }

            BmsTlm_Put16(&out[2], (uint16_t)r->afeMaxCellMv); /* [2..3] max cell, mV (signed)  */
            BmsTlm_Put16(&out[4], (uint16_t)r->afeMinCellMv); /* [4..5] min cell, mV (signed)  */
            /* [6..7] delta V = max - min, mV, 0..65535 */
            BmsTlm_Put16(&out[6], (uint16_t)((delta < 0) ? 0 : ((delta > 65535) ? 65535 : delta)));
            BmsTlm_Put32(&out[8], r->afeCellSumMv);    /* [8..11] AFE sum of cells, mV        */
            
            BmsTlm_Put32(&out[12], r->cellStatsCycle); /* [12..15] cycle of these, 0 = none  */
            out[16] = flags | 4u;                      /* bit2: valid-step counter present */
            
            BmsTlm_Put16(&out[17], (uint16_t)r->model.steps);
            out[19] = (uint8_t)(r->model.steps >> 16); /* low 24 bits of valid steps */
            break;
        }

        case BMS_TLM_FRAME_INPUTS:
            /* CC2340R53 uses little-endian IEEE binary32. Report the actual wrapper inputs. */
            memcpy(&out[2], &r->model.meanV, 4);
           
            memcpy(&out[6], &r->model.socInputV, 4);
            memcpy(&out[10], &r->model.chartSlope, 4);
           
            BmsTlm_Put16(&out[14], r->model.chartVoltage100uV);
            BmsTlm_Put16(&out[16], r->model.intervalTicks);
            out[18] = r->model.batteryState | (r->model.ready ? 0x40u : 0u) | (r->model.sampleValid ? 0x80u : 0u);
            out[19] = r->model.lastChargeExit;
            break;

        case BMS_TLM_FRAME_STATUS:
        default:
            uptimeS = BmsCore_UptimeSeconds();
            out[2] = r->safety[1];                    /* [2] Safety Status A                   */
            out[3] = r->safety[3];                    /* [3] Safety Status B                   */
            out[4] = r->safety[5];                    /* [4] Safety Status C                   */
            
            out[5] = r->state;                        /* [5] engine state (BmsAfe_State)       */
            out[6] = r->lastError;                    /* [6] last error (BmsAfe_Error)         */
            out[7] = r->configFlags;                  /* [7] bit0 applied, bit1 verified       */
            
            BmsTlm_Put16(&out[8], r->appliedCrc);     /* [8..9] thresholds CRC on the AFE      */
            BmsTlm_Put16(&out[10], bmsTlm_storedCrc); /* [10..11] thresholds CRC stored in NV  */
            out[12] = (uint8_t)bmsTlm_source;         /* [12] thresholds source                */
            out[13] = r->busRecoveries;               /* [13] I2C driver reopens (saturating)  */
            /* [14..15] failed transactions, saturating at 16 bits */
            
            BmsTlm_Put16(&out[14], (uint16_t)((r->readsFailed > 65535u) ? 65535u : r->readsFailed));
            BmsTlm_Put16(&out[16], (uint16_t)uptimeS);         /* [16..17] uptime s, low half  */
            BmsTlm_Put16(&out[18], (uint16_t)(uptimeS >> 16)); /* [18..19] uptime s, high half */
            break;
    }
}

/* Little-endian 32-bit store into a frame. */
static void BmsTlm_Put32(uint8_t *out, uint32_t value)
{
    BmsTlm_Put16(out, (uint16_t)value);
    BmsTlm_Put16(out + 2, (uint16_t)(value >> 16));
}

static void BmsTlm_BuildMemory(void)
{
    TaskStatus_t task;                                                     /* this (BLE) task's status   */
    vTaskGetInfo(NULL, &task, pdTRUE, eRunning);                           /* with its stack high-water mark */
    bmsTlm_dataValue[0] = BMS_TLM_FRAME_MEMORY;                            /* [0] 0xA8                   */
    bmsTlm_dataValue[1] = bmsTlm_setSeq;                                   /* [1] set sequence           */
    
    BmsTlm_Put32(&bmsTlm_dataValue[2], xPortGetFreeHeapSize());            /* [2..5] free heap, bytes        */
    BmsTlm_Put32(&bmsTlm_dataValue[6], xPortGetMinimumEverFreeHeapSize()); /* [6..9] lowest free heap ever   */
    /* [10..11] BLE task stack never used, bytes (words x 4) */
    BmsTlm_Put16(&bmsTlm_dataValue[10], (uint16_t)(task.usStackHighWaterMark * sizeof(StackType_t)));
    BmsTlm_Put16(&bmsTlm_dataValue[12], bmsTlm_disconnects);    /* [12..13] disconnects since boot   */
    
    bmsTlm_dataValue[14] = bmsTlm_lastReason;                   /* [14] last GAP reason              */
    bmsTlm_dataValue[15] = BmsUsage_StorageStatus();            /* [15] usage storage status         */
    BmsTlm_Put32(&bmsTlm_dataValue[16], PMCTLGetResetReason()); /* [16..19] PMCTL reset reason, raw  */
}

/* 0xA7: sent even before the first AFE reading (the board is alive). */
static void BmsTlm_BuildHealth(const BmsAfe_Reading *r) /* r NULL: no AFE reading yet */
{
    static const int32_t unitTenthMa[4] = {1, 10, 100, 1000}; /* cc2Unit 1..4: 0.1, 1, 10, 100 mA */
    uint32_t ms = BmsCore_UptimeMs();
    uint32_t cycles = (r != NULL) ? r->cycles : 0u;
    int32_t current10 = INT16_MIN; /* 0x8000: not measured */

    if ((r != NULL) && (r->cc2Unit >= 1u) && (r->cc2Unit <= 4u))
    {
        current10 = ((int32_t)r->cc2Raw * unitTenthMa[r->cc2Unit - 1u]) / 100; /* 10 mA units */
        current10 = (current10 > INT16_MAX) ? INT16_MAX : ((current10 < (INT16_MIN + 1)) ? (INT16_MIN + 1) : current10);
    }

    bmsTlm_dataValue[0] = BMS_TLM_FRAME_HEALTH;               /* [0] 0xA7                              */
    bmsTlm_dataValue[1] = bmsTlm_setSeq;                      /* [1] set sequence                      */
    BmsTlm_Put32(&bmsTlm_dataValue[16], bmsTlm_notifyFails);  /* [16..19] refused notifications        */
    BmsTlm_Put32(&bmsTlm_dataValue[2], ms);                   /* [2..5] uptime ms                      */
    BmsTlm_Put32(&bmsTlm_dataValue[6], cycles);               /* [6..9] completed AFE cycles           */
    BmsTlm_Put32(&bmsTlm_dataValue[10], BmsCore_PeakSwiUs()); /* [10..13] longest SWI pass, us         */
    /* [14..15] pack current (CC2), signed 10 mA, + charging; 0x8000 = not measured.
     * In every regular set (~2 s), unlike 0xB3 on the slow pages. */
    BmsTlm_Put16(&bmsTlm_dataValue[14], (uint16_t)(int16_t)current10);
}

/* 0xA4: fields 0..8 at [2..19] (9 x 2 = 18 bytes, the frame is full);
 * 0xA5: fields 9..11 at [2..7]. */
static void BmsTlm_BuildThresholds(uint8_t type, uint8_t *out)
{
    uint8_t first = (type == BMS_TLM_FRAME_THR_A) ? 0u : 9u;            /* first field id in this frame */
    uint8_t last = (type == BMS_TLM_FRAME_THR_A) ? 9u : BMS_TLM_FIELDS; /* one past the last            */
    uint8_t id;

    for (id = first; id < last; id++) /* 2 bytes each, little endian */
    {
        BmsTlm_Put16(&out[2u + 2u * (id - first)], *BmsTlm_Field(&bmsTlm_thresholds, id));
    }
}

/* Request the actual 20-byte payload. The SDK's general-purpose
 * ProcessCharCfg helper requests GATT_MAX_MTU for each notification. */
static void BmsTlm_Notify(void)
{
    attHandleValueNoti_t packet = {0};            /* the notification                  */
    uint16_t handle = bmsTlm_cfgEntry.connHandle; /* the subscribed connection         */
    uint16_t allocated = 0u;                      /* bytes the stack gave us           */
    bStatus_t status = bleNoResources;            /* failed unless sent                */
    packet.pValue = GATT_bm_alloc(handle, ATT_HANDLE_VALUE_NOTI, BMS_TLM_FRAME_LEN, &allocated); /* 20 bytes */

    if (packet.pValue != NULL && allocated >= BMS_TLM_FRAME_LEN) /* buffer large enough for the frame */
    {
        packet.len = BMS_TLM_FRAME_LEN;
        packet.handle = bmsTlm_attrTbl[BMS_TLM_DATA_VALUE_INDEX].handle; /* 0xFFF4 value */
        memcpy(packet.pValue, bmsTlm_dataValue, packet.len);
        status = GATT_Notification(handle, &packet, FALSE); /* the stack owns the buffer on SUCCESS */
    }

    if (status != SUCCESS) /* not sent: retried on the next ticks */
    {
        if (packet.pValue != NULL) /* still ours: give it back */
        {
            GATT_bm_free((gattMsg_t *)&packet, ATT_HANDLE_VALUE_NOTI);
        }

        bmsTlm_txAttemptsLeft--;
        bmsTlm_notifyFails++;
        bmsTlm_faults |= 0x44u; /* bit 2 active and bit 6 latched: BLE notify error */
    }
    else
    {
        BmsLinkGuard_Accepted(&bmsTlm_guard, BmsRecovery_NowMs()); /* the link drains */
        bmsTlm_txAttemptsLeft = 0u;                                /* done with this frame */
        bmsTlm_faults &= (uint8_t)~4u;                             /* active bit off, latched bit stays */
    }
}

/*============================================================================*/
/*                                COMMANDS                                    */
/*============================================================================*/

/* Validate, store, then hand to the AFE engine (applied and read back there). */
static uint8_t BmsTlm_Apply(const BmsThresholds *candidate)
{
    if (BmsThresholds_Valid(candidate) == false) /* whole set checked, not just the changed field */
    {
        return BMS_TLM_ERR_RANGE;
    }

    if (BmsThresholds_Save(candidate) == false) /* stored before it is applied */
    {
        return BMS_TLM_ERR_NVM;
    }

    bmsTlm_thresholds = *candidate;
    bmsTlm_storedCrc = BmsThresholds_Crc(candidate);
    bmsTlm_source = BMS_THRESHOLDS_FROM_NVM;
    BmsAfe_RequestConfig(candidate); /* written in CONFIG_UPDATE and read back by the engine */

    return BMS_TLM_OK;
}

/* Expected length of a command from its first bytes; 0 = not acceptable. */
static uint16_t BmsTlm_CommandLength(const uint8_t *cmd, uint16_t len)
{
    if (len == 0u) /* empty write */
    {
        return 0u;
    }

    if (cmd[0] == BMS_TLM_SYNC_TIME) /* 1 + 8 bytes of Unix seconds */
    {
        return BMS_TLM_SYNC_LEN;
    }

    if (cmd[0] == BMS_TLM_CMD_CFG_WRITE) /* 4 header bytes + cmd[3] data bytes (at most 16) */
    {
        return ((len >= 4u) && (cmd[3] <= BMS_CFG_WRITE_MAX)) ? (uint16_t)(4u + cmd[3]) : 0u;
    }

    return BMS_TLM_CMD_LEN; /* every other command is 4 bytes */
}

/* The configured name to the GAP name attribute and the scan response. */
static void BmsTlm_ApplyName(void)
{
    const char *name = BmsConfig_Live()->deviceName; /* validated: printable, "Vouwl" prefix */
    size_t length = strlen(name);                    /* 5..20 characters                    */

    if ((length == 0u) || (length >= GAP_DEVICE_NAME_LEN)) /* must fit TI's 31-byte name buffer */
    {
        return;
    }

    (void)memset(attDeviceName, 0, GAP_DEVICE_NAME_LEN); /* SysConfig's GAP name buffer, zero padded */
    (void)memcpy(attDeviceName, name, length);
    (void)GGS_SetParameter(GGS_DEVICE_NAME_ATT, GAP_DEVICE_NAME_LEN, attDeviceName); /* GAP Device Name */
    BmsAdv_SetName(name);                                                            /* scan response  */
}

static uint8_t BmsTlm_Command(const uint8_t *cmd, uint16_t len)
{
    BmsThresholds candidate; /* the thresholds with the requested change */
    uint16_t *field;         /* the field changed                       */

    if (cmd[0] == BMS_TLM_SYNC_TIME && len == BMS_TLM_SYNC_LEN) /* 0x13 + uint64 LE seconds */
    {
        uint64_t value = 0;

        for (unsigned i = 0; i < 8u; ++i) /* bytes 1..8, little endian */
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

    if (len != BMS_TLM_CMD_LEN) /* all remaining commands are exactly 4 bytes */
    {
        return BMS_TLM_ERR_LENGTH;
    }

    switch (cmd[0])
    {
        case BMS_TLM_READ_TIME: /* the clock goes out in the ACK */
            return BMS_TLM_OK;
        case BMS_TLM_CMD_READ_THR: /* 0xA4 and 0xA5 follow the ACK */
            bmsTlm_sendThr = true;

            return BMS_TLM_OK;

        case BMS_TLM_CMD_SET_THR: /* 0x11 id lo hi */
            candidate = bmsTlm_thresholds;
            field = BmsTlm_Field(&candidate, cmd[1]);

            if (field == NULL) /* id above 11 */
            {
                return BMS_TLM_ERR_ID;
            }

            *field = (uint16_t)((uint16_t)cmd[2] | ((uint16_t)cmd[3] << 8)); /* little endian value */
            return BmsTlm_Apply(&candidate);

        case BMS_TLM_CMD_DEFAULTS: /* 0x12: defaults, stored and applied */
            BmsThresholds_Defaults(&candidate);

            return BmsTlm_Apply(&candidate);

        case BMS_TLM_CMD_FAULT_LOG:
            /* 0x16 age 0 0: age 0 newest .. depth-1, or 0xFF for the summary only. */
            if (((cmd[1] >= BMS_FAULT_LOG_DEPTH) && (cmd[1] != BMS_TLM_LOG_SUMMARY)) || (cmd[2] != 0u) ||
                (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            BmsTlm_StopLog(); /* a newer request replaces a read-out in progress */

            if (cmd[1] != BMS_TLM_LOG_SUMMARY) /* a record: three 0xAC frames follow the ACK */
            {
                bmsTlm_logAge = cmd[1];
                bmsTlm_logPart = 0u;
                bmsTlm_logRecord = BmsFaultLog_Read(cmd[1]); /* NULL: one "none" frame */
                bmsTlm_logSending = true;
            }

            return BMS_TLM_OK;

        case BMS_TLM_CMD_CFG_READ:
            /* 0x18 w 0 0: w 0 live, 1 staged (live when nothing is staged), 0xFF summary only. */
            if (((cmd[1] > 1u) && (cmd[1] != BMS_TLM_CFG_SUMMARY)) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            bmsTlm_cfgSending = (cmd[1] != BMS_TLM_CFG_SUMMARY); /* ten 0xAE parts follow the ACK */
            bmsTlm_cfgStaged = (cmd[1] == 1u);
            bmsTlm_cfgPart = 0u;

            return BMS_TLM_OK;

        case BMS_TLM_CMD_CFG_COMMIT:
            /* 0x1A 1 0 0 submit (then hold SW1 3 s), 0x1A 0 0 0 discard. */
            if ((cmd[1] > 1u) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            if (cmd[1] == 0u) /* discard */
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

            bmsTlm_infoDue = true; /* 0xAD follows the ACK */

            return BMS_TLM_OK;

        case 0x1Bu: /* DIO23 charge cut-off: 0x1B 1 High requests charging, 0 Low cuts off */
            if (cmd[1] > 1u || cmd[2] || cmd[3])
            {
                return BMS_TLM_ERR_RANGE;
            }
            BmsCore_RequestCharge(cmd[1] != 0u);
            return BMS_TLM_OK;

        case BMS_TLM_CMD_REG2:
            /* Exactly 0x15 0|1 0 0: anything else switches nothing. */
            if ((cmd[1] > 1u) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

#if BMS_SOC_DISPLAY_UART
            BmsSocDisplay_RequestPower(cmd[1] == 1u, BmsCore_UptimeMs());
#else
            BmsAfe_RequestReg2(cmd[1] == 1u);
#endif

            return BMS_TLM_OK;

        default: /* unknown command id */
            return BMS_TLM_ERR_COMMAND;
    }
}

/*============================================================================*/
/*                             GATT CALLBACKS                                 */
/*============================================================================*/

/* GATT read (BLE task): only 0xFFF4 is readable, returning the last frame. */
static bStatus_t BmsTlm_ReadAttr(uint16_t connHandle, gattAttribute_t *pAttr, uint8_t *pValue, uint16_t *pLen,
                                 uint16_t offset, uint16_t maxLen, uint8_t method)
{
    (void)connHandle; /* single connection */
    (void)method;

    if (offset > 0u) /* 20 bytes fit one read: no long reads */
    {
        return ATT_ERR_ATTR_NOT_LONG;
    }

    if ((pAttr->type.len == ATT_BT_UUID_SIZE) &&
        (BUILD_UINT16(pAttr->type.uuid[0], pAttr->type.uuid[1]) == BMS_TLM_DATA_UUID))
    {
        *pLen = (maxLen < BMS_TLM_FRAME_LEN) ? maxLen : BMS_TLM_FRAME_LEN; /* never more than the caller's buffer */
        (void)memcpy(pValue, bmsTlm_dataValue, *pLen);

        return SUCCESS;
    }

    *pLen = 0u;
    return ATT_ERR_ATTR_NOT_FOUND;
}

/* GATT write (BLE task): CCC changes, or one command queued for the timer to run. */
static bStatus_t BmsTlm_WriteAttr(uint16_t connHandle, gattAttribute_t *pAttr, uint8_t *pValue, uint16_t len,
                                  uint16_t offset, uint8_t method)
{
    uint16_t uuid; /* which attribute */

    (void)method;

    if (pAttr->type.len != ATT_BT_UUID_SIZE) /* only 16-bit UUIDs in this service */
    {
        return ATT_ERR_INVALID_HANDLE;
    }

    uuid = BUILD_UINT16(pAttr->type.uuid[0], pAttr->type.uuid[1]);

    if (uuid == GATT_CLIENT_CHAR_CFG_UUID) /* notifications on/off: TI's helper */
    {
        return GATTServApp_ProcessCCCWriteReq(connHandle, pAttr, pValue, len, offset, GATT_CLIENT_CFG_NOTIFY);
    }

    if (uuid == BMS_TLM_CMD_UUID) /* a command */
    {
        if (offset != 0u) /* no long (prepared) writes */
        {
            return ATT_ERR_ATTR_NOT_LONG;
        }

        uintptr_t key;

        /* Exact length per command: anything else is refused before it is queued. */
        if ((len == 0u) || (len > BMS_TLM_CMD_MAX) || (len != BmsTlm_CommandLength(pValue, len)))
        {
            return ATT_ERR_INVALID_VALUE_SIZE;
        }

        key = HwiP_disable();

        if (bmsTlm_commandPending == true) /* one at a time: the phone waits for the ACK */
        {
            HwiP_restore(key);

            return ATT_ERR_INSUFFICIENT_RESOURCES;
        }

        memcpy(bmsTlm_cmdValue, pValue, len); /* len <= 20 = sizeof(bmsTlm_cmdValue) */
        bmsTlm_cmdLen = len;
        bmsTlm_commandOwner = connHandle;
        bmsTlm_commandPending = true; /* run by the next timer pass */
        HwiP_restore(key);

        return SUCCESS;
    }

    return ATT_ERR_ATTR_NOT_FOUND; /* not ours */
}

static const gattServiceCBs_t bmsTlm_cbs = {BmsTlm_ReadAttr, BmsTlm_WriteAttr, NULL}; /* no authorization callback */

/*============================================================================*/
/*                                  TIMER                                     */
/*============================================================================*/

/* Every 333 ms, BLE task: task-only BMS work, then one frame. */
static void BmsTlm_ApplyStorage(void)
{
    const BmsConfig *cfg = BmsConfig_Live();
    BmsCore_SetStorage(cfg->autoStorageMinutes, cfg->storageMv, cfg->balMinCellMv);
}

static void BmsTlm_Service(void)
{
    static BmsAfe_Reading reading; /* one shared copy (static: kept off the 1 KB BLE stack) */
    uint8_t type;                  /* frame type being built                               */
    uint32_t nowMs;                /* RTC milliseconds, for the link guard                 */

    /* First: this pass ran, so the BLE task is alive (watchdog); a pending
     * legitimate reset goes once the AFE is out of CONFIG_UPDATE. */
    BmsRecovery_Service();

    if (BmsCore_IsRunning() == false) /* the BMS timer has not started yet */
    {
        /* Retry resource acquisition from the BLE task, even without an AFE reading. */
        (void)BmsCore_Start(&bmsTlm_thresholds);
    }

    BmsCore_ServiceFromTask();             /* reopen the I2C driver if the engine asks */
    BmsUsage_Update(RTCGet48BitTime8Us(), 
    BmsModels_TotalCycles()); /* usage seconds, Unix clock, hourly checkpoint */

    /* Low power (chart Sleep, no central): slow advertising and this service. */
    if (BmsCore_LowPower() != bmsTlm_lowPower) /* changed since the last pass */
    {
        bmsTlm_lowPower = BmsCore_LowPower();
        BmsAdv_SetSlow(bmsTlm_lowPower);
        BmsTlm_SetClockPeriod((bmsTlm_lowPower == true) ? BMS_TLM_LP_PERIOD_MS : BMS_TLM_PERIOD_MS);
    }

    /* Fault log: always, connected or not. Only between telemetry sets, so
     * refreshing the shared reading never splits a CELLS_A/B/STATUS set. */
    BmsFaultLog_Note(BmsAfe_TakeFaultEdges());

    if ((bmsTlm_slot == 0u) && (BmsFaultLog_Due(BmsCore_UptimeSeconds()) == true)) /* a record may be written now */
    {
        bool have = BmsCore_GetReading(&reading);
        (void)BmsFaultLog_Write((have == true) ? &reading : NULL, BmsUsage_Epoch(), BmsCore_UptimeSeconds(),
                                (uint8_t)(bmsTlm_faults | BmsAfe_FaultBits()));
    }

    /* Configuration: SW1 confirmation and expiry; the chart shows the request. */
    if (BmsConfig_Step(BmsCore_UptimeMs(), BmsCore_ButtonSeconds(), linkDB_NumActive() != 0u) == true)
    {
        BmsTlm_ApplyStorage();
        BmsTlm_ApplyName(); /* a confirmed change: the name may be new */
    }

    BmsChart_SetConfigRequest(BmsConfig_Awaiting());

    /* SOC display (compiled out unless BMS_SOC_DISPLAY_UART). */
    BmsSocDisplay_Service(linkDB_NumActive() != 0u);

    /* Advertising data: only with no central connected (then no telemetry
     * set is in progress, so the shared reading may be refreshed). */
    if ((linkDB_NumActive() == 0u) && (bmsTlm_slot == 0u))
    {
        bool have = BmsCore_GetReading(&reading);
        BmsAdv_Service((have == true) ? &reading : NULL, (uint8_t)(bmsTlm_faults | BmsAfe_FaultBits()), false,
                       BmsCore_UptimeMs());
    }

    if (BmsUsage_StorageStatus() != 0u) /* usage storage problem: bit 3 active, bit 7 latched */
    {
        bmsTlm_faults |= 0x88u;
    }
    else
    {
        bmsTlm_faults &= (uint8_t)~8u; /* active bit off, latched bit stays */
    }

    /* A central with notifications enabled on 0xFFF4. */
    bool subscribed = bmsTlm_cfgEntry.connHandle != LINKDB_CONNHANDLE_INVALID &&
                      (bmsTlm_cfgEntry.value & GATT_CLIENT_CFG_NOTIFY) != 0u;

    /* Stalled link (bms_link_guard.h): subscribed, yet nothing accepted for
     * 10 s. Terminate first; later requests end the link locally. */
    nowMs = BmsRecovery_NowMs();

    switch (BmsLinkGuard_Step(&bmsTlm_guard, subscribed, nowMs))
    {
        case BMS_LINK_ACT_TERMINATE: /* GAP_TerminateLinkReq, sent once the link drains */
            BmsLinkGuard_Result(&bmsTlm_guard, (uint8_t)BLEAppUtil_disconnect(bmsTlm_cfgEntry.connHandle));
            break;

        case BMS_LINK_ACT_DROP_LOCAL: /* no packet to the central: it times the link out itself */
            BmsLinkGuard_Result(&bmsTlm_guard, (uint8_t)HCI_EXT_DisconnectImmedCmd(bmsTlm_cfgEntry.connHandle));
            break;

        case BMS_LINK_ACT_NONE:
        default:
            break;
    }

    /* The stack would not end the link (terminate and two local disconnects
     * accepted or refused, still connected, nothing sent for 70 s): only a
     * reset brings BLE back (bms_recovery.h). */
    if (BmsRecovery_LinkWedged(linkDB_NumActive() != 0u, BmsLinkGuard_StaleMs(&bmsTlm_guard, nowMs),
                               bmsTlm_guard.tries) == true)
    {
        BmsRecovery_Request(BMS_RECOVERY_LINK_WEDGED,
                            (uint8_t)((bmsTlm_guard.requests > 255u) ? 255u : bmsTlm_guard.requests),
                            bmsTlm_guard.lastStatus);
    }

    if (!subscribed)
    {
        BmsTlm_ResetStream(); /* start the next subscriber at a clean set */

        if (!bmsTlm_commandPending) /* a command is still run (its ACK goes unsent) */
        {
            return;
        }
    }
    else if (bmsTlm_txAttemptsLeft != 0u) /* the last frame was refused: send it again first */
    {
        /* Retry the exact payload on a later tick, without reapplying a command. */
        BmsTlm_Notify();

        return;
    }

    bmsTlm_txAttemptsLeft = subscribed ? BMS_TLM_TX_ATTEMPTS : 0u; /* up to 3 tries for the new frame */
    (void)memset(bmsTlm_dataValue, 0, sizeof(bmsTlm_dataValue));   /* unused bytes always 0          */

    /* One frame per pass, by priority: ACK, configuration parts, info, log parts,
     * thresholds, then the rotation (fault map, NTC, model, memory, cells, health). */
    if (bmsTlm_commandPending == true)
    {
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_ACK;                              /* [0] 0xA6               */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;                                  /* [1] set sequence       */
        bmsTlm_dataValue[2] = bmsTlm_cmdValue[0];                             /* [2] command answered   */
        bmsTlm_dataValue[3] = BmsTlm_Command(bmsTlm_cmdValue, bmsTlm_cmdLen); /* [3] result (0 = ok)    */
        /* [4..19]: 16 bytes of command-specific answer below. */

        if ((bmsTlm_cmdValue[0] == BMS_TLM_CMD_FAULT_LOG) && (bmsTlm_dataValue[3] == BMS_TLM_OK))
        {
            BmsFaultLog_Summary summary;
            BmsFaultLog_GetSummary(&summary);
            BmsTlm_Put32(&bmsTlm_dataValue[4], summary.lastSeq);        /* [4..7] newest sequence      */
            bmsTlm_dataValue[8] = summary.stored;                       /* [8] valid records           */
            bmsTlm_dataValue[9] = (uint8_t)BMS_FAULT_LOG_DEPTH;         /* [9] slots (100)              */
            BmsTlm_Put16(&bmsTlm_dataValue[10], summary.writeFailures); /* [10..11] failed writes      */
            BmsTlm_Put16(&bmsTlm_dataValue[12], summary.mergedTotal);   /* [12..13] merged batches     */
            bmsTlm_dataValue[14] = summary.tokens;                      /* [14] writes allowed now     */
            bmsTlm_dataValue[15] = summary.status;                      /* [15] status bits            */
            BmsTlm_Put32(&bmsTlm_dataValue[16], summary.pendingFaults); /* [16..19] faults waiting     */
        }
        else if (bmsTlm_cmdValue[0] == BMS_TLM_CMD_CFG_READ)
        {
            BmsConfig_Status cfg;
            BmsConfig_GetStatus(&cfg, BmsCore_UptimeMs());
            bmsTlm_dataValue[4] = cfg.state;                                          /* [4] idle/editing/awaiting   */
            bmsTlm_dataValue[5] = cfg.result;                                         /* [5] last result             */
            bmsTlm_dataValue[6] = cfg.source;                                         /* [6] NVM / defaults          */
            
            bmsTlm_dataValue[7] = cfg.secondsLeft;                                    /* [7] to confirm with SW1     */
            BmsTlm_Put32(&bmsTlm_dataValue[8], cfg.sequence);                         /* [8..11] NV generation       */
            
            BmsTlm_Put16(&bmsTlm_dataValue[12], cfg.crc);                             /* [12..13] CRC of the record  */
            BmsTlm_Put16(&bmsTlm_dataValue[14], (uint16_t)sizeof(BmsConfig));         /* [14..15] 152               */
            bmsTlm_dataValue[16] = (uint8_t)BMS_TLM_CFG_PARTS;                        /* [16] 10 parts follow        */
            
            bmsTlm_dataValue[17] = (BmsConfig_Live()->password[0] != '\0') ? 1u : 0u; /* [17] password set */
            bmsTlm_dataValue[18] = (uint8_t)BMS_CFG_SHUNT_CAL_ENABLE;                 /* [18] shunt cal writable     */
            bmsTlm_dataValue[19] = (uint8_t)BMS_CFG_VERSION;                          /* [19] record version         */
        }
        else if ((bmsTlm_cmdValue[0] == BMS_TLM_CMD_INFO) && (bmsTlm_dataValue[3] == BMS_TLM_OK))
        {
            /* From the last consistent telemetry snapshot (never refreshed
             * here, so a cells set in progress is not split). */
            bmsTlm_dataValue[4] = (uint8_t)BMS_FW_VERSION_MAJOR;            /* [4] firmware major       */
            bmsTlm_dataValue[5] = (uint8_t)BMS_FW_VERSION_MINOR;            /* [5] minor                */
            bmsTlm_dataValue[6] = (uint8_t)BMS_FW_VERSION_PATCH;            /* [6] patch                */
            bmsTlm_dataValue[7] = (uint8_t)BMS_TLM_PROTOCOL;                /* [7] protocol version     */
           
            BmsTlm_Put16(&bmsTlm_dataValue[8], reading.deviceNumber);       /* [8..9] AFE device number */
            BmsTlm_Put16(&bmsTlm_dataValue[10], bmsTlm_thresholds.cellMap); /* [10..11] cell map        */
            
            bmsTlm_dataValue[12] = reading.configFlags;                     /* [12] applied / verified  */
            bmsTlm_dataValue[13] = reading.reg12Config;                     /* [13] REG12 Config        */
            
            BmsTlm_Put16(&bmsTlm_dataValue[14], reading.appliedCrc);        /* [14..15] CRC on the AFE  */
            BmsTlm_Put16(&bmsTlm_dataValue[16], bmsTlm_storedCrc);          /* [16..17] CRC stored      */
            
            bmsTlm_dataValue[18] = (uint8_t)bmsTlm_source;                  /* [18] thresholds source   */
            bmsTlm_dataValue[19] = reading.state;                           /* [19] engine state        */
        }
        else if (bmsTlm_cmdValue[0] == BMS_TLM_SYNC_TIME || bmsTlm_cmdValue[0] == BMS_TLM_READ_TIME)
        {
            uint64_t value = BmsUsage_Epoch();                           /* 0 = never synced          */
            BmsTlm_Put32(&bmsTlm_dataValue[4], (uint32_t)value);         /* [4..7] seconds, low half  */
            BmsTlm_Put32(&bmsTlm_dataValue[8], (uint32_t)(value >> 32)); /* [8..11] high half         */
        }

        bmsTlm_commandPending = false; /* the GATT callback may queue the next one */
    }
    else if (bmsTlm_cfgSending == true)
    {
        /* 16 bytes of the record per frame; the password never leaves the board. */
        const uint8_t *record = (const uint8_t *)BmsConfig_View(bmsTlm_cfgStaged); /* live or staged */
        uint16_t first = (uint16_t)(16u * bmsTlm_cfgPart);                         /* record offset  */
        uint16_t i;

        bmsTlm_dataValue[0] = BMS_TLM_FRAME_CFG;          /* [0] 0xAE                     */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;              /* [1] set sequence             */
        bmsTlm_dataValue[2] = bmsTlm_cfgStaged ? 1u : 0u; /* [2] 0 live, 1 staged         */
        bmsTlm_dataValue[3] = bmsTlm_cfgPart;             /* [3] part 0..9                */

        /* [4..19] record bytes first..first+15, stopping at byte 151 (part 9 has 8). */
        for (i = 0u; (i < 16u) && ((first + i) < sizeof(BmsConfig)); i++)
        {
            bool secret = ((first + i) >= offsetof(BmsConfig, password)) &&
                          ((first + i) < (offsetof(BmsConfig, password) + BMS_CFG_PASSWORD_LEN));
            bmsTlm_dataValue[4u + i] = secret ? 0u : record[first + i];
        }

        bmsTlm_cfgPart++;
        bmsTlm_cfgSending = (bmsTlm_cfgPart < BMS_TLM_CFG_PARTS); /* done after part 9 */
    }
    else if (bmsTlm_infoDue == true)
    {
        BmsAdv_Stats adv;
        bmsTlm_infoDue = false;
        BmsAdv_GetStats(&adv);
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_INFO;                   /* [0] 0xAD                          */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;                        /* [1] set sequence                  */
        BmsTlm_Put16(&bmsTlm_dataValue[2], adv.published);          /* [2..3] advertising loads accepted */
        BmsTlm_Put16(&bmsTlm_dataValue[4], adv.failures);           /* [4..5] refused                    */
        BmsTlm_Put16(&bmsTlm_dataValue[6], adv.reenables);          /* [6..7] re-enabled after a refusal */
        
        bmsTlm_dataValue[8] = adv.lastStatus;                       /* [8] last refusal status           */
        
        bmsTlm_dataValue[9] = adv.attached;                         /* [9] advertising set known         */
        
        bmsTlm_dataValue[10] = (uint8_t)BMS_ADV_FORMAT_VERSION;     /* [10] advertising format (2)       */
        
        bmsTlm_dataValue[11] = (uint8_t)BMS_FAULT_LOG_DEPTH;        /* [11] fault log slots (100)         */
        
        BmsTlm_Put16(&bmsTlm_dataValue[12], bmsTlm_guard.requests); /* [12..13] stalled-link drops       */
        bmsTlm_dataValue[14] = bmsTlm_guard.lastStatus;             /* [14] last drop status, 0xFF none  */
        {
            const BmsRecovery_Record *last = BmsRecovery_Last(); /* why the previous run reset itself */
            bmsTlm_dataValue[15] = last->source;                 /* [15] BMS_RECOVERY_*, 0 none       */
            bmsTlm_dataValue[16] = last->code;                   /* [16] detail                       */
            bmsTlm_dataValue[17] = last->sub;                    /* [17] detail                       */
            bmsTlm_dataValue[18] = last->uptimeMin;              /* [18] minutes it had run           */
            bmsTlm_dataValue[19] =
                (uint8_t)(0x80u | (bmsTlm_wdtRunning ? 1u : 0u)); /* [19] 0x80 fields present, bit0 watchdog */
        }
    }
    else if (bmsTlm_logSending == true)
    {
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_LOG; /* [0] 0xAC         */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;     /* [1] set sequence */
        bmsTlm_dataValue[2] = bmsTlm_logAge;     /* [2] age asked    */

        if (bmsTlm_logRecord == NULL) /* missing or damaged: one frame says so */
        {
            bmsTlm_dataValue[3] = BMS_TLM_LOG_NONE; /* [3] 0x80 */
            bmsTlm_logSending = false;              /* nothing was held */
        }
        else
        {
            bmsTlm_dataValue[3] = bmsTlm_logPart; /* [3] part 0..2 */
            /* [4..19] record bytes 16*part..+15: 3 x 16 = the 48-byte record exactly */
            (void)memcpy(&bmsTlm_dataValue[4], (const uint8_t *)bmsTlm_logRecord + (16u * bmsTlm_logPart), 16u);
            bmsTlm_logPart++;

            if (bmsTlm_logPart >= BMS_TLM_LOG_PARTS) /* all three sent: release the log's buffer */
            {
                BmsTlm_StopLog();
            }
        }
    }
    else if (bmsTlm_sendThr == true)
    {
        /* Both threshold frames, one per tick: A, then B. */
        type = (bmsTlm_thrSecond == true) ? BMS_TLM_FRAME_THR_B : BMS_TLM_FRAME_THR_A;
        bmsTlm_dataValue[0] = type;                     /* [0] 0xA4 or 0xA5 */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;            /* [1] set sequence */
        BmsTlm_BuildThresholds(type, bmsTlm_dataValue); /* [2..] fields      */

        bmsTlm_thrSecond = (bmsTlm_thrSecond == false);
        bmsTlm_sendThr = bmsTlm_thrSecond; /* done after THR_B */
    }
#if BMS_AFE_OTP_PROVISION
    else if (bmsTlm_otpDue == true) /* 0xB2: after 0xB3, provisioning images only */
    {
        BmsAfe_OtpReport otp;
        bmsTlm_otpDue = false;
        BmsAfe_GetOtpReport(&otp);
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_OTP;               /* [0] 0xB2                        */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;                   /* [1] set sequence                */
        bmsTlm_dataValue[2] = otp.mode;                        /* [2] 1 trial, 2 burn             */
        bmsTlm_dataValue[3] = otp.outcome;                     /* [3] BmsAfe_OtpOutcome           */
        BmsTlm_Put16(&bmsTlm_dataValue[4], otp.batteryStatus); /* [4..5] Battery Status as found  */
        bmsTlm_dataValue[6] = otp.reg0Before;                  /* [6] REG0 Config as found        */
        bmsTlm_dataValue[7] = otp.reg12Before;                 /* [7] REG12 Config as found       */
        bmsTlm_dataValue[8] = otp.reg0After;                   /* [8] read back after RAM write   */
        bmsTlm_dataValue[9] = otp.reg12After;                  /* [9]                             */
        (void)memcpy(&bmsTlm_dataValue[10], otp.check, 3u);    /* [10..12] OTP_WR_CHECK bytes     */
        (void)memcpy(&bmsTlm_dataValue[13], otp.write, 3u);    /* [13..15] OTP_WRITE bytes        */
        bmsTlm_dataValue[16] = (uint8_t)((otp.exitOk ? 1u : 0u) | (otp.liveSent ? 2u : 0u) |
                                         (otp.writeSent ? 4u : 0u)); /* [16] flags                 */
        bmsTlm_dataValue[17] = 0xCDu;                          /* [17] REG12 target               */
        bmsTlm_dataValue[18] = 0x01u;                          /* [18] REG0 target                */
        bmsTlm_dataValue[19] = BmsAfe_EngineState();           /* [19] AFE engine state now       */
    }
#endif
    else if (bmsTlm_benchDue)
    {
        bmsTlm_benchDue = false;
#if BMS_AFE_OTP_PROVISION
        bmsTlm_otpDue = true; /* 0xB2 next */
#endif
        bmsTlm_dataValue[0] = 0xB3u;
        bmsTlm_dataValue[1] = bmsTlm_setSeq;
        BmsTlm_Put32(&bmsTlm_dataValue[2], reading.model.socGained);
        BmsTlm_Put16(&bmsTlm_dataValue[6], (uint16_t)reading.cc2Raw);
        bmsTlm_dataValue[8] = reading.cc2Unit;
        bmsTlm_dataValue[9] = BmsCore_ChargeHigh();
    }
    else if (bmsTlm_modelCycDue == true) /* 0xB1: after 0xAB */
    {
        bmsTlm_benchDue = true;
        bmsTlm_modelCycDue = false;
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_MODEL_CYC;                        /* [0] 0xB1                     */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;                                  /* [1] set sequence             */
       
        (void)memcpy(&bmsTlm_dataValue[2], &reading.model.cycleCount, 4u);  /* [2..5] cycle count, binary32 */
        (void)memcpy(&bmsTlm_dataValue[6], &reading.model.capacitySum, 4u); /* [6..9] capacity sum, binary32 */
       
        BmsTlm_Put32(&bmsTlm_dataValue[10], reading.model.steps);            /* [10..13] valid model steps   */
       
        BmsTlm_Put32(&bmsTlm_dataValue[14], reading.cycles);                 /* [14..17] AFE cycle of these  */
        bmsTlm_dataValue[18] = reading.model.cycleChartState;                /* [18] cycle chart state       */
        bmsTlm_dataValue[19] = (uint8_t)(reading.model.sampleValid ? 1u : 0u); /* [19] bit0 last step valid */
    }
    else if (bmsTlm_faultMapDue) /* 0xAB: after 0xAA */
    {
        bmsTlm_faultMapDue = false;
        bmsTlm_modelCycDue = true; /* 0xB1 next */
        bmsTlm_dataValue[0] = 0xABu;                                   /* [0] 0xAB                   */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;                           /* [1] set sequence           */
        BmsTlm_Put32(&bmsTlm_dataValue[2], reading.activeAfeFaults);   /* [2..5] faults active       */
        BmsTlm_Put32(&bmsTlm_dataValue[6], reading.latchedAfeFaults);  /* [6..9] seen since boot     */
        BmsTlm_Put32(&bmsTlm_dataValue[10], reading.faultSampleCycle); /* [10..13] cycle of the map  */
        bmsTlm_dataValue[14] = reading.reg2Outcome;                    /* [14] last REG2 request     */
        bmsTlm_dataValue[15] = reading.reg2Live;                       /* [15] REG2 commanded state  */
        bmsTlm_dataValue[16] = reading.reg12Config;                    /* [16] REG12 Config read     */
        bmsTlm_dataValue[17] = reading.reg12Sent;                      /* [17] last REG12_CONTROL    */
        {
            BmsFaultLog_Summary summary;
            BmsFaultLog_GetSummary(&summary);
            BmsTlm_Put16(&bmsTlm_dataValue[18], (uint16_t)summary.lastSeq); /* [18..19] log sequence, low 16 */
        }
    }
    else if (bmsTlm_ntcDue == true) /* 0xAA: after 0xA9 */
    {
        uint8_t pin;
        bmsTlm_ntcDue = false;
        bmsTlm_faultMapDue = true;               /* 0xAB next */
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_NTC; /* [0] 0xAA  */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;     /* [1] set sequence */

        for (pin = 0; pin < 6u; pin++) /* [2..13] six pins x 2 bytes, 0.1 degC signed */
        {
            BmsTlm_Put16(&bmsTlm_dataValue[2u + 2u * pin], (uint16_t)reading.ntcDc[pin]);
        }

        bmsTlm_dataValue[15] =
            bmsTlm_faults | BmsAfe_FaultBits();                  /* [15] peripheral faults (low active, high latched) */
        bmsTlm_dataValue[14] = reading.ntcMeasured ? 0x3Du : 0u; /* [14] measured pins: all but TS2 */
        BmsTlm_Put32(&bmsTlm_dataValue[16], reading.cycles);     /* [16..19] cycle of the values    */
    }
    else if (bmsTlm_modelDue == true) /* 0xA9: after 0xA8 */
    {
        bmsTlm_modelDue = false;
        bmsTlm_ntcDue = true;                                         /* 0xAA next                  */
        bmsTlm_dataValue[0] = BMS_TLM_FRAME_MODEL;                    /* [0] 0xA9                   */
       
        bmsTlm_dataValue[1] = bmsTlm_setSeq;                          /* [1] set sequence           */
        bmsTlm_dataValue[2] = reading.model.socPercent;               /* [2] SOC %                  */
       
        bmsTlm_dataValue[3] = reading.model.estimatorState;           /* [3] estimator state        */
        bmsTlm_dataValue[4] = reading.model.batteryState;             /* [4] chart state            */
       
        bmsTlm_dataValue[5] = reading.model.ready;                    /* [5] 20 valid samples seen  */
       
        BmsTlm_Put32(&bmsTlm_dataValue[6], reading.cycles);           /* [6..9] sample cycle        */
      
        BmsTlm_Put32(&bmsTlm_dataValue[10], BmsCore_AlertEdges());    /* [10..13] ALERT edges       */
      
        BmsTlm_Put16(&bmsTlm_dataValue[14], BmsCore_ButtonSeconds()); /* [14..15] SW1 held, s       */
        BmsTlm_Put32(&bmsTlm_dataValue[16], BmsUsage_Seconds());      /* [16..19] usage seconds     */
    }
    else if (bmsTlm_healthCount >= 4u) /* every 4th HEALTH: 0xA8, then 0xA9, 0xAA, 0xAB */
    {
        BmsTlm_BuildMemory();
        bmsTlm_modelDue = true;
        bmsTlm_healthCount = 0u;
    }
    else /* regular cell and model snapshot followed by HEALTH */
    {
        /* No completed AFE cycle yet: HEALTH (the board is alive) and a STATUS
         * with the engine's live state and last error in turn, so the
         * dashboard shows why the AFE is not measuring (probe NACK, timeout,
         * device ID, recovery). Cells are not sent: there are none. */
        if ((bmsTlm_slot == 0u) && (BmsCore_GetReading(&reading) == false))
        {
            if (bmsTlm_liveStatusNext == true)
            {
                BmsAfe_LiveStatus(&reading);                /* the reading is otherwise all zero */
                bmsTlm_dataValue[0] = BMS_TLM_FRAME_STATUS; /* [0] 0xA3          */
                bmsTlm_dataValue[1] = bmsTlm_setSeq;        /* [1] no cell set uses it */
                BmsTlm_BuildReading(BMS_TLM_FRAME_STATUS, &reading, bmsTlm_dataValue);
            }
            else
            {
                BmsTlm_BuildHealth(NULL); /* no AFE reading yet: current not measured */
                bmsTlm_healthCount++;
            }

            bmsTlm_liveStatusNext = (bmsTlm_liveStatusNext == false);
            BmsTlm_Notify();

            return;
        }

        /* End each set with HEALTH. */
        if (bmsTlm_slot == (BMS_TLM_SET_SLOTS - 1u))
        {
            BmsTlm_BuildHealth(&reading);
            bmsTlm_healthCount++;
            bmsTlm_slot = 0u;
            BmsTlm_Notify();

            return;
        }

        switch (bmsTlm_slot) /* the frames of one set carry one sequence and one reading */
        {
            case 0u:
                type = BMS_TLM_FRAME_CELLS_A;
                break;
            case 1u:
                type = BMS_TLM_FRAME_CELLS_B;
                break;
            case 2u:
                type = BMS_TLM_FRAME_STATUS;
                break;
            case 3u:
                type = BMS_TLM_FRAME_CELL_STATS;
                break;
            default:
                type = BMS_TLM_FRAME_INPUTS;
                break;
        }

        if (bmsTlm_slot == 0u) /* a new set */
        {
            bmsTlm_setSeq++;
        }

        bmsTlm_dataValue[0] = type;                            /* [0] frame type   */
        bmsTlm_dataValue[1] = bmsTlm_setSeq;                   /* [1] set sequence */
        BmsTlm_BuildReading(type, &reading, bmsTlm_dataValue); /* [2..19]          */
        bmsTlm_slot = (uint8_t)((bmsTlm_slot + 1u) % BMS_TLM_SET_SLOTS);
    }

    if (subscribed) /* a command without a subscriber is still run, its ACK not sent */
    {
        BmsTlm_Notify();
    }
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

uint8_t BmsTelemetry_Start(const BmsThresholds *thresholds, BmsThresholds_Source source)
{
    bStatus_t status; /* GATT registration result */

    if (thresholds == NULL)
    {
        return INVALIDPARAMETER;
    }

    BmsUsage_Start(RTCGet48BitTime8Us());      /* usage counter from NV               */
    BmsModels_RestoreCycles(BmsUsage_SavedCycles());
    BmsFaultLog_Init(BmsCore_UptimeSeconds()); /* find the newest fault record        */
    (void)BmsConfig_Load();
    BmsTlm_ApplyStorage();                    /* configuration record (or defaults)  */
    
    BmsTlm_ApplyName();                        /* its name: GAP + scan response       */
    
    bmsTlm_thresholds = *thresholds;
    
    bmsTlm_source = source;
    
    bmsTlm_storedCrc = BmsThresholds_Crc(thresholds);
    BmsLinkGuard_Init(&bmsTlm_guard);

    GATTServApp_InitCharCfg(LINKDB_CONNHANDLE_INVALID, bmsTlm_dataCfg); /* notifications off */

    status = GATTServApp_RegisterService(bmsTlm_attrTbl, GATT_NUM_ATTRS(bmsTlm_attrTbl), GATT_MAX_ENCRYPT_KEY_SIZE,
                                         &bmsTlm_cbs);

    if (status != SUCCESS) /* service not registered: no telemetry, reported to the caller */
    {
        return status;
    }

    if (BmsTlm_StartClock() == false) /* the 333 ms BLE task timer */
    {
        return FAILURE;
    }

    /* Armed only once the service that feeds it is running. If it cannot be
     * opened the board runs without it (reported in 0xAD [19]). */
    bmsTlm_wdtRunning = BmsRecovery_StartWatchdog();

    return SUCCESS;
}
