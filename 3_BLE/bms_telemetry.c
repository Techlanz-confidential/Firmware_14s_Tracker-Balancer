/**
 * @file  bms_telemetry.c
 * @brief BMS GATT service and compact telemetry (see bms_telemetry.h).
 *
 * The GATT write callback queues one command. The BLE application timer
 * processes it and owns all NVM writes. Readings come from the BMS
 * software interrupt through BmsCore_GetReading (a seqlocked copy).
 *
 *   Commands (from the phone)                          Frames (to the phone)
 *
 *   GATT write to 0xFFF3                               BmsTelemetry_ServiceBle(), every 100 ms (BLE task)
 *        |                                                   |
 *   BmsTlm_WriteAttr() (BLE stack callback)            not connected: BmsAdv_Service() advertises, return
 *     length and id ok? else an ATT error                    |
 *        |                                             link stalled? BmsLinkGuard_Step(): disconnect, reset
 *   bmsTlm_cmdQueue[16]                                      |
 *        |                                             last frame refused? send it again, return
 *        |                                                   |
 *        |                                             BmsTlm_GetReading(): copy of the core's snapshot
 *        |                                                   |
 *        +-------------------------------------------> BmsTlm_BuildNextStreamFrame(), the first that applies:
 *                                                        1 a queued command: run it, answer 0xA6
 *                                                        2 what a command asked for: 0xA4 0xA5 0xB5 thresholds,
 *                                                          0xAC fault record, 0xAE configuration, 0xB6 OCV, 0xAD
 *                                                        3 the live set: 0xA1 0xA2 0xA3 0xAF 0xA7, and after
 *                                                          every fourth set the slow pages 0xA8 .. 0xB4
 *                                                            |
 *                                                      BmsTlm_Notify(): 20 bytes on 0xFFF4
 *
 *   Settings: a write is only staged. 0x1A 1 submits it, the state chart enters Configuration confirmation
 *   (SW1 for 3 s, or by itself), and BmsTelemetry_ServiceConfig() stores and applies it there.
 */
#include "bms_telemetry.h"
#include "5_Storage/bms_usage.h"

#include <stdbool.h>
#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/rtc.h)
/* clang-format on */
#include <ti/drivers/dpl/HwiP.h> /* short critical sections with the GATT callback */
#include <ti/drivers/GPIO.h>
#include "ti_drivers_config.h"
#include <string.h> /* memcpy, memset, strlen                         */

#include "ti/ble/stack_util/icall/app/icall.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h" /* GATT, GGS, linkDB through ICall */
#include "ti/ble/app_util/framework/bleapputil_api.h"  /* BLEAppUtil timer dispatch        */
#include "ti/ble/stack_util/health_toolkit/assert.h"   /* HAL_ASSERT_CAUSE_RF_DRIVER_ERROR */

#include "2_AFE_Layer/bms_core.h"           /* readings, uptime, button, low power  */
#include "5_Storage/bms_fault_log.h"        /* fault log (0x16 / 0xAC)              */
/* #include "5_Storage/bms_flight_log.h" */ /* flight logs disabled and commented out */
#include "bms_advertise.h"                  /* advertising data and name            */
#include "3_BLE/Profiles/app_oad.h"
#include "1_Init/bms_version.h" /* firmware / protocol version (0x17)   */
#include "6_SOC_Indicator/bms_features.h"
#include "6_SOC_Indicator/bms_soc_display.h" /* SOC display and timed REG2 power */
#include "6_SOC_Indicator/bms_buzzer.h"
#include "6_SOC_Indicator/bms_find.h"   /* find-my-battery (0x1D)           */
#include "4_Models/bms/bms_models.h"    /* chemistry OCV curve selection    */
#include "4_Models/bms/bms_ocv.h"       /* Custom 21-point OCV table        */
#include "5_Storage/bms_config.h"       /* configuration record (0x18..0x1A)    */
#include "5_Storage/bms_current_cal.h"  /* multi-point current calibration (0x23) */
#include "4_Models/bms/bms_models.h"    /* state chart config request input     */
#include "ti_ble_config.h"              /* attDeviceName (GAP name buffer)      */
#include "1_Init/bms_scheduler.h"       /* bare-metal RTC scheduler */
#include "bms_link_guard.h"             /* stalled-link recovery                */
#include "bms_tlm_filter.h"             /* telemetry-only cell median filter    */
#include "7_Recovery/system_recovery.h" /* watchdog and controlled resets */
#ifdef FREERTOS
#include "FreeRTOS.h"
#endif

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
#define BMS_TLM_PERIOD_MS    (100u)  /* BLE task service while awake             */
#define BMS_TLM_LP_PERIOD_MS (2000u) /* BLE task service in low power (no central) */
_Static_assert(BMS_TLM_FRAME_LEN <= 23u - 3u, "notification exceeds default ATT payload");
#define BMS_TLM_TX_ATTEMPTS (3u) /* a refused notification is retried on the next 2 ticks */
_Static_assert(MAX_NUM_BLE_CONNS == 1, "telemetry streams to a single central");

/* Frame types: byte 0 of every 20-byte notification (layouts in bms_telemetry.h). */
#define BMS_TLM_FRAME_CELLS_A    (0xA1u) /* cells 1..8 + pack in 10 mV                  */
#define BMS_TLM_FRAME_CELLS_B    (0xA2u) /* cells 9..14, die temp, status words */
#define BMS_TLM_FRAME_STATUS     (0xA3u) /* safety, engine, config, uptime      */
#define BMS_TLM_FRAME_THR_A      (0xA4u) /* threshold fields 0..8               */
#define BMS_TLM_FRAME_THR_B      (0xA5u) /* threshold fields 9..17              */
#define BMS_TLM_FRAME_THR_C      (0xB5u) /* threshold fields 18..23 (Pack OV/UV) */
#define BMS_TLM_FRAME_NTC        (0xAAu) /* thermistors + peripheral faults     */
#define BMS_TLM_FRAME_MODEL      (0xA9u) /* SOC, chart, ALERT, SW1, usage       */
#define BMS_TLM_FRAME_MEMORY     (0xA8u) /* heap, stack, disconnects, reset     */
#define BMS_TLM_FRAME_HEALTH     (0xA7u) /* uptime, cycles, SWI peak, failures  */
#define BMS_TLM_FRAME_CELL_STATS (0xAFu) /* AFE max/min cell, delta V, stack */
#define BMS_TLM_FRAME_MODEL_CYC  (0xB1u) /* MATLAB V003 cycle count, capacity sum, steps     */
#define BMS_TLM_FRAME_OTP        (0xB2u) /* regulator OTP provisioning report (provisioning images) */
#define BMS_TLM_FRAME_CURRENTS   (0xB4u) /* CC3 current and its raw counts (after 0xB3) */
#define BMS_TLM_SET_SLOTS        (5u)    /* CELLS_A, CELLS_B, STATUS, CELL_STATS, HEALTH */
#define BMS_TLM_FRAME_ACK        (0xA6u) /* answer to one command               */

/* Command ids: byte 0 written to 0xFFF3. */
#define BMS_TLM_CMD_READ_THR     (0x10u) /* read thresholds                    */
#define BMS_TLM_CMD_SET_THR      (0x11u) /* set one threshold field            */
#define BMS_TLM_CMD_DEFAULTS     (0x12u) /* thresholds to defaults             */
#define BMS_TLM_CMD_REG2         (0x15u) /* REG2 on/off                        */
#define BMS_TLM_CMD_FAULT_LOG    (0x16u) /* read a fault log record            */
#define BMS_TLM_CMD_INFO         (0x17u) /* configuration / version read       */
#define BMS_TLM_CMD_CFG_READ     (0x18u) /* read the configuration record      */
#define BMS_TLM_CMD_CFG_WRITE    (0x19u) /* write one configuration field      */
#define BMS_TLM_CMD_CFG_COMMIT   (0x1Au) /* submit / discard the staged record */
#define BMS_TLM_CMD_FIND         (0x1Du) /* find-my-battery: 1 start, 0 stop   */
#define BMS_TLM_CMD_TEST         (0x1Eu) /* bench test triggers: 1=SW1, 2=SOC  */
#define BMS_TLM_CMD_CUSTOM_OCV   (0x20u) /* custom 21-pt OCV write/save/read   */
#define BMS_TLM_CMD_PACK_CAL     (0x22u) /* PACK pin gain calibration          */
#define BMS_TLM_CMD_CUR_CAL      (0x23u) /* multi-point current calibration    */
#define BMS_TLM_CMD_BUZZER       (0x24u) /* buzzer: 1 on, 0 off                */
#define BMS_TLM_CMD_FLIGHT_LOG   (0x21u) /* read a flight history record       */
#define BMS_TLM_CUSTOM_OCV_SAVE  (0x03u)
#define BMS_TLM_CUSTOM_OCV_READ  (0x10u)
#define BMS_TLM_FRAME_CUSTOM_OCV (0xB6u) /* custom OCV page 0..2 response    */
#define BMS_TLM_FRAME_FLIGHT_LOG (0xB7u) /* flight log record part (2 x 16 B)*/
#define BMS_TLM_FLIGHT_PARTS     (2u)    /* 32-byte record: 16 B + 16 B      */
#define BMS_TLM_FLIGHT_PART_ID   (0x20u) /* part byte: 0x20 | part (0..1)    */
#define BMS_TLM_FLIGHT_NONE      (0x80u) /* part byte: missing or corrupt    */
#define BMS_TLM_FLIGHT_SUMMARY   (0xFFu) /* age: summary in the ACK only     */
#define BMS_TLM_FLIGHT_DEPTH_OFF (10u)   /* matches BMS_FLIGHT_LOG_DEPTH for 0x21 FF ACK */
#define BMS_TLM_FLIGHT_REC_SIZE  (32u)   /* matches sizeof(BmsFlightLog_Record) for 0x21 FF ACK */
/* _Static_assert(sizeof(BmsFlightLog_Record) <= (BMS_TLM_FLIGHT_PARTS * 16u), "flight record fits 2 frames"); */
#define BMS_TLM_TEST_SW1_CFG (0x01u)
#define BMS_TLM_STORAGE      (0x03u) /* 1E 03 1|0 0: enter/leave Storage, in every build */
#define BMS_TLM_TEST_SOC     (0x02u)
#define BMS_TLM_FRAME_CFG    (0xAEu) /* configuration record part          */
/* 152-byte record in 16-byte frame payloads: 10 parts (the last half full). */
#define BMS_TLM_CFG_PARTS   ((sizeof(BmsConfig) + 15u) / 16u)
#define BMS_TLM_CFG_SUMMARY (0xFFu) /* 0x18 argument: summary only, no parts */
/* Multi-point current calibration (command 0x23). */
#define BMS_TLM_CUR_CAL_STATUS    (0u)
#define BMS_TLM_CUR_CAL_POINT     (1u)
#define BMS_TLM_CUR_CAL_FIT       (2u)
#define BMS_TLM_CUR_CAL_CLEAR     (3u)
#define BMS_TLM_CUR_CAL_READ      (4u)
#define BMS_TLM_CUR_CAL_POINT_LEN (8u)

_Static_assert(BMS_TLM_CMD_MAX == 4u + BMS_CFG_WRITE_MAX, "config write fits one command");
_Static_assert(BMS_CFG_CUSTOM_OCV_POINTS == BMS_OCV_CUSTOM_POINTS, "custom ocv points mismatch");
#define BMS_TLM_FRAME_INFO  (0xADu) /* advertising counters after 0x17 */
#define BMS_TLM_FRAME_LOG   (0xACu) /* fault log record part             */
#define BMS_TLM_LOG_PARTS   (3u)    /* 48-byte record, 16 bytes per frame */
#define BMS_TLM_LOG_PART_ID (0x30u) /* part byte: 0x30 | part (older formats: 0x60, 0x50, 0x00) */
#define BMS_TLM_LOG_NONE    (0x80u) /* part byte: record missing or damaged */
#define BMS_TLM_LOG_SUMMARY (0xFFu) /* age: summary in the ACK only */
#define BMS_TLM_LOG_LONG    (1u)    /* 16 ageLo ageHi 01: any age, 255 and more too */
_Static_assert(sizeof(BmsFaultLog_Record) == BMS_TLM_LOG_PARTS * 16u, "log record frames");

/* ACK result codes (byte 3 of 0xA6); 6 and 7 come from bms_config. */
#define BMS_TLM_OK           (0u)
#define BMS_TLM_ERR_LENGTH   (1u)
#define BMS_TLM_ERR_ID       (2u)
#define BMS_TLM_ERR_RANGE    (3u)
#define BMS_TLM_ERR_NVM      (4u)
#define BMS_TLM_ERR_COMMAND  (5u)
#define BMS_TLM_ERR_DISABLED (6u) /* feature disabled in live config (e.g. flight logs) */
#define BMS_TLM_ERR_PASSWORD (8u) /* wrong 0x12 password, or none sent while one is stored */
#define BMS_TLM_ERR_LOCKED   (9u) /* 3 wrong 0x12 tries in a row: locked for 60 s          */

#define BMS_TLM_PW_MAX_LEN   (BMS_CFG_PASSWORD_LEN - 1u) /* 10 chars max */
#define BMS_TLM_PW_MAX_TRIES (3u)
#define BMS_TLM_PW_LOCK_MS   (60000u)

#define BMS_TLM_PACK_FIRST (18u) /* Pack OV/UV fields 18..23 (12..17: overcurrent, 0 in the voltage build) */
#define BMS_TLM_PACK_END   (25u) /* with 24, the shutdown voltage */

/*============================================================================*/
/*                            GATT ATTRIBUTES                                 */
/*============================================================================*/

GATT_BT_UUID(bmsTlm_servUuid, BMS_TLM_SERV_UUID); /* 2-byte UUIDs (Bluetooth base UUID) */
GATT_BT_UUID(bmsTlm_cmdUuid, BMS_TLM_CMD_UUID);
GATT_BT_UUID(bmsTlm_dataUuid, BMS_TLM_DATA_UUID);

static const gattAttrType_t bmsTlm_service = {ATT_BT_UUID_SIZE, bmsTlm_servUuid};

static uint8 bmsTlm_cmdProps = GATT_PROP_WRITE; /* write with response              */
static uint8 bmsTlm_cmdValue[BMS_TLM_CMD_MAX];  /* GATT attribute placeholder buffer */

#define BMS_TLM_CMD_QUEUE_SIZE       (16u)
#define BMS_TLM_AFE_CFG_PAUSE_MAX_MS (4000u) /* cap stream pause below BmsLinkGuard 10 s limit */

typedef struct
{
    uint8_t data[BMS_TLM_CMD_MAX];
    uint16_t len;
    uint16_t owner;
} BmsTlm_CmdItem;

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

static BmsThresholds bmsTlm_thresholds;    /* thresholds as stored (and applied)          */
static BmsThresholds_Source bmsTlm_source; /* where they came from                        */
/* A threshold change (0x11/0x12) waits here for Configuration confirmation, like the
 * configuration record: accepted only in Standby, saved and sent to the AFE only while
 * the state chart is in Configuration confirmation (5). BLE task only. */
static BmsThresholds bmsTlm_pendingThr;
static bool bmsTlm_thrPending;
static uint8_t bmsTlm_curCalBad = 0xFFu; /* 0x23: the point the last fit refused */
static uint32_t bmsTlm_thrPendingMs;     /* uptime when the change was first staged     */

#if BMS_PACK_GAIN_CAL_ENABLED
/* PACK pin gain calibration (command 0x22). */
#define BMS_TLM_PACK_CAL_STATUS     (0u) /* 22 00 00 00: status only                    */
#define BMS_TLM_PACK_CAL_START      (1u) /* 22 01 lo hi: the meter reads this many mV   */
#define BMS_TLM_PACK_CAL_FACTORY    (2u) /* 22 02 00 00: back to the factory trim       */
#define BMS_TLM_PACK_CAL_IDLE       (0u)
#define BMS_TLM_PACK_CAL_MEASURING  (1u)
#define BMS_TLM_PACK_CAL_STAGED     (2u)
#define BMS_TLM_PACK_CAL_FAILED     (3u)
#define BMS_TLM_PACK_CAL_TIMEOUT_MS (10000u)
#define BMS_TLM_PACK_CAL_SPAN       (20u) /* meter within 1/20 (5 %) of the PACK reading */
static uint8_t bmsTlm_packCalState;
#endif
static uint8_t bmsTlm_storageAnswer; /* BmsCore_StorageAnswer of the last 0x1E 03 */
#if BMS_PACK_GAIN_CAL_ENABLED
static uint16_t bmsTlm_packCalRefMv;
static uint16_t bmsTlm_packCalCounts;
static uint32_t bmsTlm_packCalSinceMs;
#endif

#define BMS_TLM_CHART_STANDBY      (0u) /* model.batteryState: Standby                    */
#define BMS_TLM_CHART_CONFIRM      (5u) /* model.batteryState: Configuration confirmation */
#define BMS_TLM_CFG_WINDOW_NONE    (0u) /* writes refused                         */
#define BMS_TLM_CFG_WINDOW_STANDBY (1u) /* writes staged; saved in confirmation   */
#define BMS_TLM_CFG_WINDOW_CONFIRM (2u) /* writes staged and saved                */
static uint16_t bmsTlm_storedCrc;       /* their CRC (0xA3 [10..11])                   */
static uint8_t bmsTlm_slot;             /* index in the regular telemetry rotation */
static uint8_t bmsTlm_setSeq;           /* set sequence, byte 1 of every frame         */
static bool bmsTlm_sendThr;             /* THR_A/THR_B/THR_C requested by 0x10        */
static uint8_t bmsTlm_thrIndex;         /* next threshold frame 0..2                  */
static BmsTlm_CmdItem bmsTlm_cmdQueue[BMS_TLM_CMD_QUEUE_SIZE];
static uint8_t bmsTlm_cmdHead;
static uint8_t bmsTlm_cmdTail;
static volatile uint8_t bmsTlm_cmdCount; /* queued GATT commands (GATT callback -> timer) */
static uint32_t bmsTlm_notifyFails;      /* refused notifications (0xA7 [16..19])       */
static uint8_t bmsTlm_faults;            /* peripheral faults: low nibble active, high latched */
static uint16_t bmsTlm_disconnects;      /* links ended since boot (0xA8)               */
static uint8_t bmsTlm_lastReason;        /* last GAP termination reason (0xA8)          */
static uint8_t bmsTlm_healthCount = 3u;  /* send slow pages after the first HEALTH */
static bool bmsTlm_modelDue;             /* 0xA9 next                                   */
static bool bmsTlm_ntcDue;               /* 0xAA next                                   */
static bool bmsTlm_faultMapDue;          /* 0xAB next                                   */
static bool bmsTlm_benchDue;
static bool bmsTlm_currentsDue; /* 0xB4 next (after 0xB3)                      */
#if BMS_AFE_OTP_PROVISION
static bool bmsTlm_otpDue; /* 0xB2 next (after 0xB3), provisioning images  */
#endif
static bool bmsTlm_modelCycDue;       /* 0xB1 next (after 0xAB)                      */
static bool bmsTlm_liveStatusNext;    /* no AFE reading yet: live 0xA3 next, else 0xA7 */
static uint8_t bmsTlm_txAttemptsLeft; /* retries left for the current frame          */
static uint8_t bmsTlm_logAge;         /* fault log record being sent (0 = newest)    */
static uint8_t bmsTlm_logPart;        /* next part to send */
static bool bmsTlm_logSending;
static const BmsFaultLog_Record *bmsTlm_logRecord; /* NULL: send one "none" frame */
static bool bmsTlm_infoDue;                        /* 0xAD after a 0x17 ACK */
static bool bmsTlm_cfgSending;                     /* 0xAE parts after a 0x18 ACK */
static bool bmsTlm_ocvSending;                     /* 3 x 0xB6 custom OCV pages after 0x20 0x10 */
static uint8_t bmsTlm_ocvPart;                     /* next 0xB6 page, 0..2 */
/* Flight logs disabled and commented out:
static bool bmsTlm_flightSending;
static bool bmsTlm_flightValid;
static uint8_t bmsTlm_flightAge;
static uint8_t bmsTlm_flightPart;
static BmsFlightLog_Record bmsTlm_flightRec;
*/
static uint8_t bmsTlm_ocvLastSub;                     /* last 0x20 subcommand for 0xA6 ACK */
static uint8_t bmsTlm_ocvPageMask;                    /* bit 0..2: staged custom pages arrived */
static uint16_t bmsTlm_ocvBuf[BMS_OCV_CUSTOM_POINTS]; /* staged 21-point custom OCV mV */
static bool bmsTlm_lowPower;                          /* service at BMS_TLM_LP_PERIOD_MS */
static bool bmsTlm_cfgStaged;                         /* send the staged copy, not the live one */
static uint8_t bmsTlm_cfgPart;                        /* next 0xAE part, 0..9 */
static BmsLinkGuard bmsTlm_guard;                     /* stalled-link recovery (bms_link_guard.h) */
static bool bmsTlm_wdtRunning;                        /* hardware watchdog armed (0xAD [19] bit 0) */
static bool bmsTlm_cfgPauseActive;                    /* background stream paused for AFE CONFIG_UPDATE */
static uint32_t bmsTlm_cfgPauseSinceMs;               /* start time of current pause window */
static bool bmsTlm_afeDeferred;                       /* timing/shunt committed while thresholds await next tick */
static uint8_t bmsTlm_pwFails;                        /* consecutive wrong 0x12 attempts (kept across disconnect) */
static uint32_t bmsTlm_pwLockSinceMs;                 /* uptime ms when 60 s lockout started */
static bool bmsTlm_pwLocked;                          /* true while 0x12 is locked out */
static uint8_t bmsTlm_bleTaskId = 0xFFu;
static BmsAfe_Reading telemetrySample; /* shared reading snapshot (BLE task only) */
#if BMS_TLM_MEDIAN_FILTER_ENABLED
static BmsTlm_CellFilter displayFilter; /* telemetry-only 3-sample median (0xA1/0xA2/0xAF) */
_Static_assert(BMS_AFE_CHANNELS == BMS_TLM_FILTER_CHANNELS, "cell filter channel count mismatch");
#endif

/**
 * @brief Cancel any in-progress multi-frame fault-log readout and release the NV buffer lock.
 */
static void BmsTlm_StopLog(void)
{
    /* Release NV buffer lock held inside bms_fault_log.c only if a log read was active. */
    if (bmsTlm_logSending == true) /* a record is held by the log */
    {
        BmsFaultLog_Release();
    }

    bmsTlm_logSending = false;
    bmsTlm_logRecord = NULL;
}

/* State for two-step SW1-confirmed whole cycle counter reset (0x1C ARM -> RST). */
static bool cycleResetArmed;
static uint32_t cycleResetStartedMs, cycleResetPresses;

/**
 * @brief Reset streaming sequencer and pending multi-part reads on disconnect/unsubscribe.
 */
static void BmsTlm_ResetStream(void)
{
    /* Cancel any pending two-step cycle counter reset and BLE transmit retries. */
    cycleResetArmed = false;
    bmsTlm_txAttemptsLeft = 0u;
    bmsTlm_cfgPauseActive = false;
    /* Restart frame carousel at slot 0 and clear one-shot diagnostic frame requests. */
    bmsTlm_slot = 0u;
    bmsTlm_modelDue = false;
    bmsTlm_ntcDue = false;
    bmsTlm_faultMapDue = false;
    bmsTlm_benchDue = false;
    bmsTlm_currentsDue = false;
    bmsTlm_modelCycDue = false;
#if BMS_AFE_OTP_PROVISION
    bmsTlm_otpDue = false;
#endif
    /* Emit a health/memory summary quickly after reconnect without dropping config writes. */
    bmsTlm_healthCount = 3u;
    bmsTlm_infoDue = false;
    bmsTlm_cfgSending = false;
    bmsTlm_ocvSending = false;
    bmsTlm_ocvPart = 0u;
    bmsTlm_ocvPageMask = 0u;
    /* Flight logs disabled:
    bmsTlm_flightSending = false;
    bmsTlm_flightValid = false;
    bmsTlm_flightPart = 0u;
    */
    bmsTlm_sendThr = false;
    bmsTlm_thrIndex = 0u;
    BmsTlm_StopLog();
#if BMS_TLM_MEDIAN_FILTER_ENABLED
    BmsTlm_CellFilterInit(&displayFilter);
#endif
}

/**
 * @brief Take the newest reading for the frames and the advertising into telemetrySample.
 *
 * With bit 13 set, zero a detected open cell before pushing it into the display median.
 * An older nonzero sample may still be displayed until the median changes.
 * The fault log and the protections have their own copy, as measured.
 */
static bool BmsTlm_GetReading(void)
{
    bool have = BmsCore_GetReading(&telemetrySample);

    if ((have == true) && ((telemetrySample.activeAfeFaults & BMS_FAULT_OPEN_WIRE) != 0u))
    {
        BmsTlm_ZeroOpenCells(telemetrySample.channelMv, telemetrySample.cellMap, bmsTlm_thresholds.cuvTripMv,
                             bmsTlm_thresholds.covTripMv);
    }

    return have;
}

/**
 * @brief Reset link-owned command/CCC state and increment disconnects when GAP terminates a link.
 *
 * @param[in] handle  GAP connection handle from Peripheral_GAPConnEventHandler().
 * @param[in] reason  HCI/GAP disconnect reason byte recorded into frame 0xA8[14].
 */
void BmsTelemetry_LinkTerminated(uint16_t handle, uint8_t reason)
{
    uintptr_t key = HwiP_disable(); /* the GATT write callback also touches these */

    (void)handle;
    if (bmsTlm_cmdCount != 0u) /* drop any buffered commands belonging to the closed link */
    {
        bmsTlm_cmdHead = 0u;
        bmsTlm_cmdTail = 0u;
        bmsTlm_cmdCount = 0u;
    }
    bmsTlm_sendThr = false;
    bmsTlm_thrIndex = 0u;

    HwiP_restore(key);
    bmsTlm_faults &= (uint8_t)~4u; /* clear any stale TX notify fault from the dropped link */
    GATTServApp_InitCharCfg(LINKDB_CONNHANDLE_INVALID, bmsTlm_dataCfg); /* reset CCC across handles */
    BmsTlm_ResetStream();
    BmsFaultLog_ResetView();
    BmsLinkGuard_LinkEnded(&bmsTlm_guard); /* the next link is timed from its own start */
    bmsTlm_lastReason = reason;            /* 0xA8 [14] */

    if (bmsTlm_disconnects < UINT16_MAX) /* saturating */
    {
        bmsTlm_disconnects++;
    }

    /* Refresh interval, name, and live Format 5 payload immediately before Peripheral_StartAdvChecked(). */
    if (linkDB_NumActive() == 0u)
    {
        uint32_t nowMs = BmsCore_UptimeMs();
        bool have = BmsTlm_GetReading();

        BmsTelemetry_SyncPowerMode(nowMs);
        BmsAdv_RefreshNow(have ? &telemetrySample : NULL, (uint8_t)(bmsTlm_faults | BmsAfe_FaultBits()),
                          BmsConfig_Live()->capacityMah, nowMs);
    }
}

/*============================================================================*/
/*                                 HELPERS                                    */
/*============================================================================*/

/**
 * @brief Write little-endian 16-bit value into a 20-byte telemetry frame buffer.
 */
static void BmsTlm_Put16(uint8_t *out, uint16_t value)
{
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
}

/**
 * @brief Map protocol threshold ID (0..28) to its field inside @p t.
 */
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
        case 12u:
        case 13u:
        case 14u:
        case 15u:
        case 16u:
        case 17u: /* overcurrent: unknown ids in the voltage build */
            return BMS_CURRENT_SENSING ? (&t->occTrip10mA + (id - 12u)) : NULL;
        case 18u:
            return &t->packOvTrip10mV;
        case 19u:
            return &t->packOvClear10mV;
        case 20u:
            return &t->packUvTrip10mV;
        case 21u:
            return &t->packUvClear10mV;
        case 22u:
            return &t->packOvDelayMs;
        case 23u:
            return &t->packUvDelayMs;
        case 24u:
            return &t->shutdownMv;
        case 25u: /* whole seconds */
            return &t->otDetectS;
        case 26u:
            return &t->otRecoveryS;
        case 27u:
            return &t->utDetectS;
        case 28u:
            return &t->utRecoveryS;
        default: /* unknown id */
            return NULL;
    }
}

/**
 * @brief Pack @p count populated cell voltages starting at logical index @p first into @p out.
 */
static void BmsTlm_PackCells(const int16_t *cells, uint16_t cellMap, uint8_t first, uint8_t count, uint8_t *out)
{
    uint8_t cell = 0u; /* index among the used cells */

    for (uint8_t channel = 0u; channel < BMS_AFE_CHANNELS; channel++)
    {
        if ((cellMap & (1u << channel)) == 0u) /* channel not used on this pack */
        {
            continue;
        }

        /* Cells first..first+count-1 only (8 in CELLS_A, 6 in CELLS_B: 16 and 12 bytes);
         * a non-positive reading (open wire) stays 0. */
        if (cell >= first && cell < first + count && cells[channel] > 0)
        {
            BmsTlm_Put16(&out[2u * (cell - first)], (uint16_t)cells[channel]);
        }

        cell++;
    }
}

/*============================================================================*/
/*                                 FRAMES                                     */
/*============================================================================*/

static void BmsTlm_Put32(uint8_t *out, uint32_t value); /* defined below */

/**
 * @brief Populate bytes 2..19 of 0xA1 (Cells A), 0xA2 (Cells B), 0xA3 (Status), or 0xAF (Cell Stats).
 */
static void BmsTlm_BuildReading(uint8_t type, const BmsAfe_Reading *reading, uint8_t *out)
{
    /* Display only. The AFE core, fault logger and SOC never read displayFilter.
     * 1 scan -> latest, 2 -> integer average, 3 -> median per physical channel.
     * A1/A2 pack fitted cells in map order. The PACK and STACK fields bypass it. */
    const int16_t *displayCell_mV = reading->channelMv;
    bool useMedian = false;
#if BMS_TLM_MEDIAN_FILTER_ENABLED
    useMedian = displayFilter.hasOutput && (displayFilter.cellMap == reading->cellMap);
    if (useMedian)
    {
        displayCell_mV = displayFilter.outputMv;
    }
#endif
    uint32_t uptimeS; /* STATUS only */

    switch (type)
    {
        case BMS_TLM_FRAME_CELLS_A:
            BmsTlm_PackCells(displayCell_mV, reading->cellMap, 0u, 8u, &out[2]); /* [2..17] cells 1..8, mV */
            /* [18..19] pack (stack) voltage in 10 mV: 16 bits reach 655 V */
            BmsTlm_Put16(&out[18], (uint16_t)((reading->packMv / 10u > 65535u) ? 65535u : reading->packMv / 10u));
            break;

        case BMS_TLM_FRAME_CELLS_B:
            BmsTlm_PackCells(displayCell_mV, reading->cellMap, 8u, 6u, &out[2]); /* [2..13] cells 9..14, mV */
            BmsTlm_Put16(&out[14], (uint16_t)reading->dieTempDc);       /* [14..15] die temperature, 0.1 degC signed */

            BmsTlm_Put16(&out[16], reading->batteryStatus); /* [16..17] Battery Status (0x12)            */
            BmsTlm_Put16(&out[18], reading->alarmStatus);   /* [18..19] Alarm Status (0x62)              */
            break;

        case BMS_TLM_FRAME_CELL_STATS:
        {
            /* Smooth max/min/delta across the telemetry-only 3-sample median window once active,
             * or recompute from corrected cells when core balance-lead skew correction triggered. */
            const bool filteredStats = useMedian && (reading->cellStatsCycle != 0u);
            int16_t maxMv = reading->afeMaxCellMv;
            int16_t minMv = reading->afeMinCellMv;
            int32_t delta;
            uint8_t flags = 0u;

            if ((reading->skewMask != 0u) || ((filteredStats == true) && (reading->cellMap != 0u)))
            {
                uint8_t channel;

                maxMv = INT16_MIN;
                minMv = INT16_MAX;
                for (channel = 0u; channel < BMS_AFE_CHANNELS; channel++)
                {
                    if ((reading->cellMap & (1u << channel)) != 0u)
                    {
                        maxMv = (displayCell_mV[channel] > maxMv) ? displayCell_mV[channel] : maxMv;
                        minMv = (displayCell_mV[channel] < minMv) ? displayCell_mV[channel] : minMv;
                    }
                }
                if (reading->skewMask != 0u)
                {
                    flags |= 0x04u;
                }
            }

            delta = (int32_t)maxMv - (int32_t)minMv; /* max - min, mV */

            if (reading->cellStatsCycle != 0u) /* read at least once this boot */
            {
                flags |= 0x01u;
            }

            if ((reading->configFlags & BMS_AFE_CFG_VERIFIED) != 0u) /* Vcell Mode on the AFE: the fitted cells only */
            {
                flags |= 0x02u;
            }
            flags |= 0x20u; /* [18..19] are sent */
            if (BmsCore_BalanceMask() != 0u)
            {
                flags |= 0x08u; /* passive balancing active */
            }
            if (reading->model.sampleValid == false)
            {
                flags |= 0x10u; /* unsettled / invalid cycle */
            }

            BmsTlm_Put16(&out[2], (uint16_t)maxMv); /* [2..3] max cell, mV (signed)  */
            BmsTlm_Put16(&out[4], (uint16_t)minMv); /* [4..5] min cell, mV (signed)  */
            /* [6..7] delta V = max - min, mV, 0..65535 */
            BmsTlm_Put16(&out[6], (uint16_t)((delta < 0) ? 0 : ((delta > 65535) ? 65535 : delta)));
            BmsTlm_Put32(&out[8], reading->stackMv); /* [8..11] AFE Stack() voltage, mV     */

            BmsTlm_Put32(&out[12], reading->cellStatsCycle); /* [12..15] cycle of these, 0 = none  */
            out[16] = flags;
            out[17] = BmsCore_WarningMask();               /* [17] early-warning bits 0..5        */
            BmsTlm_Put16(&out[18], BmsCore_BalanceMask()); /* [18..19] cells bleeding, as 0xA9 [10..11] */
            break;
        }

        case BMS_TLM_FRAME_STATUS:
        default:
            uptimeS = BmsCore_UptimeSeconds();
            out[2] = reading->safety[1]; /* [2] Safety Status A                   */
            out[3] = reading->safety[3]; /* [3] Safety Status B                   */
            out[4] = reading->safety[5]; /* [4] Safety Status C                   */

            out[5] = reading->state;       /* [5] engine state (BmsAfe_State)       */
            out[6] = reading->lastError;   /* [6] last error (BmsAfe_Error)         */
            out[7] = reading->configFlags; /* [7] bit0 applied, bit1 verified       */

            BmsTlm_Put16(&out[8], reading->appliedCrc);     /* [8..9] thresholds CRC on the AFE      */
            BmsTlm_Put16(&out[10], bmsTlm_storedCrc); /* [10..11] thresholds CRC stored in NV  */
            out[12] = (uint8_t)bmsTlm_source;         /* [12] thresholds source                */
            out[13] = reading->busRecoveries;               /* [13] I2C driver reopens (saturating)  */
            /* [14..15] failed transactions, saturating at 16 bits */

            BmsTlm_Put16(&out[14], (uint16_t)((reading->readsFailed > 65535u) ? 65535u : reading->readsFailed));
            BmsTlm_Put16(&out[16], (uint16_t)uptimeS);         /* [16..17] uptime s, low half  */
            BmsTlm_Put16(&out[18], (uint16_t)(uptimeS >> 16)); /* [18..19] uptime s, high half */
            break;
    }
}

/**
 * @brief Write little-endian 32-bit word into @p out.
 */
static void BmsTlm_Put32(uint8_t *out, uint32_t value)
{
    BmsTlm_Put16(out, (uint16_t)value);
    BmsTlm_Put16(out + 2, (uint16_t)(value >> 16));
}

/**
 * @brief Populate frame 0xA8 with disconnect counters, usage storage state, and reserved bytes.
 */
static void BmsTlm_BuildMemory(void)
{
    bmsTlm_dataValue[0] = BMS_TLM_FRAME_MEMORY; /* [0] 0xA8                   */
    bmsTlm_dataValue[1] = bmsTlm_setSeq;        /* [1] set sequence           */
#ifdef FREERTOS
    {
        HeapStats_t heap;
        uint16_t free;
        uint16_t minFree;
        uint16_t largest;
        uint16_t blocks;
        uint16_t allocs;

        vPortGetHeapStats(&heap);
        free = (heap.xAvailableHeapSpaceInBytes > UINT16_MAX) ? UINT16_MAX : (uint16_t)heap.xAvailableHeapSpaceInBytes;
        minFree = (heap.xMinimumEverFreeBytesRemaining > UINT16_MAX) ? UINT16_MAX
                                                                     : (uint16_t)heap.xMinimumEverFreeBytesRemaining;
        largest = (heap.xSizeOfLargestFreeBlockInBytes > UINT16_MAX) ? UINT16_MAX
                                                                     : (uint16_t)heap.xSizeOfLargestFreeBlockInBytes;
        blocks = (heap.xNumberOfFreeBlocks > UINT16_MAX) ? UINT16_MAX : (uint16_t)heap.xNumberOfFreeBlocks;
        allocs = (heap.xNumberOfSuccessfulAllocations > UINT16_MAX) ? UINT16_MAX
                                                                    : (uint16_t)heap.xNumberOfSuccessfulAllocations;

        BmsTlm_Put16(&bmsTlm_dataValue[2], free);
        BmsTlm_Put16(&bmsTlm_dataValue[4], minFree);
        BmsTlm_Put16(&bmsTlm_dataValue[6], largest);
        BmsTlm_Put16(&bmsTlm_dataValue[8], blocks);
        BmsTlm_Put16(&bmsTlm_dataValue[10], allocs);
    }
#else
    (void)memset(&bmsTlm_dataValue[2], 0, 10u);
#endif
    BmsTlm_Put16(&bmsTlm_dataValue[12], bmsTlm_disconnects); /* [12..13] disconnects since boot   */

    bmsTlm_dataValue[14] = bmsTlm_lastReason;        /* [14] last GAP reason              */
    bmsTlm_dataValue[15] = BmsUsage_StorageStatus(); /* [15] usage storage status         */
    BmsTlm_Put32(&bmsTlm_dataValue[16], 0u);         /* [16..19] reserved */
}

/* 0xA7: sent even before the first AFE reading (the board is alive). */
static void BmsTlm_BuildHealth(const BmsAfe_Reading *r) /* r NULL: no AFE reading yet */
{
    uint32_t ms = BmsCore_UptimeMs();
    uint32_t cycles = (r != NULL) ? r->cycles : 0u;
    static const int32_t unitTenthMa[4] = {1, 10, 100, 1000}; /* currentUnit 1..4: 0.1, 1, 10, 100 mA */
    int32_t current10 = BMS_CURRENT_SENSING ? INT16_MIN : 0;  /* 0x8000: not measured; voltage build: always 0 A */

    /* CC3 once DASTATUS5 has been read (slow cycles: 1 s awake, 2 s in low power). */
    if (BMS_CURRENT_SENSING && (r != NULL) && (r->currentsCycle != 0u) && (r->currentUnit >= 1u) &&
        (r->currentUnit <= 4u))
    {
        current10 = ((int32_t)r->cc3Current * unitTenthMa[r->currentUnit - 1u]) / 100; /* 10 mA units */
        current10 = (current10 > INT16_MAX) ? INT16_MAX : ((current10 < (INT16_MIN + 1)) ? (INT16_MIN + 1) : current10);
    }

    bmsTlm_dataValue[0] = BMS_TLM_FRAME_HEALTH;              /* [0] 0xA7                              */
    bmsTlm_dataValue[1] = bmsTlm_setSeq;                     /* [1] set sequence                      */
    BmsTlm_Put32(&bmsTlm_dataValue[16], bmsTlm_notifyFails); /* [16..19] refused notifications        */
    BmsTlm_Put32(&bmsTlm_dataValue[2], ms);                  /* [2..5] uptime ms                      */
    BmsTlm_Put32(&bmsTlm_dataValue[6], cycles);              /* [6..9] completed AFE cycles           */
    /* [14..15] pack current (CC3), signed 10 mA, + charging; 0x8000 = not measured.
     * In every regular set (~2 s), unlike 0xB3 on the slow pages. */
    BmsTlm_Put16(&bmsTlm_dataValue[14], (uint16_t)(int16_t)current10);
}

/**
 * @brief Pack protection threshold slice (0..8 in 0xA4, 9..17 in 0xA5, 18..23 in 0xB5).
 */
static void BmsTlm_BuildThresholds(uint8_t type, uint8_t *out)
{
    uint8_t first = (type == BMS_TLM_FRAME_THR_A) ? 0u : (type == BMS_TLM_FRAME_THR_B) ? 9u : BMS_TLM_PACK_FIRST;
    uint8_t last = (type == BMS_TLM_FRAME_THR_A)   ? 9u
                   : (type == BMS_TLM_FRAME_THR_B) ? BMS_TLM_PACK_FIRST
                                                   : BMS_TLM_PACK_END;
    uint8_t id;

    for (id = first; id < last; id++) /* 2 bytes each, little endian */
    {
        uint16_t *field = BmsTlm_Field(&bmsTlm_thresholds, id);

        if (field != NULL)
        {
            BmsTlm_Put16(&out[2u + 2u * (id - first)], *field);
        }
    }

    if (type == BMS_TLM_FRAME_THR_C) /* [16..19] fields 25..28 in one byte each: 1..250 s, 0 in older firmware */
    {
        out[16] = (uint8_t)bmsTlm_thresholds.otDetectS;
        out[17] = (uint8_t)bmsTlm_thresholds.otRecoveryS;
        out[18] = (uint8_t)bmsTlm_thresholds.utDetectS;
        out[19] = (uint8_t)bmsTlm_thresholds.utRecoveryS;
    }
}

/**
 * @brief Allocate a 20-byte GATT notification packet and enqueue 0xFFF4 notification to the stack.
 */
static void BmsTlm_Notify(void)
{
    attHandleValueNoti_t packet = {0};            /* the notification                  */
    uint16_t handle = bmsTlm_cfgEntry.connHandle; /* the subscribed connection         */
    uint16_t allocated = 0u;                      /* bytes the stack gave us           */
    bStatus_t status = bleNoResources;            /* failed unless sent                */
    /* Allocate exact 20-byte ATT payload from BLE stack heap instead of GATT_MAX_MTU. */
    packet.pValue = GATT_bm_alloc(handle, ATT_HANDLE_VALUE_NOTI, BMS_TLM_FRAME_LEN, &allocated); /* 20 bytes */

    /* Populate ATT attribute handle and frame payload, then pass ownership to stack on SUCCESS. */
    if (packet.pValue != NULL && allocated >= BMS_TLM_FRAME_LEN) /* buffer large enough for the frame */
    {
        packet.len = BMS_TLM_FRAME_LEN;
        packet.handle = bmsTlm_attrTbl[BMS_TLM_DATA_VALUE_INDEX].handle; /* 0xFFF4 value */
        memcpy(packet.pValue, bmsTlm_dataValue, packet.len);
        status = GATT_Notification(handle, &packet, FALSE); /* the stack owns the buffer on SUCCESS */
    }

    /* On congestion/failure, free unused stack buffer and decrement retry counter; reset link guard on TX OK. */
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
        BmsLinkGuard_Accepted(&bmsTlm_guard, SystemRecovery_GetTimeMs()); /* the link drains */
        bmsTlm_txAttemptsLeft = 0u;                                       /* done with this frame */
        bmsTlm_faults &= (uint8_t)~4u;                                    /* active bit off, latched bit stays */
    }
}

/*============================================================================*/
/*                                COMMANDS                                    */
/*============================================================================*/

static void BmsTlm_ApplyStorage(bool pushAfe);

static void BmsTlm_PushAfeConfig(const BmsThresholds *thr)
{
    const BmsConfig *cfg = BmsConfig_Live();
    uintptr_t key = HwiP_disable();

    BmsAfe_SetTiming(cfg->protRecoveryMs, cfg->otDelayMs);
    BmsAfe_SetShunt(cfg->shuntUohmX10);
#if BMS_PACK_GAIN_CAL_ENABLED
    BmsAfe_SetPackGain(BmsConfig_PackGain(false));
#endif
    BmsAfe_RequestConfig(thr);
    HwiP_restore(key);
}

/**
 * @brief Validate, persist to NVOCMP, and push updated protection thresholds into the AFE engine.
 *
 * @param[in] candidate  Edited BmsThresholds copy prepared by BmsTlm_Command().
 * @param[in] pushCfg   True when deferred timing/shunt from BmsConfig must be pushed atomically with @p candidate.
 *
 * @return BMS_TLM_OK on success, or BMS_TLM_ERR_RANGE / BMS_TLM_ERR_NVM on failure.
 */
static uint8_t BmsTlm_Apply(const BmsThresholds *candidate, bool pushCfg)
{
    if (BmsThresholds_Valid(candidate) == false) /* whole set checked, not just the changed field */
    {
        if (pushCfg == true)
        {
            BmsTlm_PushAfeConfig(&bmsTlm_thresholds);
        }
        return BMS_TLM_ERR_RANGE;
    }

    if (BmsThresholds_Save(candidate) == false) /* stored before it is applied */
    {
        if (pushCfg == true)
        {
            BmsTlm_PushAfeConfig(&bmsTlm_thresholds);
        }
        return BMS_TLM_ERR_NVM;
    }

    bmsTlm_thresholds = *candidate;
    bmsTlm_storedCrc = BmsThresholds_Crc(candidate);
    bmsTlm_source = BMS_THRESHOLDS_FROM_NVM;
    if (pushCfg == true)
    {
        BmsTlm_PushAfeConfig(candidate);
    }
    else
    {
        BmsAfe_RequestConfig(candidate); /* written in CONFIG_UPDATE and read back by the engine */
    }
    BmsCore_SetTempLimits(candidate); /* the DIO23 charge temperature window on all six NTCs */
    BmsCore_SetPackLimits(candidate); /* firmware Pack OV / Pack UV stack limits & delays    */

    return BMS_TLM_OK;
}

/**
 * @brief Where the state chart is, for configuration and threshold changes (fresh snapshot).
 *
 * Only a valid, ready reading counts; application Storage mode counts as not Standby.
 *
 * @return BMS_TLM_CFG_WINDOW_STANDBY, BMS_TLM_CFG_WINDOW_CONFIRM, or BMS_TLM_CFG_WINDOW_NONE.
 */
static uint8_t BmsTlm_ConfigWindow(void)
{
    return BmsCore_ConfigWindowState();
}

/**
 * @brief Count series cells enabled in @p cellMap (for COV/CUV -> Pack OV/UV scaling).
 */
static uint8_t BmsTlm_CellCount(uint16_t cellMap)
{
    uint8_t count = 0u;

    while (cellMap != 0u)
    {
        count = (uint8_t)(count + (uint8_t)(cellMap & 1u));
        cellMap = (uint16_t)(cellMap >> 1);
    }

    return count;
}

static uint16_t BmsTlm_ScaledPack10mV(uint16_t cellMv, uint8_t cells)
{
    return (uint16_t)((((uint32_t)cellMv * cells) + 5u) / 10u);
}

/**
 * @brief Derive Pack OV/UV limits as (cell limit x active cells) whenever cell OV/UV or cellMap changes.
 */
static void BmsTlm_SyncPackForField(BmsThresholds *thr, uint8_t id)
{
    uint8_t cells = BmsTlm_CellCount(thr->cellMap);

    if ((id == 0u) || (id == 11u))
    {
        thr->packOvTrip10mV = BmsTlm_ScaledPack10mV(thr->covTripMv, cells);
    }
    if ((id == 1u) || (id == 11u))
    {
        thr->packOvClear10mV = BmsTlm_ScaledPack10mV(thr->covClearMv, cells);
    }
    if ((id == 2u) || (id == 11u))
    {
        thr->packUvTrip10mV = BmsTlm_ScaledPack10mV(thr->cuvTripMv, cells);
    }
    if ((id == 3u) || (id == 11u))
    {
        thr->packUvClear10mV = BmsTlm_ScaledPack10mV(thr->cuvClearMv, cells);
    }
}

static uint8_t BmsTlm_StageThresholds(const BmsThresholds *candidate)
{
    if (BmsThresholds_Valid(candidate) == false) /* whole set checked, not just the changed field */
    {
        return BMS_TLM_ERR_RANGE;
    }

    bmsTlm_thrPendingMs = BmsCore_UptimeMs(); /* refresh 12 s window on every accepted write */
    bmsTlm_pendingThr = *candidate;
    bmsTlm_thrPending = true;

    return BMS_TLM_OK;
}

/**
 * @brief Validate incoming GATT write payload length per command ID (0 = reject).
 */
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

    if (cmd[0] == BMS_TLM_CMD_DEFAULTS) /* 4 header bytes + pw[len]; validated in command handler for ACK 0x01 */
    {
        return len;
    }

    if (cmd[0] == BMS_TLM_CMD_CFG_WRITE) /* 4 header bytes + cmd[3] data bytes (at most 16) */
    {
        return ((len >= 4u) && (cmd[3] <= BMS_CFG_WRITE_MAX)) ? (uint16_t)(4u + cmd[3]) : 0u;
    }

    if (cmd[0] == BMS_TLM_CMD_CUSTOM_OCV)
    {
        if ((len >= 4u) && (cmd[1] <= 2u))
        {
            uint8_t expectedCount = (cmd[1] == 2u) ? 5u : 8u;
            uint16_t needLen = (uint16_t)(4u + (2u * (uint16_t)cmd[2]));
            if ((cmd[2] == expectedCount) && ((len == needLen) || (len == BMS_TLM_CMD_MAX)))
            {
                return len;
            }
            return 0u;
        }
        return BMS_TLM_CMD_LEN; /* Save (0x03) and Read (0x10) are 4 bytes */
    }

    if ((cmd[0] == BMS_TLM_CMD_CUR_CAL) && (len >= 2u) && (cmd[1] == BMS_TLM_CUR_CAL_POINT))
    {
        return BMS_TLM_CUR_CAL_POINT_LEN;
    }

    return BMS_TLM_CMD_LEN; /* every other command is 4 bytes */
}

/**
 * @brief Push live BmsConfig.deviceName into GAP Device Name attribute and BLE scan response.
 */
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

/**
 * @brief Command 0x1E 03 1|0 0: enter Storage now, or leave it for Standby. ACK byte 4 says why not.
 */
static uint8_t BmsTlm_StorageCommand(const uint8_t *cmd)
{
    bmsTlm_storageAnswer = (uint8_t)BMS_CORE_STORAGE_NOT_IDLE;

    if ((cmd[2] > 1u) || (cmd[3] != 0u))
    {
        return BMS_TLM_ERR_RANGE;
    }

    /* A change waiting for SW1 needs Standby: finish or discard it first. */
    if ((cmd[2] == 1u) && ((BmsConfig_Awaiting() == true) || (bmsTlm_thrPending == true)))
    {
        return (uint8_t)BMS_CFG_ERR_STATE;
    }

    bmsTlm_storageAnswer = (uint8_t)BmsCore_RequestStorage(cmd[2] == 1u);

    return (bmsTlm_storageAnswer == (uint8_t)BMS_CORE_STORAGE_OK) ? BMS_TLM_OK : (uint8_t)BMS_CFG_ERR_STATE;
}

/**
 * @brief Command 0x23: multi-point current calibration (bms_current_cal.h), current build only.
 *
 * 0 status, 1 n 0 bms meter: enter point n (int16, 10 mA, + charging), 2 count 0: fit and stage,
 * 3 0 0: stage no table, 4 n 0: read point n in use. A staged result is submitted with 0x1A 1 and
 * confirmed like any configuration change.
 */
static uint8_t BmsTlm_CurrentCalCommand(const uint8_t *cmd)
{
    uint16_t live = BmsConfig_Live()->shuntUohmX10;
    uint16_t shunt = live;
    uint8_t raw[2];
    uint8_t answer;

    bmsTlm_curCalBad = 0xFFu;

    if ((cmd[1] > BMS_TLM_CUR_CAL_READ) || (cmd[3] != 0u) ||
        ((cmd[2] != 0u) && ((cmd[1] == BMS_TLM_CUR_CAL_STATUS) || (cmd[1] == BMS_TLM_CUR_CAL_CLEAR))))
    {
        return BMS_TLM_ERR_RANGE;
    }
    if (cmd[1] == BMS_TLM_CUR_CAL_STATUS)
    {
        return BMS_TLM_OK;
    }
    if (cmd[1] == BMS_TLM_CUR_CAL_READ)
    {
        return (cmd[2] < BmsCurrentCal_Count(live)) ? BMS_TLM_OK : BMS_TLM_ERR_RANGE;
    }
    if (!BMS_CURRENT_SENSING || (BMS_CFG_SHUNT_CAL_ENABLE == 0))
    {
        return BMS_TLM_ERR_DISABLED; /* the current reads 0 in the voltage build */
    }
    if (cmd[1] == BMS_TLM_CUR_CAL_POINT) /* in any state: the current is flowing */
    {
        return BmsCurrentCal_SetPoint(cmd[2], (int16_t)((uint16_t)cmd[4] | ((uint16_t)cmd[5] << 8)),
                                      (int16_t)((uint16_t)cmd[6] | ((uint16_t)cmd[7] << 8)))
                   ? BMS_TLM_OK
                   : BMS_TLM_ERR_RANGE;
    }
    if ((BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_NONE) || (BmsConfig_Awaiting() == true))
    {
        return (uint8_t)BMS_CFG_ERR_STATE;
    }

    if (cmd[1] == BMS_TLM_CUR_CAL_CLEAR)
    {
        BmsCurrentCal_StageClear(live);
    }
    else if (BmsCurrentCal_Fit(cmd[2], live, &shunt, &bmsTlm_curCalBad) == false)
    {
        return BMS_TLM_ERR_RANGE;
    }

    BmsTlm_Put16(raw, shunt);
    answer = (uint8_t)BmsConfig_Write((uint8_t)BMS_CFG_F_SHUNT, 0u, raw, 2u, BmsCore_UptimeMs());
    if (answer != BMS_TLM_OK)
    {
        BmsCurrentCal_Drop();
    }

    return answer;
}

#if BMS_PACK_GAIN_CAL_ENABLED
/**
 * @brief Command 0x22: PACK pin gain calibration status, start, or return to the factory trim.
 *
 * The result is staged like any configuration field: 0x1A 1 submits it and SW1 confirms it.
 */
static uint8_t BmsTlm_PackCalCommand(const uint8_t *cmd)
{
    uint16_t refMv = (uint16_t)((uint16_t)cmd[2] | ((uint16_t)cmd[3] << 8));
    uint32_t packMvValue = telemetrySample.packMv;
    uint32_t error = (refMv > packMvValue) ? (refMv - packMvValue) : (packMvValue - refMv);

    if ((cmd[1] > BMS_TLM_PACK_CAL_FACTORY) || ((cmd[1] != BMS_TLM_PACK_CAL_START) && (refMv != 0u)))
    {
        return BMS_TLM_ERR_RANGE;
    }

    if (cmd[1] == BMS_TLM_PACK_CAL_STATUS)
    {
        return BMS_TLM_OK;
    }

    if ((BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_NONE) || (BmsConfig_Awaiting() == true))
    {
        return (uint8_t)BMS_CFG_ERR_STATE;
    }

    if (cmd[1] == BMS_TLM_PACK_CAL_FACTORY)
    {
        bmsTlm_packCalState = BMS_TLM_PACK_CAL_STAGED;
        return (uint8_t)BmsConfig_StagePackGain(0u, BmsCore_UptimeMs());
    }

    if ((refMv == 0u) || ((error * BMS_TLM_PACK_CAL_SPAN) > packMvValue))
    {
        return BMS_TLM_ERR_RANGE; /* wrong reading typed in, or PACK is not connected */
    }

    if (BmsAfe_StartPackCal() == false)
    {
        return (uint8_t)BMS_CFG_ERR_STATE;
    }

    bmsTlm_packCalRefMv = refMv;
    bmsTlm_packCalCounts = 0u;
    bmsTlm_packCalSinceMs = BmsCore_UptimeMs();
    bmsTlm_packCalState = BMS_TLM_PACK_CAL_MEASURING;

    return BMS_TLM_OK;
}

/**
 * @brief Stage the new gain once the raw counts are in (scheduler task, BLE context).
 */
static void BmsTlm_StepPackCal(uint32_t nowMs, bool connected)
{
    uint16_t gain = 0u;
    BmsAfe_PackCal result;

    if (bmsTlm_packCalState != BMS_TLM_PACK_CAL_MEASURING)
    {
        BmsConfig_Status cfg;

        BmsConfig_GetStatus(&cfg, nowMs);
        if ((bmsTlm_packCalState == BMS_TLM_PACK_CAL_STAGED) && (cfg.state == (uint8_t)BMS_CFG_IDLE))
        {
            bmsTlm_packCalState = BMS_TLM_PACK_CAL_IDLE; /* saved, discarded or expired */
        }
        return;
    }

    result = BmsAfe_PackCalResult(bmsTlm_packCalRefMv, &gain, &bmsTlm_packCalCounts);
    if ((result == BMS_AFE_PACK_CAL_DONE) && (connected == true) &&
        (BmsTlm_ConfigWindow() != BMS_TLM_CFG_WINDOW_NONE) && (BmsConfig_StagePackGain(gain, nowMs) == BMS_CFG_OK))
    {
        bmsTlm_packCalState = BMS_TLM_PACK_CAL_STAGED;
    }
    else if ((result != BMS_AFE_PACK_CAL_BUSY) || (connected == false) ||
             ((nowMs - bmsTlm_packCalSinceMs) >= BMS_TLM_PACK_CAL_TIMEOUT_MS))
    {
        bmsTlm_packCalState = BMS_TLM_PACK_CAL_FAILED;
    }
    else
    {
        /* still measuring */
    }
}
#endif

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
static uint8_t BmsTlm_TestCommand(const uint8_t *cmd)
{
    switch (cmd[1])
    {
        case BMS_TLM_TEST_SW1_CFG:
            if ((cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }
            if ((BmsConfig_Awaiting() == false) && (bmsTlm_thrPending == false))
            {
                return (uint8_t)BMS_CFG_ERR_STATE;
            }
            return BmsCore_TriggerSw1Confirm() ? BMS_TLM_OK : (uint8_t)BMS_CFG_ERR_STATE;

        case BMS_TLM_TEST_SOC:
            if ((cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }
#if BMS_SOC_DISPLAY_UART
            return BmsSocDisplay_TriggerTest(BmsCore_UptimeMs()) ? BMS_TLM_OK : (uint8_t)BMS_CFG_ERR_DISABLED;
#else
            return (uint8_t)BMS_CFG_ERR_DISABLED;
#endif

        default:
            return BMS_TLM_ERR_COMMAND;
    }
}
#endif

/**
 * @brief Handle two-step SW1-confirmed whole cycle counter reset (0x1C ARM -> RST).
 *
 * @param[in] cmd  4-byte GATT command buffer holding "ARM" or "RST".
 *
 * @return BMS_TLM_OK if armed or persisted; error code otherwise.
 */
static uint8_t BmsTlm_CycleReset(const uint8_t *cmd)
{
    uint32_t now = BmsCore_UptimeMs();
    uint32_t pressMs;
    uint32_t presses = BmsCore_ButtonPresses(&pressMs);
    /* Step 1: Arm cycle reset only while no BmsConfig confirmation is already waiting. */
    if ((cmd[1] == (uint8_t)'A') && (cmd[2] == (uint8_t)'R') && (cmd[3] == (uint8_t)'M') && !BmsConfig_Awaiting())
    {
        cycleResetStartedMs = now;
        cycleResetPresses = presses;
        cycleResetArmed = true;
        return BMS_TLM_OK;
    }
    if ((cmd[1] != (uint8_t)'R') || (cmd[2] != (uint8_t)'S') || (cmd[3] != (uint8_t)'T'))
    {
        return BMS_TLM_ERR_RANGE;
    }
    /* Step 2: Confirm RST only if SW1 pressed AFTER arming and held >= 3 s within 12 s. */
    bool confirmed = cycleResetArmed && !BmsConfig_Awaiting() && now - cycleResetStartedMs <= BMS_CFG_CONFIRM_MS &&
                     presses != cycleResetPresses && pressMs - cycleResetStartedMs <= BMS_CFG_CONFIRM_MS &&
                     BmsCore_ButtonSeconds() >= BMS_CFG_CONFIRM_HOLD_S;
    cycleResetArmed = false;
    if (!confirmed)
    {
        return BMS_CFG_ERR_STATE;
    }
    if (BmsUsage_ResetCycles(BmsModels_TotalCycles()) == false)
    {
        return BMS_TLM_ERR_NVM;
    }
    BmsModels_ClearCycleProgress();
    return BMS_TLM_OK;
}

/**
 * @brief Dispatch one validated GATT command write (0xFFF3) into BMS subsystems.
 *
 * @param[in] cmd  Command bytes buffered by BmsTlm_WriteAttr() (bmsTlm_cmdValue).
 * @param[in] len  Verified command payload length.
 *
 * @return ACK status byte written into 0xA6[3] (0 = OK).
 */
/**
 * @brief Handle 0x20 custom 21-point OCV table writes (pages 0..2), NVM save (0x03), and readback (0x10).
 */
static uint8_t BmsTlm_CustomOcvCommand(const uint8_t *cmd, uint16_t len)
{
    uint8_t sub = cmd[1];
    bmsTlm_ocvLastSub = sub;

    if (sub <= 2u)
    {
        uint8_t count = (sub == 2u) ? 5u : 8u;
        uint8_t offset = (uint8_t)(sub * 8u);
        uint8_t i;
        uint16_t page[8];

        if ((len < (uint16_t)(4u + (2u * count))) || (cmd[2] != count) || (cmd[3] != 0u))
        {
            return BMS_TLM_ERR_RANGE;
        }
        if (BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_NONE)
        {
            return (uint8_t)BMS_CFG_ERR_STATE;
        }

        for (i = 0u; i < count; i++)
        {
            uint16_t mv = (uint16_t)cmd[4u + (2u * i)] | ((uint16_t)cmd[5u + (2u * i)] << 8);
            if ((mv < BMS_OCV_CUSTOM_MIN_MV) || (mv > BMS_OCV_CUSTOM_MAX_MV))
            {
                return BMS_TLM_ERR_RANGE;
            }
            page[i] = mv;
        }

        for (i = 0u; i < count; i++)
        {
            bmsTlm_ocvBuf[offset + i] = page[i];
        }
        bmsTlm_ocvPageMask |= (uint8_t)(1u << sub);
        return BMS_TLM_OK;
    }

    if ((len != BMS_TLM_CMD_LEN) || (cmd[2] != 0u) || (cmd[3] != 0u))
    {
        return BMS_TLM_ERR_RANGE;
    }

    if (sub == BMS_TLM_CUSTOM_OCV_SAVE)
    {
        BmsConfig_Answer ans;

        if ((BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_NONE) || (bmsTlm_ocvPageMask != 0x07u))
        {
            return (uint8_t)BMS_CFG_ERR_STATE;
        }
        if (BmsOcv_IsValidCustom(bmsTlm_ocvBuf) == false)
        {
            return BMS_TLM_ERR_RANGE;
        }

        ans = BmsConfig_SaveCustomOcv(bmsTlm_ocvBuf);
        if (ans != BMS_CFG_OK)
        {
            return (uint8_t)ans; /* BMS_CFG_ERR_NVM is the wire error 4. */
        }

        (void)BmsOcv_SetCustom(bmsTlm_ocvBuf);
        BmsModels_NotifyOcvUpdated();
        bmsTlm_ocvPageMask = 0u;
        return BMS_TLM_OK;
    }

    if (sub == BMS_TLM_CUSTOM_OCV_READ)
    {
        bmsTlm_ocvSending = true;
        bmsTlm_ocvPart = 0u;
        return BMS_TLM_OK;
    }

    return BMS_TLM_ERR_ID;
}

static bool BmsTlm_PasswordMatches(const char *stored, const uint8_t *input, uint8_t len)
{
    uint8_t storedLen = 0u;
    uint8_t diff;
    uint8_t idx;

    while ((storedLen < BMS_TLM_PW_MAX_LEN) && (stored[storedLen] != '\0'))
    {
        storedLen++;
    }

    diff = (uint8_t)(storedLen ^ len);
    for (idx = 0u; idx < BMS_TLM_PW_MAX_LEN; idx++)
    {
        uint8_t a = (idx < storedLen) ? (uint8_t)stored[idx] : 0u;
        uint8_t b = (idx < len) ? input[idx] : 0u;
        diff |= (uint8_t)(a ^ b);
    }

    return (diff == 0u);
}

static uint8_t BmsTlm_DefaultsCommand(const uint8_t *cmd, uint16_t len)
{
    BmsThresholds candidate;
    uint32_t nowMs = BmsCore_UptimeMs();

    if ((len < BMS_TLM_CMD_LEN) || (cmd[3] > BMS_TLM_PW_MAX_LEN) || (len != (uint16_t)(BMS_TLM_CMD_LEN + cmd[3])))
    {
        return BMS_TLM_ERR_LENGTH;
    }

    if (bmsTlm_pwLocked == true)
    {
        if ((uint32_t)(nowMs - bmsTlm_pwLockSinceMs) < BMS_TLM_PW_LOCK_MS)
        {
            return BMS_TLM_ERR_LOCKED;
        }
        bmsTlm_pwLocked = false;
        bmsTlm_pwFails = 0u;
    }

    if (BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_NONE)
    {
        return (uint8_t)BMS_CFG_ERR_STATE;
    }

    if (BmsTlm_PasswordMatches(BmsConfig_Password(), &cmd[4], cmd[3]) == false)
    {
        bmsTlm_pwFails++;
        if (bmsTlm_pwFails >= BMS_TLM_PW_MAX_TRIES)
        {
            bmsTlm_pwLocked = true;
            bmsTlm_pwLockSinceMs = nowMs;
        }
        return BMS_TLM_ERR_PASSWORD;
    }

    bmsTlm_pwFails = 0u;
    BmsThresholds_Defaults(&candidate);
    return BmsTlm_StageThresholds(&candidate);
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

        if (BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_NONE) /* configuration only in Standby */
        {
            return (uint8_t)BMS_CFG_ERR_STATE;
        }

        return (uint8_t)BmsConfig_Write(cmd[1], cmd[2], &cmd[4], cmd[3], BmsCore_UptimeMs());
    }

    if (cmd[0] == BMS_TLM_CMD_DEFAULTS)
    {
        return BmsTlm_DefaultsCommand(cmd, len);
    }

    if (cmd[0] == BMS_TLM_CMD_CUSTOM_OCV)
    {
        return BmsTlm_CustomOcvCommand(cmd, len);
    }

    if ((cmd[0] == BMS_TLM_CMD_CUR_CAL) && (cmd[1] == BMS_TLM_CUR_CAL_POINT))
    {
        return (len == BMS_TLM_CUR_CAL_POINT_LEN) ? BmsTlm_CurrentCalCommand(cmd) : BMS_TLM_ERR_LENGTH;
    }

    if (len != BMS_TLM_CMD_LEN) /* all remaining commands are exactly 4 bytes */
    {
        return BMS_TLM_ERR_LENGTH;
    }

    switch (cmd[0])
    {
        case BMS_TLM_READ_TIME: /* the clock goes out in the ACK */
            return BMS_TLM_OK;
        case BMS_TLM_CMD_READ_THR: /* 0xA4, 0xA5, and 0xB5 follow the ACK */
            bmsTlm_sendThr = true;
            bmsTlm_thrIndex = 0u;

            return BMS_TLM_OK;

        case BMS_TLM_CMD_SET_THR: /* 0x11 id lo hi: staged, saved in Configuration confirmation */
            candidate = (bmsTlm_thrPending == true) ? bmsTlm_pendingThr : bmsTlm_thresholds;
            field = BmsTlm_Field(&candidate, cmd[1]);

            if (field == NULL) /* id above 11 */
            {
                return BMS_TLM_ERR_ID;
            }

            if (BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_NONE) /* thresholds only in Standby */
            {
                return (uint8_t)BMS_CFG_ERR_STATE;
            }

            *field = (uint16_t)((uint16_t)cmd[2] | ((uint16_t)cmd[3] << 8)); /* little endian value */
            BmsTlm_SyncPackForField(&candidate, cmd[1]);
            return BmsTlm_StageThresholds(&candidate);

        case BMS_TLM_CMD_FAULT_LOG:
            /* 0x16 age 0 0: age 0 newest .. 254, or 0xFF for the summary only.
             * 0x16 ageLo ageHi 1: any age. */
            if ((cmd[3] > BMS_TLM_LOG_LONG) || ((cmd[3] == 0u) && (cmd[2] != 0u)) ||
                ((((uint32_t)cmd[2] << 8) | cmd[1]) >= BMS_FAULT_LOG_DEPTH))
            {
                return BMS_TLM_ERR_RANGE;
            }

            BmsTlm_StopLog(); /* a newer request replaces a read-out in progress */

            if ((cmd[1] == BMS_TLM_LOG_SUMMARY) && (cmd[3] == 0u))
            {
                BmsFaultLog_ResetView();
            }
            else /* a record: three 0xAC frames follow the ACK */
            {
                bmsTlm_logAge = cmd[1];
                bmsTlm_logPart = 0u;
                bmsTlm_logRecord =
                    BmsFaultLog_Read((uint16_t)(((uint16_t)cmd[2] << 8) | cmd[1])); /* NULL: one "none" frame */
                bmsTlm_logSending = true;
            }

            return BMS_TLM_OK;

        case BMS_TLM_CMD_FLIGHT_LOG:
            /* 0x21 age 0 0: flight logs disabled; 0xFF still returns status ACK with byte 13 = 1 (off). */
            if (((cmd[1] >= BMS_TLM_FLIGHT_DEPTH_OFF) && (cmd[1] != BMS_TLM_FLIGHT_SUMMARY)) || (cmd[2] != 0u) ||
                (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            if (cmd[1] != BMS_TLM_FLIGHT_SUMMARY)
            {
                return BMS_TLM_ERR_DISABLED;
            }
            /* Flight logs disabled and commented out:
            bmsTlm_flightSending = false;
            bmsTlm_flightValid   = false;
            if (cmd[1] != BMS_TLM_FLIGHT_SUMMARY)
            {
                if (BmsConfig_Live()->flightLogEnabled == 0u)
                {
                    return BMS_TLM_ERR_DISABLED;
                }
                bmsTlm_flightAge     = cmd[1];
                bmsTlm_flightPart    = 0u;
                bmsTlm_flightValid   = BmsFlightLog_Read(cmd[1], &bmsTlm_flightRec);
                bmsTlm_flightSending = true;
            }
            */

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

        case 0x1Cu:
            return BmsTlm_CycleReset(cmd);

        case BMS_TLM_CMD_CFG_COMMIT:
            cycleResetArmed = false;
            /* 0x1A 1 0 0 submit (then hold SW1 3 s), 0x1A 0 0 0 discard. */
            if ((cmd[1] > 1u) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            if (cmd[1] == 0u) /* discard: the record and any staged thresholds */
            {
                BmsConfig_Discard();
                bmsTlm_thrPending = false;
                bmsTlm_ocvPageMask = 0u;

                return BMS_TLM_OK;
            }

            if (BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_NONE) /* configuration only in Standby */
            {
                return (uint8_t)BMS_CFG_ERR_STATE;
            }

            return (uint8_t)BmsConfig_Submit((bmsTlm_thrPending == true) ? &bmsTlm_pendingThr : &bmsTlm_thresholds,
                                             BmsCore_UptimeMs());

        case BMS_TLM_CMD_CUR_CAL:
            return BmsTlm_CurrentCalCommand(cmd);

#if BMS_PACK_GAIN_CAL_ENABLED
        case BMS_TLM_CMD_PACK_CAL:
            return BmsTlm_PackCalCommand(cmd);
#endif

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

        case BMS_TLM_CMD_FIND:
            /* Exactly 0x1D 1|0 0 0: start (or restart) / stop the find window, any state. */
            if ((cmd[1] > 1u) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            if (cmd[1] == 1u)
            {
                BmsFind_Start(BMS_FIND_SRC_COMMAND, BmsCore_UptimeMs());
            }
            else
            {
                BmsFind_Stop(BmsCore_UptimeMs());
            }

            return BMS_TLM_OK;

        case BMS_TLM_CMD_BUZZER:
            /* Exactly 0x24 1|0 0 0, in any state. */
            if ((cmd[1] > 1u) || (cmd[2] != 0u) || (cmd[3] != 0u))
            {
                return BMS_TLM_ERR_RANGE;
            }

            BmsBuzzer_SetEnabled(cmd[1] == 1u);
            return BMS_TLM_OK;

        case BMS_TLM_CMD_TEST:
            if (cmd[1] == BMS_TLM_STORAGE)
            {
                return BmsTlm_StorageCommand(cmd);
            }
#if (BMS_SW1_TEST_CMD_ENABLED == 1)
            return BmsTlm_TestCommand(cmd);
#else
            return BMS_TLM_ERR_COMMAND;
#endif

        default: /* unknown command id */
            return BMS_TLM_ERR_COMMAND;
    }
}

/*============================================================================*/
/*                             GATT CALLBACKS                                 */
/*============================================================================*/

/**
 * @brief GATT read callback: return latest 20-byte telemetry frame from characteristic 0xFFF4.
 *
 * @param[in]  connHandle  Active BLE connection handle (unused on single link).
 * @param[in]  pAttr       GATT attribute descriptor being read.
 * @param[out] pValue      Destination ATT response buffer.
 * @param[out] pLen        Actual byte count written (capped at maxLen).
 * @param[in]  offset      Requested read offset (must be 0; frames fit in one MTU).
 * @param[in]  maxLen      Caller buffer capacity.
 * @param[in]  method      ATT read opcode method (unused).
 *
 * @return SUCCESS on 0xFFF4 hit, ATT_ERR_ATTR_NOT_LONG if offset > 0, else ATT_ERR_ATTR_NOT_FOUND.
 */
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

/**
 * @brief GATT write callback: handle 0xFFF4 CCC enable/disable or queue validated 0xFFF5 command.
 *
 * @param[in] connHandle  Active BLE connection handle.
 * @param[in] pAttr       Target GATT attribute (CCC descriptor or 0xFFF5 command).
 * @param[in] pValue      Incoming write payload bytes.
 * @param[in] len         Incoming payload length.
 * @param[in] offset      Prepared write offset (non-zero rejected).
 * @param[in] method      ATT write method (unused).
 *
 * @return SUCCESS when processed/queued, or ATT/blePending error code if invalid/busy.
 */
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

        if (bmsTlm_cmdCount >= BMS_TLM_CMD_QUEUE_SIZE) /* burst buffer full */
        {
            HwiP_restore(key);

            return ATT_ERR_INSUFFICIENT_RESOURCES;
        }

        (void)memcpy(bmsTlm_cmdQueue[bmsTlm_cmdTail].data, pValue, len); /* len <= 20 */
        bmsTlm_cmdQueue[bmsTlm_cmdTail].len = len;
        bmsTlm_cmdQueue[bmsTlm_cmdTail].owner = connHandle;
        bmsTlm_cmdTail = (uint8_t)((bmsTlm_cmdTail + 1u) % BMS_TLM_CMD_QUEUE_SIZE);
        bmsTlm_cmdCount++;
        HwiP_restore(key);

        return SUCCESS;
    }

    return ATT_ERR_ATTR_NOT_FOUND; /* not ours */
}

static const gattServiceCBs_t bmsTlm_cbs = {BmsTlm_ReadAttr, BmsTlm_WriteAttr, NULL}; /* no authorization callback */

/*============================================================================*/
/*                                  TIMER                                     */
/*============================================================================*/

/* Every 100 ms awake (2000 ms low power), BLE task: task-only BMS work, then one frame. */
/**
 * @brief Apply live storage delay and balancing thresholds to the core engine.
 */
static void BmsTlm_ApplyStorage(bool pushAfe)
{
    const BmsConfig *cfg = BmsConfig_Live();
    BmsCore_SetBalanceThresholds(cfg->activeStartMv, cfg->activeStopMv, cfg->passiveStopMv);
    BmsCore_SetLevelling(cfg->balStartMv, cfg->balStopMv);
    BmsCore_SetStorage(cfg->autoStorageMinutes, cfg->storageMv, cfg->balMinCellMv);
    if (pushAfe == true)
    {
        BmsAfe_SetTiming(cfg->protRecoveryMs, cfg->otDelayMs);
        BmsAfe_SetShunt(cfg->shuntUohmX10);
#if BMS_PACK_GAIN_CAL_ENABLED
        BmsAfe_SetPackGain(BmsConfig_PackGain(false));
#endif
    }
    BmsCore_SetTempDelay(cfg->otDelayMs);          /* an open or shorted thermistor */
    BmsCore_SetRecoveryDelay(cfg->protRecoveryMs); /* exact COV/CUV software recovery delay */
    BmsCore_SetVoltageOffsets(cfg->cellOffsetMv, BMS_CFG_CELLS, cfg->packOffsetMv);
    BmsCore_SetNtcConfig(cfg->ntcOffsetC, BMS_CFG_NTCS, BmsConfig_NtcMask(cfg->ntcEnabledMask));
    BmsCore_SetWarnLimits(cfg->covWarnMv, cfg->cuvWarnMv, cfg->otWarnDc, cfg->utWarnDc, cfg->povWarn10mV,
                          cfg->puvWarn10mV, cfg->warnDetectMs, cfg->warnRecoveryMs);
    BmsModels_SetChemistry(cfg->chemistry);
    BmsModels_SetPack(cfg->capacityMah, cfg->cellIrMilliOhm);
#if BMS_TLM_MEDIAN_FILTER_ENABLED
    BmsTlm_CellFilterInit(&displayFilter); /* reflect updated cell trims immediately */
#endif
}

/**
 * @brief Set the common 2-byte telemetry frame header [type, setSeq].
 *
 * @param[in] type  Frame type identifier byte.
 */
static void BmsTlm_BeginFrame(uint8_t type)
{
    bmsTlm_dataValue[0] = type;
    bmsTlm_dataValue[1] = bmsTlm_setSeq;
}

static void BmsTlm_PackLogSummary(uint8_t *out)
{
    BmsFaultLog_Summary summary;
    BmsFaultLog_GetSummary(&summary);
    BmsTlm_Put32(&out[0], summary.lastSeq);
    out[4] = (uint8_t)((summary.stored > 255u) ? 255u : summary.stored); /* one byte in older apps */
    out[5] = 255u;
    BmsTlm_Put16(&out[6], summary.writeFailures);
    BmsTlm_Put16(&out[8], summary.stored);
    out[10] = summary.tokens;
    out[11] = summary.status;
    BmsTlm_Put32(&out[12], summary.pendingFaults);
}

/**
 * @brief Populate 0xA6 ACK payload for a processed GATT command in bmsTlm_dataValue.
 */
static void BmsTlm_BuildAckFrame(void)
{
    BmsTlm_CmdItem cmd;
    uintptr_t key;
    uint8_t cmdValue;
    uint8_t status;

    key = HwiP_disable();
    if (bmsTlm_cmdCount == 0u)
    {
        HwiP_restore(key);
        return;
    }
    cmd = bmsTlm_cmdQueue[bmsTlm_cmdHead];
    bmsTlm_cmdHead = (uint8_t)((bmsTlm_cmdHead + 1u) % BMS_TLM_CMD_QUEUE_SIZE);
    bmsTlm_cmdCount--;
    HwiP_restore(key);

    cmdValue = cmd.data[0];
    status = BmsTlm_Command(cmd.data, cmd.len);

    /* Write common [0]=0xA6 header, [1]=setSeq, [2]=cmdId, [3]=result status. */
    BmsTlm_BeginFrame(BMS_TLM_FRAME_ACK);
    bmsTlm_dataValue[2] = cmdValue;
    bmsTlm_dataValue[3] = status;

    /* Pack command-specific metadata into ACK payload bytes [4..19]. */
    if ((cmdValue == BMS_TLM_CMD_FAULT_LOG) && (status == BMS_TLM_OK))
    {
        /* Query live fault-log counters/tokens cleanly from 5_Storage/bms_fault_log.c. */
        BmsTlm_PackLogSummary(&bmsTlm_dataValue[4]);
    }
    else if ((cmdValue == BMS_TLM_CMD_READ_THR) && (status == BMS_TLM_OK))
    {
        bmsTlm_dataValue[4] = 3u; /* 0xA4, 0xA5, and 0xB5 follow */
    }
    else if (cmdValue == BMS_TLM_CMD_CFG_READ)
    {
        /* Query live configuration record state, sequence, CRC16, and confirmation countdown. */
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
        bmsTlm_dataValue[17] = 1u; /* 0x12 always needs a password: its own or the default */
        bmsTlm_dataValue[18] = (uint8_t)BMS_CFG_SHUNT_CAL_ENABLE;
        bmsTlm_dataValue[19] = (uint8_t)BMS_CFG_VERSION;
    }
    else if ((cmdValue == BMS_TLM_CMD_INFO) && (status == BMS_TLM_OK))
    {
        /* Return FW version, protocol rev, AFE ID/cellMap, CRCs, and engine state. */
        bmsTlm_dataValue[4] = (uint8_t)BMS_FW_VERSION_MAJOR;
        bmsTlm_dataValue[5] = (uint8_t)BMS_FW_VERSION_MINOR;
        bmsTlm_dataValue[6] = (uint8_t)BMS_FW_VERSION_PATCH;
#if defined(OAD_CFG) && defined(OAD_DUAL_IMAGE)
        OAD_GetRunningVersion(&bmsTlm_dataValue[4]);
#endif
        bmsTlm_dataValue[7] = (uint8_t)BMS_TLM_PROTOCOL;
        BmsTlm_Put16(&bmsTlm_dataValue[8], telemetrySample.deviceNumber);
        BmsTlm_Put16(&bmsTlm_dataValue[10], bmsTlm_thresholds.cellMap);
        bmsTlm_dataValue[12] = telemetrySample.configFlags;
        bmsTlm_dataValue[13] = telemetrySample.reg12Config;
        BmsTlm_Put16(&bmsTlm_dataValue[14], telemetrySample.appliedCrc);
        BmsTlm_Put16(&bmsTlm_dataValue[16], bmsTlm_storedCrc);
        bmsTlm_dataValue[18] = (uint8_t)bmsTlm_source;
        bmsTlm_dataValue[19] = telemetrySample.state;
    }
    else if ((cmdValue == BMS_TLM_SYNC_TIME) || (cmdValue == BMS_TLM_READ_TIME))
    {
        /* Return synchronized 64-bit Unix epoch seconds (0 if unsynchronized). */
        uint64_t epoch = BmsUsage_Epoch();
        BmsTlm_Put32(&bmsTlm_dataValue[4], (uint32_t)epoch);
        BmsTlm_Put32(&bmsTlm_dataValue[8], (uint32_t)(epoch >> 32));
    }
    else if (cmdValue == BMS_TLM_CMD_CUSTOM_OCV)
    {
        uint16_t tmp[BMS_OCV_CUSTOM_POINTS];
        bmsTlm_dataValue[4] = bmsTlm_ocvLastSub;
        bmsTlm_dataValue[5] = bmsTlm_ocvPageMask;
        bmsTlm_dataValue[6] = BmsConfig_GetCustomOcv(tmp) ? 1u : 0u;
        bmsTlm_dataValue[7] = (uint8_t)BmsOcv_ActiveCurve();
        bmsTlm_dataValue[8] = ((bmsTlm_ocvLastSub == BMS_TLM_CUSTOM_OCV_READ) && (status == BMS_TLM_OK)) ? 3u : 0u;
    }
    else if ((cmdValue == BMS_TLM_CMD_TEST) && (cmd.data[1] == BMS_TLM_STORAGE))
    {
        bmsTlm_dataValue[4] = bmsTlm_storageAnswer;
        BmsTlm_Put16(&bmsTlm_dataValue[5], BmsCore_StorageTarget());
    }
    else if (cmdValue == BMS_TLM_CMD_CUR_CAL)
    {
        uint16_t live = BmsConfig_Live()->shuntUohmX10;
        int16_t raw = 0;
        int16_t real = 0;

        if ((cmd.data[1] == BMS_TLM_CUR_CAL_READ) && (status == BMS_TLM_OK))
        {
            (void)BmsCurrentCal_GetPoint(cmd.data[2], &raw, &real);
        }
        bmsTlm_dataValue[4] = (uint8_t)BmsCurrentCal_GetState();
        bmsTlm_dataValue[5] = BmsCurrentCal_Count(live);
        bmsTlm_dataValue[6] = BMS_CURRENT_CAL_POINTS;
        bmsTlm_dataValue[7] = bmsTlm_curCalBad;
        BmsTlm_Put16(&bmsTlm_dataValue[8], live);
        BmsTlm_Put16(&bmsTlm_dataValue[10], BmsConfig_View(true)->shuntUohmX10);
        BmsTlm_Put16(&bmsTlm_dataValue[12], (uint16_t)raw);
        BmsTlm_Put16(&bmsTlm_dataValue[14], (uint16_t)real);
    }
#if BMS_PACK_GAIN_CAL_ENABLED
    else if (cmdValue == BMS_TLM_CMD_PACK_CAL)
    {
        bmsTlm_dataValue[4] = bmsTlm_packCalState;
        BmsTlm_Put16(&bmsTlm_dataValue[5], BmsConfig_PackGain(false));
        BmsTlm_Put16(&bmsTlm_dataValue[7], BmsConfig_PackGain(true));
        BmsTlm_Put16(&bmsTlm_dataValue[9], BmsAfe_PackGainUsed());
        BmsTlm_Put16(&bmsTlm_dataValue[11], bmsTlm_packCalCounts);
        BmsTlm_Put32(&bmsTlm_dataValue[13], telemetrySample.packMv);
    }
#endif
    else if ((cmdValue == BMS_TLM_CMD_FLIGHT_LOG) && (status == BMS_TLM_OK))
    {
        /* Flight logs disabled and commented out: always report off (count 0, dummy 0, byte 13 = 1). */
        bmsTlm_dataValue[4] = 0u;
        bmsTlm_dataValue[5] = (uint8_t)BMS_TLM_FLIGHT_DEPTH_OFF;
        bmsTlm_dataValue[6] = (uint8_t)BMS_TLM_FLIGHT_PARTS;
        bmsTlm_dataValue[7] = (uint8_t)BMS_TLM_FLIGHT_REC_SIZE;
        bmsTlm_dataValue[8] = 0u;
        BmsTlm_Put32(&bmsTlm_dataValue[9], 0u);
        bmsTlm_dataValue[13] = 1u; /* 1 = off (2 = on; 0 = legacy firmware treated as on) */
        /*
        bool bFlightOn       = (BmsConfig_Live()->flightLogEnabled != 0u);
        bmsTlm_dataValue[4]  = bFlightOn ? BmsFlightLog_Count() : 0u;
        bmsTlm_dataValue[5]  = (uint8_t)BMS_FLIGHT_LOG_DEPTH;
        bmsTlm_dataValue[6]  = (uint8_t)BMS_TLM_FLIGHT_PARTS;
        bmsTlm_dataValue[7]  = (uint8_t)sizeof(BmsFlightLog_Record);
        bmsTlm_dataValue[8]  = (uint8_t)BMS_FLIGHT_LOG_DUMMY;
        BmsTlm_Put32(&bmsTlm_dataValue[9], BmsFlightLog_LastSeq());
        bmsTlm_dataValue[13] = bFlightOn ? 2u : 1u;
        */
    }

    /* Pop complete; next pending command (if queued in burst) runs on next tick. */
}

/**
 * @brief Populate the next regular or slow telemetry frame into bmsTlm_dataValue.
 */
static bool BmsTlm_AfeConfigPaused(uint32_t nowMs)
{
    uint8_t state = BmsAfe_EngineState();

    if ((state != (uint8_t)BMS_AFE_ST_CONFIG) && (state != (uint8_t)BMS_AFE_ST_VERIFY))
    {
        bmsTlm_cfgPauseActive = false;
        return false;
    }

    if (bmsTlm_cfgPauseActive == false)
    {
        bmsTlm_cfgPauseActive = true;
        bmsTlm_cfgPauseSinceMs = nowMs;
    }

    return (uint32_t)(nowMs - bmsTlm_cfgPauseSinceMs) < BMS_TLM_AFE_CFG_PAUSE_MAX_MS;
}

static bool BmsTlm_BuildNextStreamFrame(uint32_t nowMs)
{
    uint8_t type;

    /* Priority 1: Answer any queued GATT command first with 0xA6 ACK. */
    if (bmsTlm_cmdCount != 0u)
    {
        BmsTlm_BuildAckFrame();
        return true;
    }

    /* Priority 2: Stream 10 parts of BmsConfig (0xAE, masking password bytes). */
    if (bmsTlm_cfgSending == true)
    {
        const uint8_t *record = (const uint8_t *)BmsConfig_View(bmsTlm_cfgStaged);
        uint16_t first = (uint16_t)(16u * bmsTlm_cfgPart);
        uint16_t idx;

        BmsTlm_BeginFrame(BMS_TLM_FRAME_CFG);
        bmsTlm_dataValue[2] = bmsTlm_cfgStaged ? 1u : 0u;
        bmsTlm_dataValue[3] = bmsTlm_cfgPart;

        for (idx = 0u; (idx < 16u) && ((first + idx) < sizeof(BmsConfig)); idx++)
        {
            bool secret = ((first + idx) >= offsetof(BmsConfig, password)) &&
                          ((first + idx) < (offsetof(BmsConfig, password) + BMS_CFG_PASSWORD_LEN));
            bmsTlm_dataValue[4u + idx] = secret ? 0u : record[first + idx];
        }

        bmsTlm_cfgPart++;
        bmsTlm_cfgSending = (bmsTlm_cfgPart < BMS_TLM_CFG_PARTS);
        return true;
    }

    /* Priority 2b: Stream 3 pages of custom 21-point OCV curve (0xB6) after cmd 0x20 0x10. */
    if (bmsTlm_ocvSending == true)
    {
        uint16_t mv[BMS_OCV_CUSTOM_POINTS];
        uint8_t count = (bmsTlm_ocvPart == 2u) ? 5u : 8u;
        uint8_t offset = (uint8_t)(bmsTlm_ocvPart * 8u);
        uint8_t i;

        if (BmsConfig_GetCustomOcv(mv) == false)
        {
            (void)memset(mv, 0, sizeof(mv));
        }

        BmsTlm_BeginFrame(BMS_TLM_FRAME_CUSTOM_OCV);
        bmsTlm_dataValue[2] = bmsTlm_ocvPart;
        bmsTlm_dataValue[3] = count;
        for (i = 0u; i < count; i++)
        {
            BmsTlm_Put16(&bmsTlm_dataValue[4u + (2u * i)], mv[offset + i]);
        }

        bmsTlm_ocvPart++;
        bmsTlm_ocvSending = (bmsTlm_ocvPart < 3u);
        return true;
    }

    /* Priority 3: Transmit 0xAD advertising + recovery health diagnostics after 0x17 ACK. */
    if (bmsTlm_infoDue == true)
    {
        BmsAdv_Stats adv;

        bmsTlm_infoDue = false;
        BmsAdv_GetStats(&adv);
        BmsTlm_BeginFrame(BMS_TLM_FRAME_INFO);
        BmsTlm_Put16(&bmsTlm_dataValue[2], adv.published);
        BmsTlm_Put16(&bmsTlm_dataValue[4], adv.failures);
        BmsTlm_Put16(&bmsTlm_dataValue[6], adv.reenables);
        bmsTlm_dataValue[8] = adv.lastStatus;
        bmsTlm_dataValue[9] = adv.attached;
        bmsTlm_dataValue[10] = (uint8_t)BMS_ADV_FORMAT_VERSION;
        bmsTlm_dataValue[11] = 255u; /* fault log depth, 420, does not fit */
        BmsTlm_Put16(&bmsTlm_dataValue[12], bmsTlm_guard.requests);
        bmsTlm_dataValue[14] = bmsTlm_guard.lastStatus;
        (void)memset(&bmsTlm_dataValue[15], 0, 4u); /* Reserved, no reset history. */
        bmsTlm_dataValue[19] = (uint8_t)(0x80u | (bmsTlm_wdtRunning ? 1u : 0u)
#if (BMS_CFG_SHUNT_CAL_ENABLE == 1)
                                         | 0x04u
#endif
#if (BMS_SW1_TEST_CMD_ENABLED == 1)
                                         | 0x08u
#endif
        );
        return true;
    }

    /* Priority 4: Transmit 3 x 16 B slices (0xAC) of a requested fault log record. */
    if (bmsTlm_logSending == true)
    {
        BmsTlm_BeginFrame(BMS_TLM_FRAME_LOG);
        bmsTlm_dataValue[2] = bmsTlm_logAge;

        if (bmsTlm_logRecord == NULL)
        {
            bmsTlm_dataValue[3] = BMS_TLM_LOG_NONE;
            bmsTlm_logSending = false;
            return true;
        }

        bmsTlm_dataValue[3] = (uint8_t)(BMS_TLM_LOG_PART_ID | bmsTlm_logPart);
        (void)memcpy(&bmsTlm_dataValue[4], (const uint8_t *)bmsTlm_logRecord + (16u * bmsTlm_logPart), 16u);
        bmsTlm_logPart++;
        if (bmsTlm_logPart >= BMS_TLM_LOG_PARTS)
        {
            BmsTlm_StopLog();
        }
        return true;
    }

    /* Priority 4b: Flight logs disabled and commented out (0xB7 frames not emitted).
    if (bmsTlm_flightSending == true)
    {
        uint16_t u16Offset = (uint16_t)(16u * bmsTlm_flightPart);
        uint16_t u16Remain = (u16Offset < sizeof(BmsFlightLog_Record))
                                 ? (uint16_t)(sizeof(BmsFlightLog_Record) - u16Offset)
                                 : 0u;
        uint16_t u16Copy   = (u16Remain > 16u) ? 16u : u16Remain;

        BmsTlm_BeginFrame(BMS_TLM_FRAME_FLIGHT_LOG);
        bmsTlm_dataValue[2] = bmsTlm_flightAge;

        if (bmsTlm_flightValid == false)
        {
            bmsTlm_dataValue[3]  = BMS_TLM_FLIGHT_NONE;
            bmsTlm_flightSending = false;
            return true;
        }

        bmsTlm_dataValue[3] = (uint8_t)(BMS_TLM_FLIGHT_PART_ID | bmsTlm_flightPart);
        (void)memcpy(&bmsTlm_dataValue[4], (const uint8_t *)&bmsTlm_flightRec + u16Offset, u16Copy);
        bmsTlm_flightPart++;
        if (bmsTlm_flightPart >= BMS_TLM_FLIGHT_PARTS)
        {
            bmsTlm_flightSending = false;
            bmsTlm_flightValid   = false;
        }
        return true;
    }
    */

    /* Priority 5: Transmit thresholds group (0xA4, 0xA5, then 0xB5) requested by cmd 0x10. */
    if (bmsTlm_sendThr == true)
    {
        static const uint8_t thrFrames[3] = {BMS_TLM_FRAME_THR_A, BMS_TLM_FRAME_THR_B, BMS_TLM_FRAME_THR_C};
        type = thrFrames[bmsTlm_thrIndex];
        BmsTlm_BeginFrame(type);
        BmsTlm_BuildThresholds(type, bmsTlm_dataValue);
        bmsTlm_thrIndex++;
        if (bmsTlm_thrIndex >= 3u)
        {
            bmsTlm_thrIndex = 0u;
            bmsTlm_sendThr = false;
        }
        return true;
    }

#if BMS_AFE_OTP_PROVISION
    /* Priority 6 (provisioning images only): emit OTP regulator burn status frame 0xAF. */
    if (bmsTlm_otpDue == true)
    {
        BmsAfe_OtpReport otp;
        bmsTlm_otpDue = false;
        BmsAfe_GetOtpReport(&otp);
        BmsTlm_BeginFrame(BMS_TLM_FRAME_OTP);
        bmsTlm_dataValue[2] = otp.mode;
        bmsTlm_dataValue[3] = otp.outcome;
        BmsTlm_Put16(&bmsTlm_dataValue[4], otp.batteryStatus);
        bmsTlm_dataValue[6] = otp.reg0Before;
        bmsTlm_dataValue[7] = otp.reg12Before;
        bmsTlm_dataValue[8] = otp.reg0After;
        bmsTlm_dataValue[9] = otp.reg12After;
        (void)memcpy(&bmsTlm_dataValue[10], otp.check, 3u);
        (void)memcpy(&bmsTlm_dataValue[13], otp.write, 3u);
        bmsTlm_dataValue[16] = (uint8_t)((otp.exitOk ? 1u : 0u) | (otp.liveSent ? 2u : 0u) | (otp.writeSent ? 4u : 0u));
        bmsTlm_dataValue[17] = 0xCDu;
        bmsTlm_dataValue[18] = 0x01u;
        bmsTlm_dataValue[19] = BmsAfe_EngineState();
        return true;
    }
#endif

    /* Pause background streaming while the AFE is inside CONFIG_UPDATE / VERIFY (capped below
     * BmsLinkGuard's 10 s timeout). Priorities 1..5 (ACKs & readbacks) stay live above. */
    if (BmsTlm_AfeConfigPaused(nowMs) == true)
    {
        return false;
    }

    /* Priority 7a: Send the current-sense frame (0xB4), from the reading snapshot.
     * [2..3] CC3 userA, [4..7] CC3 raw counts, [8] userA unit 1..4 (0 unknown),
     * [9..10] shunt uOhm the gain was computed from, [11] cycles since DASTATUS5 was
     * read (0xFF = not yet), [12..19] zero. */
    if (bmsTlm_currentsDue == true)
    {
        uint32_t age = telemetrySample.cycles - telemetrySample.currentsCycle;

        bmsTlm_currentsDue = false;
        BmsTlm_BeginFrame(BMS_TLM_FRAME_CURRENTS);
        BmsTlm_Put16(&bmsTlm_dataValue[2], (uint16_t)telemetrySample.cc3Current);
        BmsTlm_Put32(&bmsTlm_dataValue[4], (uint32_t)telemetrySample.cc3Counts);
        bmsTlm_dataValue[8] = telemetrySample.currentUnit;
        BmsTlm_Put16(&bmsTlm_dataValue[9], BmsAfe_ShuntUohm());
        bmsTlm_dataValue[11] = (telemetrySample.currentsCycle == 0u) ? 0xFFu : ((age > 254u) ? 254u : (uint8_t)age);
        return true;
    }

    /* Priority 7: Send bench coulomb-counter & CHG FET state debug frame (0xB3). */
    if (bmsTlm_benchDue == true)
    {
        bmsTlm_benchDue = false;
        bmsTlm_currentsDue = true;
#if BMS_AFE_OTP_PROVISION
        bmsTlm_otpDue = true;
#endif
        BmsTlm_BeginFrame(0xB3u);
        BmsTlm_Put32(&bmsTlm_dataValue[2], telemetrySample.model.socGained);
        BmsTlm_Put16(&bmsTlm_dataValue[6], (uint16_t)telemetrySample.cc3Current);
        bmsTlm_dataValue[8] = (telemetrySample.currentsCycle != 0u) ? telemetrySample.currentUnit : 0u;
        bmsTlm_dataValue[9] = BmsCore_ChargeHigh();
        {
            BmsCore_ChargeStatus charge;

            BmsCore_GetChargeStatus(&charge);
            bmsTlm_dataValue[10] = charge.cutReasons; /* BMS_CORE_CUT_*: why DIO23 is Low */
            bmsTlm_dataValue[11] = charge.openMask;   /* bit n = NTC n+1 */
            bmsTlm_dataValue[12] = charge.shortMask;
            bmsTlm_dataValue[13] = charge.overMask;
            bmsTlm_dataValue[14] = charge.underMask;
            bmsTlm_dataValue[15] = BmsCore_WarningMask();         /* bits 0..5: COV/CUV/OT/UT/POV/PUV warn */
            bmsTlm_dataValue[16] = BmsBuzzer_Enabled() ? 1u : 2u; /* 0: firmware without the command */
            (void)memset(&bmsTlm_dataValue[17], 0, BMS_TLM_FRAME_LEN - 17u);
        }
        return true;
    }

    /* Priority 8: Send cycle count & capacity integrator diagnostic frame (0xB1). */
    if (bmsTlm_modelCycDue == true)
    {
        float f32CycleCount = (float)BmsUsage_Cycles(BmsModels_TotalCycles());
        bmsTlm_benchDue = true;
        bmsTlm_modelCycDue = false;
        BmsTlm_BeginFrame(BMS_TLM_FRAME_MODEL_CYC);
        (void)memcpy(&bmsTlm_dataValue[2], &f32CycleCount, sizeof(f32CycleCount));
        (void)memcpy(&bmsTlm_dataValue[6], &telemetrySample.model.capacitySum, 4u);
        BmsTlm_Put32(&bmsTlm_dataValue[14], telemetrySample.cycles);
        bmsTlm_dataValue[18] = telemetrySample.model.cycleChartState;
        bmsTlm_dataValue[19] = (uint8_t)(telemetrySample.model.sampleValid ? 1u : 0u);
        return true;
    }

    /* Priority 9: Send active/latched AFE fault bitmap and REG2 live state frame (0xAB). */
    if (bmsTlm_faultMapDue == true)
    {
        BmsFaultLog_Summary summary;
        uint8_t periph = (uint8_t)(bmsTlm_faults | BmsAfe_FaultBits());
        bmsTlm_faultMapDue = false;
        bmsTlm_modelCycDue = true;
        BmsTlm_BeginFrame(0xABu);
        /* The whole map: the peripheral byte (low nibble active, high since boot) is its bits 24..27. */
        BmsTlm_Put32(&bmsTlm_dataValue[2],
                     telemetrySample.activeAfeFaults | ((uint32_t)(periph & 0x0Fu) << BMS_FAULT_PERIPH_SHIFT));
        BmsTlm_Put32(&bmsTlm_dataValue[6],
                     telemetrySample.latchedAfeFaults | ((uint32_t)(periph >> 4) << BMS_FAULT_PERIPH_SHIFT));
        BmsTlm_Put32(&bmsTlm_dataValue[10], telemetrySample.faultSampleCycle);
        bmsTlm_dataValue[14] = telemetrySample.reg2Outcome;
        bmsTlm_dataValue[15] = telemetrySample.reg2Live;
        bmsTlm_dataValue[16] = telemetrySample.reg12Config;
        bmsTlm_dataValue[17] = telemetrySample.reg12Sent;
        BmsFaultLog_GetSummary(&summary);
        BmsTlm_Put16(&bmsTlm_dataValue[18], (uint16_t)summary.lastSeq);
        return true;
    }

    /* Priority 10: Send 6-channel thermistor / die temperature & peripheral fault frame (0xAA). */
    if (bmsTlm_ntcDue == true)
    {
        uint8_t pin;
        bmsTlm_ntcDue = false;
        bmsTlm_faultMapDue = true;
        BmsTlm_BeginFrame(BMS_TLM_FRAME_NTC);
        _Static_assert(BMS_CFG_NTCS == BMS_AFE_NTC_COUNT && BMS_CFG_NTCS == 6u, "0xAA NTC layout");
        for (pin = 0u; pin < BMS_CFG_NTCS; pin++)
        {
            BmsTlm_Put16(&bmsTlm_dataValue[2u + (2u * pin)], (uint16_t)telemetrySample.ntcDc[pin]);
        }
        bmsTlm_dataValue[14] = telemetrySample.ntcMeasured ? BmsConfig_NtcMask(BmsConfig_Live()->ntcEnabledMask) : 0u;
        bmsTlm_dataValue[15] = bmsTlm_faults | BmsAfe_FaultBits();
        BmsTlm_Put32(&bmsTlm_dataValue[16], telemetrySample.cycles);
        return true;
    }

    /* Priority 11: Send SOC percent, Simulink state, storage flag, and uptime frame (0xA9). */
    if (bmsTlm_modelDue == true)
    {
        bmsTlm_modelDue = false;
        bmsTlm_ntcDue = true;
        BmsTlm_BeginFrame(BMS_TLM_FRAME_MODEL);
        bmsTlm_dataValue[2] = telemetrySample.model.socPercent;
        bmsTlm_dataValue[4] = telemetrySample.storageActive ? 12u : telemetrySample.model.batteryState;
        bmsTlm_dataValue[5] = telemetrySample.model.ready;
        BmsTlm_Put32(&bmsTlm_dataValue[6], telemetrySample.cycles);
        BmsTlm_Put16(&bmsTlm_dataValue[10], BmsCore_BalanceMask());
        BmsTlm_Put16(&bmsTlm_dataValue[12], BmsConfig_Live()->storageMv);
        {
            uint16_t confirmed;

            /* [3] 0xB1: [14..15] is what the AFE answered; 0xB0: not answered yet. */
            bmsTlm_dataValue[3] = BmsAfe_BalanceConfirmed(&confirmed) ? 0xB1u : 0xB0u;
            BmsTlm_Put16(&bmsTlm_dataValue[14], confirmed);
        }
        BmsTlm_Put32(&bmsTlm_dataValue[16], BmsUsage_Seconds());
        return true;
    }

    /* Priority 12: After 4 health frames, insert SRAM/FreeRTOS heap watermark frame (0xA8). */
    if (bmsTlm_healthCount >= 4u)
    {
        BmsTlm_BuildMemory();
        bmsTlm_modelDue = true;
        bmsTlm_healthCount = 0u;
        return true;
    }

    /* Fallback while AFE has not yet published a complete cycle: alternate STATUS & HEALTH. */
    if ((bmsTlm_slot == 0u) && (BmsTlm_GetReading() == false))
    {
        if (bmsTlm_liveStatusNext == true)
        {
            BmsAfe_LiveStatus(&telemetrySample);
            BmsTlm_BeginFrame(BMS_TLM_FRAME_STATUS);
            BmsTlm_BuildReading(BMS_TLM_FRAME_STATUS, &telemetrySample, bmsTlm_dataValue);
        }
        else
        {
            BmsTlm_BuildHealth(NULL);
            bmsTlm_healthCount++;
        }
        bmsTlm_liveStatusNext = (bmsTlm_liveStatusNext == false);
        return true;
    }

#if BMS_TLM_MEDIAN_FILTER_ENABLED
    if (bmsTlm_slot == 0u) /* an open cell too: it must show at once, not the last good values */
    {
        BmsTlm_CellFilterPush(&displayFilter, telemetrySample.cycles, telemetrySample.cellMap,
                              telemetrySample.channelMv);
        /* Freeze the display values at slot 0, before frame A1.
         * The history may advance during A2/AF. Their latched values stay put. */
        BmsTlm_CellFilterLatch(&displayFilter, telemetrySample.cellMap);
    }
#endif

    /* Final slot of a 5-frame cycle: send full link/fault health summary (0xA7). */
    if (bmsTlm_slot == (BMS_TLM_SET_SLOTS - 1u))
    {
        BmsTlm_BuildHealth(&telemetrySample);
        bmsTlm_healthCount++;
        bmsTlm_slot = 0u;
        return true;
    }

    /* Normal cycle slots 0..3: step through CELLS_A (0xA1), CELLS_B (0xA2), STATUS (0xA3), STATS (0xAF). */
    switch (bmsTlm_slot)
    {
        case 0u:
            type = BMS_TLM_FRAME_CELLS_A;
            bmsTlm_setSeq++;
            break;
        case 1u:
            type = BMS_TLM_FRAME_CELLS_B;
            break;
        case 2u:
            type = BMS_TLM_FRAME_STATUS;
            break;
        default:
            type = BMS_TLM_FRAME_CELL_STATS;
            break;
    }

    BmsTlm_BeginFrame(type);
    BmsTlm_BuildReading(type, &telemetrySample, bmsTlm_dataValue);
    bmsTlm_slot = (uint8_t)((bmsTlm_slot + 1u) % BMS_TLM_SET_SLOTS);
    return true;
}

/**
 * @brief BLE task, GAP link established: switch to the awake cadence now.
 *
 * Without this the scheduler, still on its 2 s low-power wake, would keep the
 * 2 s telemetry period for up to 2 s after the connection; the new link would
 * see its first frames late. Same task as the scheduler, so no race.
 */
void BmsTelemetry_LinkUp(void)
{
    BmsTelemetry_SyncPowerMode(BmsCore_UptimeMs());
}

/**
 * @brief Scheduler task: synchronize advertising and wake cadence with low-power state.
 */
void BmsTelemetry_SyncPowerMode(uint32_t nowMs)
{
    /* A connected central always gets the awake cadence, even before the core has
     * finished leaving low power (BmsTelemetry_LinkUp runs this at once on connect). */
    bool lowPower = (BmsCore_LowPower() == true) && (linkDB_NumActive() == 0u);

    (void)nowMs;

    /* Skip expensive interval updates if low-power mode did not transition. */
    if (lowPower == bmsTlm_lowPower)
    {
        return;
    }

    /* Scale advertising interval, scheduler standby wake delay, and BLE telemetry rate. */
    bmsTlm_lowPower = lowPower;
    BmsAdv_SetSlow(lowPower);
    BmsSched_SetLowPower(lowPower);

    if (bmsTlm_bleTaskId != 0xFFu)
    {
        BmsSched_SetTaskPeriod(bmsTlm_bleTaskId, lowPower ? BMS_TLM_LP_PERIOD_MS : BMS_TLM_PERIOD_MS);
    }
}

/**
 * @brief Scheduler task: drain AFE fault edges and persist logs after 60 s startup delay.
 */
void BmsTelemetry_ServiceFaultLog(uint32_t nowMs)
{
    const BmsCore_FaultEvent *event;
    uint32_t uptimeS = BmsCore_UptimeSeconds();
    uint32_t ageS;

    (void)nowMs;

    /* Each fault with the reading and the time of the AFE cycle that showed it (captured in RAM only). */
    while ((event = BmsCore_PeekFaultEvent(&ageS)) != NULL)
    {
        BmsFaultLog_Step(event->risen, event->cleared, event->have ? &event->reading : NULL, BmsUsage_Epoch(),
                         (uptimeS > ageS) ? (uptimeS - ageS) : 0u, false, BmsUsage_Cycles(BmsModels_TotalCycles()));
        BmsCore_ReleaseFaultEvent();
    }

    /* Written at once, also while connected (as NVOCMP and OAD do): the power may go next. */
    BmsFaultLog_Step(0u, 0u, NULL, BmsUsage_Epoch(), uptimeS, true, 0u);
}

void BmsTelemetry_SaveBeforeReset(void)
{
    BmsTlm_StopLog(); /* flt_read is reused by Commit/CommitClear; end any mid-flight 0x16 readout cleanly */
    BmsTelemetry_ServiceFaultLog(0u); /* what the core has seen since the last pass */
    BmsFaultLog_SaveNow(BmsUsage_Epoch(), BmsCore_UptimeSeconds());
}

/**
 * @brief Scheduler task: step SW1 configuration confirmation and apply live updates.
 */
void BmsTelemetry_ServiceConfig(uint32_t nowMs)
{
    uint32_t now = BmsCore_UptimeMs();
    bool connected = (linkDB_NumActive() != 0u);
    bool confirming = (BmsTlm_ConfigWindow() == BMS_TLM_CFG_WINDOW_CONFIRM);

    (void)nowMs;

#if BMS_PACK_GAIN_CAL_ENABLED
    BmsTlm_StepPackCal(now, connected);
#endif

    /* The SW1 hold for staged thresholds is also the one for configuration fields written before it
     * but not submitted (0x1A 01): without this they would be dropped without a word. */
    if ((confirming == true) && (bmsTlm_thrPending == true))
    {
        (void)BmsConfig_Submit(&bmsTlm_pendingThr, now); /* refused if nothing is being edited */
    }

    /* Save at most one record per 100 ms tick so two NV writes never stall the BLE task together. */
    if (BmsConfig_Step(now, confirming, connected) == true)
    {
        bool deferAfe = (bmsTlm_thrPending == true);
        BmsCurrentCal_Commit(BmsConfig_Live()->shuntUohmX10);
        BmsTlm_ApplyStorage(deferAfe == false);
        BmsTlm_ApplyName();
        if (deferAfe == true)
        {
            bmsTlm_afeDeferred = true;
        }
        else
        {
            BmsAfe_RequestConfig(&bmsTlm_thresholds); /* push updated recoveryS / otDelayS to AFE */
        }
    }
    /* Staged thresholds: saved and sent to the AFE in Configuration confirmation, else dropped
     * on link loss or after the same window as the record (the chart left Standby). */
    else if (bmsTlm_thrPending == true)
    {
        if ((connected == false) || ((now - bmsTlm_thrPendingMs) >= BMS_CFG_CONFIRM_MS))
        {
            bmsTlm_thrPending = false;
            if (bmsTlm_afeDeferred == true)
            {
                bmsTlm_afeDeferred = false;
                BmsTlm_PushAfeConfig(&bmsTlm_thresholds);
            }
        }
        else if (confirming == true)
        {
            bool pushCfg = bmsTlm_afeDeferred;
            bmsTlm_thrPending = false;
            bmsTlm_afeDeferred = false;
            (void)BmsTlm_Apply(&bmsTlm_pendingThr, pushCfg); /* stored, then applied; 0x10 reads it back */
        }
        else
        {
            /* Standby: the chart is asked below and enters Configuration confirmation. */
        }
    }
    else if (bmsTlm_afeDeferred == true)
    {
        bmsTlm_afeDeferred = false;
        BmsTlm_PushAfeConfig(&bmsTlm_thresholds);
    }

    if (BmsCurrentCal_GetState() == BMS_CURRENT_CAL_STAGED) /* its configuration change expired or was dropped */
    {
        BmsConfig_Status cfg;

        BmsConfig_GetStatus(&cfg, now);
        if (cfg.state == (uint8_t)BMS_CFG_IDLE)
        {
            BmsCurrentCal_Drop();
        }
    }

    /* Ask the chart for Configuration confirmation while anything waits; without the SW1
     * requirement the chart wrapper confirms it in Standby on our behalf. */
    BmsChart_SetConfigRequest((BmsConfig_Awaiting() == true) || (bmsTlm_thrPending == true),
                              BMS_CFG_REQUIRE_SW1_CONFIRM == 0);
}

/**
 * @brief Scheduler task: update advertising, link guard, and GATT telemetry streaming.
 */
void BmsTelemetry_ServiceBle(uint32_t nowMs)
{
    uint32_t rtcMs = SystemRecovery_GetTimeMs();
    bool subscribed;

    (void)nowMs;

    /* Reflect live NV usage storage errors inside the peripheral fault byte. */
    if (BmsUsage_StorageStatus() != 0u)
    {
        bmsTlm_faults |= 0x88u;
    }
    else
    {
        bmsTlm_faults &= (uint8_t)~8u;
    }

    /* Refresh dynamic ADV payload with latest cells/SOC/faults while disconnected. */
    if ((linkDB_NumActive() == 0u) && (bmsTlm_slot == 0u))
    {
        uint8_t advErr = 0u;
        bool have = BmsTlm_GetReading();

        BmsAdv_Service(have ? &telemetrySample : NULL, (uint8_t)(bmsTlm_faults | BmsAfe_FaultBits()),
                       BmsConfig_Live()->capacityMah, false, BmsCore_UptimeMs());

        /* Escalate sustained advertising/radio failures while disconnected to safe MCU recovery. */
        if (BmsAdv_Healthy(&advErr) == false)
        {
            BmsTelemetry_ReportRadioFault(true);
            SystemRecovery_RequestReset(false);
        }
    }

    subscribed = (linkDB_NumActive() != 0u) && (bmsTlm_cfgEntry.connHandle != LINKDB_CONNHANDLE_INVALID) &&
                 ((bmsTlm_cfgEntry.value & GATT_CLIENT_CFG_NOTIFY) != 0u);

    /* Monitor stalled BLE connections and drop wedged links progressively. */
    switch (BmsLinkGuard_Step(&bmsTlm_guard, subscribed, rtcMs))
    {
        case BMS_LINK_ACT_TERMINATE:
            BmsLinkGuard_Result(&bmsTlm_guard, (uint8_t)BLEAppUtil_disconnect(bmsTlm_cfgEntry.connHandle));
            break;

        case BMS_LINK_ACT_DROP_LOCAL:
            BmsLinkGuard_Result(&bmsTlm_guard, (uint8_t)HCI_EXT_DisconnectImmedCmd(bmsTlm_cfgEntry.connHandle));
            break;

        case BMS_LINK_ACT_NONE:
        default:
            break;
    }

    /* Trigger clean MCU self-reset if the BLE controller refuses to release a wedged link. */
    if (SystemRecovery_LinkWedged(linkDB_NumActive() != 0u, BmsLinkGuard_StaleMs(&bmsTlm_guard, rtcMs),
                                  bmsTlm_guard.tries) == true)
    {
        SystemRecovery_RequestReset(false);
    }

    /* Reset stream sequencer while central is unsubscribed, still executing queued commands. */
    if (subscribed == false)
    {
        BmsTlm_ResetStream();
        while (bmsTlm_cmdCount != 0u)
        {
            (void)memset(bmsTlm_dataValue, 0, sizeof(bmsTlm_dataValue));
            BmsTlm_BuildAckFrame();
        }
        return;
    }

    /* Retry an unacknowledged/refused GATT notification before advancing to the next frame. */
    if (bmsTlm_txAttemptsLeft != 0u)
    {
        BmsTlm_Notify();
        return;
    }

    /* Build one fresh 20-byte frame (ACK > slow metadata > cells/stats/health) and transmit. */
#if BMS_TLM_MEDIAN_FILTER_ENABLED
    if (BmsTlm_GetReading() == true)
    {
        BmsTlm_CellFilterPush(&displayFilter, telemetrySample.cycles, telemetrySample.cellMap,
                              telemetrySample.channelMv);
    }
#endif
    (void)memset(bmsTlm_dataValue, 0, sizeof(bmsTlm_dataValue));
    if (BmsTlm_BuildNextStreamFrame(rtcMs) == false)
    {
        return;
    }
    bmsTlm_txAttemptsLeft = BMS_TLM_TX_ATTEMPTS;
    BmsTlm_Notify();
}

/**
 * @brief Record an active or latched BLE / radio fault bit into peripheral faults (0xAA[15]).
 */
void BmsTelemetry_ReportRadioFault(bool active)
{
    /* Guard against concurrent access from BLE task callbacks or GATT context. */
    uintptr_t key = HwiP_disable();

    /* Bit 2 tracks active BLE/radio fault; bit 6 latches any occurrence since boot. */
    if (active == true)
    {
        bmsTlm_faults |= 0x44u;
    }
    else
    {
        bmsTlm_faults &= (uint8_t)~4u;
    }

    /* Re-enable interrupts after updating the peripheral fault status byte. */
    HwiP_restore(key);
}

/**
 * @brief Store the scheduler slot ID assigned to BmsTelemetry_ServiceBle().
 */
void BmsTelemetry_SetBleTaskId(uint8_t taskId)
{
    bmsTlm_bleTaskId = taskId;
}

/**
 * @brief Record whether the hardware watchdog opened successfully for frame 0xAD.
 */
void BmsTelemetry_SetWatchdogActive(bool active)
{
    bmsTlm_wdtRunning = active;
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Register the BMS GATT service (0xFFF0) and apply initial telemetry state.
 */
uint8_t BmsTelemetry_Start(const BmsThresholds *thresholds, BmsThresholds_Source source)
{
    bStatus_t status;

    /* Reject null initialization thresholds cleanly. */
    if (thresholds == NULL)
    {
        return INVALIDPARAMETER;
    }

    /* Push NV custom OCV curve + config parameters into AFE/core, SOC models & GAP. */
    {
        uint16_t custom[BMS_OCV_CUSTOM_POINTS];
        if (BmsConfig_GetCustomOcv(custom) == true)
        {
            (void)BmsOcv_SetCustom(custom);
        }
    }
    BmsTlm_ApplyStorage(true);
    BmsTlm_ApplyName();

    /* Cache thresholds, CRC, and initialize stalled-link recovery monitor. */
    bmsTlm_thresholds = *thresholds;
    bmsTlm_source = source;
    bmsTlm_storedCrc = BmsThresholds_Crc(thresholds);
    BmsLinkGuard_Init(&bmsTlm_guard);

    /* Reset GATT notification CCC descriptor table and register 0xFFF0 service. */
    GATTServApp_InitCharCfg(LINKDB_CONNHANDLE_INVALID, bmsTlm_dataCfg);

    status = GATTServApp_RegisterService(bmsTlm_attrTbl, GATT_NUM_ATTRS(bmsTlm_attrTbl), GATT_MAX_ENCRYPT_KEY_SIZE,
                                         &bmsTlm_cbs);
    return status;
}
