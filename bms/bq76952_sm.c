/**
 * @file  bq76952_sm.c
 * @brief Non-blocking BQ76952 engine (see bq76952_sm.h).
 *
 * Protocol per TI SLUUBY2B (BQ76952 TRM) and SLUAA11 (BQ769x2 Software
 * Development Guide): direct commands are register reads with clock
 * stretching; subcommands write 0x3E/0x3F, then 0x3E is read until it echoes
 * the command (0xFF while busy), then 0x60/0x61 give checksum and length and
 * the data is read from 0x40. RAM writes put address and data at 0x3E and the
 * checksum and length at 0x60/0x61. I2C CRC mode is off (device default).
 *
 * Every wait is a timer state counted in 10 ms ticks, never a delay loop.
 */
#include "bq76952_sm.h"

#include <stddef.h>
#include <string.h>

#include <ti/drivers/GPIO.h>
#include <ti/drivers/dpl/HwiP.h>
#include <ti/drivers/dpl/SemaphoreP.h>
#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(inc/hw_types.h)
#include DeviceFamily_constructPath(inc/hw_memmap.h)
#include DeviceFamily_constructPath(inc/hw_systim.h)
/* clang-format on */
#include "ti_drivers_config.h"

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

#define AFE_I2C_ADDRESS   (0x08u) /* 7-bit, device default */
#define AFE_DEVICE_NUMBER (0x7695u)

#define AFE_CMD_SAFETY_ALERT_A (0x02u) /* 6 bytes: alert/status A, B, C */
#define AFE_CMD_BATTERY_STATUS (0x12u)
#define AFE_CMD_CELL1          (0x14u) /* 32 bytes: VC1..VC16 */
#define AFE_CMD_STACK          (0x34u)
#define AFE_CMD_SUBCMD         (0x3Eu)
#define AFE_CMD_DATA           (0x40u)
#define AFE_CMD_CHECKSUM       (0x60u)
#define AFE_CMD_ALARM_STATUS   (0x62u)
#define AFE_CMD_INT_TEMP       (0x68u)

#define AFE_SUB_DEVICE_NUMBER (0x0001u)
#define AFE_SUB_CONFIG_ENTER  (0x0090u)
#define AFE_SUB_CONFIG_EXIT   (0x0092u)
#define AFE_SUB_SLEEP_ENABLE  (0x0099u) /* TRM 7.3: AFE may enter SLEEP (24..41 uA) */
#define AFE_SUB_SLEEP_DISABLE (0x009Au)
#define AFE_SUB_REG12_CONTROL (0x0098u) /* 1 data byte, REG12 Config layout; RAM only */

#define AFE_BATT_CFGUPDATE     (1u << 0)
#define AFE_BATT_SLEEP_ALLOWED (1u << 2)
#define AFE_BATT_SLEEP         (1u << 15)
#define AFE_BATT_POR           (1u << 3)
#define AFE_BATT_SEC_MASK      (3u << 8)
#define AFE_BATT_SEC_SEALED    (3u << 8)
#define AFE_BATT_SEC_NOT_READY (0u << 8) /* TRM 12.2.16: device has not initialized yet */
#define AFE_BATT_SEC_FULL      (1u << 8)
#define AFE_BATT_SEC_UNSEALED  (2u << 8)

/* REG12 Config / REG12_CONTROL byte (TRM 13.3.2.2): REG2V 7..5, REG2_EN 4,
 * REG1V 3..1, REG1_EN 0; voltage code 6 = 3.3 V. */
#define AFE_DM_REG12_CONFIG (0x9236u)
#define AFE_REG1_MASK       (0x0Fu)
#define AFE_REG1_ON_3V3     (0x0Du)
#define AFE_REG2_EN         (0x10u)
#define AFE_REG2V_MASK      (0xE0u)
#define AFE_REG2V_3V3       (0xC0u)

/* Data memory (TRM SLUUBY2B 13.3). */
#define AFE_DM_SHUT_CELL_MV   (0x923Fu) /* 2 bytes, 0 = off */
#define AFE_DM_SHUT_STACK     (0x9241u) /* 2 bytes, 0 = off */
#define AFE_DM_AUTO_SHUT_MIN  (0x9254u) /* 1 byte,  0 = off */
#define AFE_DM_PROT_A         (0x9261u)
#define AFE_DM_PROT_B         (0x9262u)
#define AFE_DM_PROT_C         (0x9263u)
#define AFE_DM_CUV_THRESHOLD  (0x9275u)
#define AFE_DM_CUV_DELAY      (0x9276u) /* 2 bytes, 3.3 ms units */
#define AFE_DM_COV_THRESHOLD  (0x9278u)
#define AFE_DM_COV_DELAY      (0x9279u) /* 2 bytes, 3.3 ms units */
#define AFE_DM_CUV_HYST       (0x927Bu)
#define AFE_DM_COV_HYST       (0x927Cu)
#define AFE_DM_DA_CONFIG      (0x9303u) /* 1 byte; bit 2 USER_VOLTS_CV: 1 = 10 mV units */
#define AFE_DM_VCELL_MODE     (0x9304u) /* 2 bytes */
#define AFE_DA_USER_VOLTS_CV  (1u << 2)
#define AFE_DM_BALANCE_CONFIG (0x9335u)

#define AFE_PROT_A_COV_CUV (0x0Cu) /* COV | CUV: alarms only, no FETs here */

/* Timing, in 10 ms ticks. */
#define AFE_TICKS_IO_TIMEOUT   (5u)  /* one transaction: 50 ms */
#define AFE_TICKS_CANCEL_GRACE (2u)  /* a cancel must call back by then */
#define AFE_TICKS_SUB_WAIT     (2u)  /* >= 10 ms after a subcommand (TI: 2 ms) */
#define AFE_TICKS_CYCLE        (10u) /* measure every 100 ms */
#define AFE_TICKS_CYCLE_LP                                                                                             \
    (500u) /* low power: every 5 s, the AFE's own SLEEP
                                       * measurement interval (Power:Sleep:Voltage Time) */
#define AFE_TICKS_BACKOFF     (10u)
#define AFE_SLOW_EVERY        (10u) /* safety and die temperature: every 1 s */
#define AFE_ECHO_POLLS        (10u)
#define AFE_CFG_POLLS         (20u)
#define AFE_FAILS_TO_RECOVER  (3u)   /* timeouts/bus errors in a row */
#define AFE_CFG_ATTEMPTS      (3u)   /* then measure unverified, never loop in CONFIG_UPDATE */
#define AFE_TICKS_REG2_EXPIRY (500u) /* a REG2 request not started in 5 s is dropped */

#define AFE_REG2_REQ_NONE (0u)
#define AFE_REG2_REQ_OFF  (1u)
#define AFE_REG2_REQ_ON   (2u)

/* Bus clear (task context, driver closed). */
#define AFE_STUCK_US      (1000u)
#define AFE_CLEAR_HALF_US (5u)
#define AFE_CLEAR_PULSES  (9u)

/*============================================================================*/
/*                                  TYPES                                     */
/*============================================================================*/

typedef enum
{
    AFE_OP_DIRECT_READ = 0, /* read @len bytes from direct command @addr */
    AFE_OP_SUB_CMD,         /* command-only subcommand @addr */
    AFE_OP_SUB_READ,        /* subcommand or data-memory read, @len bytes */
    AFE_OP_RAM_WRITE,       /* data-memory write of @len (1 or 2) bytes */
    AFE_OP_WAIT_CFG,        /* poll Battery Status until CFGUPDATE == @data[0] */
    AFE_OP_DIRECT_WRITE     /* write @len (2) bytes to direct command @addr */
} Afe_OpKind;

typedef struct
{
    uint8_t kind;
    uint8_t len;
    uint16_t addr;
    uint8_t data[2];
} Afe_Op;

typedef enum
{
    AFE_RUN_BUSY = 0,
    AFE_RUN_DONE,
    AFE_RUN_FAILED
} Afe_RunResult;

typedef struct
{
    uint16_t addr;
    uint8_t len;
    uint8_t defaultValue;
    uint8_t setting;
} Afe_Write;

enum
{
    AFE_FIXED,
    AFE_CELL_MAP,
    AFE_CUV_TRIP,
    AFE_CUV_DELAY,
    AFE_CUV_HYST,
    AFE_COV_TRIP,
    AFE_COV_DELAY,
    AFE_COV_HYST,
    AFE_SETTING_COUNT
};

/* The register sequence is identical for CONFIG and VERIFY. Only the seven
 * user-dependent values occupy RAM. */
static const Afe_Write afe_writes[] = {
    {AFE_DM_VCELL_MODE, 2u, 0u, AFE_CELL_MAP},
    {AFE_DM_PROT_A, 1u, AFE_PROT_A_COV_CUV, AFE_FIXED},
    {AFE_DM_PROT_B, 1u, 0u, AFE_FIXED},
    {AFE_DM_PROT_C, 1u, 0u, AFE_FIXED},
    {AFE_DM_CUV_THRESHOLD, 1u, 0u, AFE_CUV_TRIP},
    {AFE_DM_CUV_DELAY, 2u, 0u, AFE_CUV_DELAY},
    {AFE_DM_CUV_HYST, 1u, 0u, AFE_CUV_HYST},
    {AFE_DM_COV_THRESHOLD, 1u, 0u, AFE_COV_TRIP},
    {AFE_DM_COV_DELAY, 2u, 0u, AFE_COV_DELAY},
    {AFE_DM_COV_HYST, 1u, 0u, AFE_COV_HYST},
    {AFE_DM_SHUT_CELL_MV, 2u, 0u, AFE_FIXED},
    {AFE_DM_SHUT_STACK, 2u, 0u, AFE_FIXED},
    {AFE_DM_AUTO_SHUT_MIN, 1u, 0u, AFE_FIXED},
    {AFE_DM_BALANCE_CONFIG, 1u, 0u, AFE_FIXED},
    {0x92FCu, 1u, 0x82u, AFE_FIXED}, /* ALERT open drain, active low */
    {0x92FDu, 1u, 0x07u, AFE_FIXED}, /* TS1 */
    {0x92FEu, 1u, 0x00u, AFE_FIXED}, /* TS2 disabled */
    {0x92FFu, 1u, 0x0Bu, AFE_FIXED}, /* TS3 */
    {0x92FAu, 1u, 0x0Bu, AFE_FIXED}, /* CFETOFF */
    {0x92FBu, 1u, 0x0Bu, AFE_FIXED}, /* DFETOFF */
    {0x9301u, 1u, 0x0Bu, AFE_FIXED}, /* DCHG */
};

#define AFE_WRITE_COUNT (sizeof(afe_writes) / sizeof(afe_writes[0]))

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static I2C_Handle afe_i2c;
static uint_least8_t afe_i2cIndex;
static void (*afe_wakeFn)(void);

/* The transaction is static: after a cancel TI still writes its status. */
static I2C_Transaction afe_txn;
static uint8_t afe_tx[6];
static uint8_t afe_rx[32];
static volatile bool afe_xferDone;
static volatile bool afe_xferOk;
static bool afe_xferPending;
static bool afe_cancelSent;
static uint32_t afe_xferDeadline;

/* Operation runner. */
static Afe_Op afe_op;
static uint8_t afe_phase;
static uint8_t afe_polls;
static uint32_t afe_waitUntil;
static uint8_t afe_checksum;
static uint8_t afe_subLen;

/* Sequencer. */
static BmsAfe_State afe_state;
/* Low nibble active, high nibble seen this boot; byte reads are atomic on M0+. */
static volatile uint8_t afe_faults;

static void Afe_RecordState(BmsAfe_State state)
{
    uint8_t active = (state == BMS_AFE_ST_BACKOFF) ? 1u : (state == BMS_AFE_ST_RECOVER ? 2u : 0u);
    afe_faults = (uint8_t)((afe_faults & 0xf0u) | active | (active << 4));
}

uint8_t BmsAfe_FaultBits(void)
{
    return afe_faults;
}

static uint8_t afe_seq;
static uint8_t afe_opActive;
static uint32_t afe_nextCycle;
static uint32_t afe_backoffUntil;
static BmsAfe_State afe_backoffTo;
static uint8_t afe_failsInRow;
static uint8_t afe_slowCount;
static bool afe_slowCycle;

/* Low power: requested by the BLE task, taken at a cycle boundary. */
static volatile bool afe_lowPowerReq;
static volatile bool afe_readNow; /* ALERT in low power: read at once */
static bool afe_lowPower;
static uint8_t afe_cfgAttempts;
static bool afe_exitOnly; /* settings would not verify: only leave CONFIG_UPDATE */

/* Settings to write, built from the thresholds. */
static uint16_t afe_values[AFE_SETTING_COUNT - 1];
static uint16_t afe_writesCrc;

/* Staged by the BLE task; taken by the engine with interrupts off. */
static BmsThresholds afe_staged;
static volatile bool afe_stagedPending;
static volatile bool afe_recovered;

/* REG2: request written by the BLE task (with interrupts off), taken by the
 * engine. The engine stamps when it first sees a request, for the expiry. */
static volatile uint8_t afe_reg2Request;
/* Fault bits that rose, ORed by the engine, taken by the BLE task. */
static volatile uint32_t afe_faultEdges;
static volatile bool afe_reg2Stamped;
static uint32_t afe_reg2Since;
static bool afe_reg2On; /* the request being carried out */

static BmsAfe_Reading afe_reading;
static BmsAfe_Reading afe_work;
static uint8_t afe_stackUnitMv = 10u; /* DA Configuration default (centivolts) */

/*============================================================================*/
/*                              SMALL HELPERS                                 */
/*============================================================================*/

static uint16_t Afe_U16(const uint8_t *bytes)
{
    return (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
}

static bool Afe_Reached(uint32_t tick, uint32_t when)
{
    return ((int32_t)(tick - when) >= 0);
}

static uint8_t Afe_Clamp(uint32_t value, uint8_t low, uint8_t high)
{
    if (value < low)
    {
        return low;
    }

    if (value > high)
    {
        return high;
    }

    return (uint8_t)value;
}

static uint32_t Afe_NowUs(void)
{
    return HWREG(SYSTIM_BASE + SYSTIM_O_TIME1U);
}

static void Afe_DelayUs(uint32_t us)
{
    uint32_t start = Afe_NowUs();

    while ((Afe_NowUs() - start) < us)
    {
    }
}

/* A failed step inside the REG2 script: report, never retry. Once the data
 * bytes are written, the checksum write may have reached the AFE, so the
 * commanded state is no longer known. */
static void Afe_Reg2Failed(void)
{
    if (afe_state != BMS_AFE_ST_REG2)
    {
        return;
    }

    afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_COMM_ERROR;

    if ((afe_op.kind == (uint8_t)AFE_OP_RAM_WRITE) && (afe_op.addr == AFE_SUB_REG12_CONTROL) && (afe_phase >= 1u))
    {
        afe_work.reg2Live = (uint8_t)BMS_AFE_REG2_LIVE_UNKNOWN;
    }
}

/* Every Battery Status read: an AFE reset returns REG2 to its power-up setting. */
static void Afe_SetBatteryStatus(uint16_t status)
{
    afe_work.batteryStatus = status;

    if (((status & AFE_BATT_POR) != 0u) && (afe_work.reg2Live != (uint8_t)BMS_AFE_REG2_LIVE_POWER_UP))
    {
        afe_work.reg2Live = (uint8_t)BMS_AFE_REG2_LIVE_POWER_UP;
        afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_REVERTED;
    }
}

/*============================================================================*/
/*                          SETTINGS FROM THRESHOLDS                          */
/*============================================================================*/

static uint16_t Afe_WriteValue(const Afe_Write *write)
{
    return write->setting == AFE_FIXED ? write->defaultValue : afe_values[write->setting - 1u];
}

/*
 * Codes per TRM: thresholds and hysteresis in 50.6 mV steps (nearest, as the
 * previous firmware), hysteresis 2..20 steps rounded up so recovery is never
 * earlier than asked; delays in 3.3 ms steps, 1..2047.
 */
static void Afe_BuildWrites(const BmsThresholds *t)
{
    uint32_t cuv = ((uint32_t)t->cuvTripMv * 10u + 253u) / 506u;
    uint32_t cov = ((uint32_t)t->covTripMv * 10u + 253u) / 506u;
    uint32_t cuvHyst = (((uint32_t)t->cuvClearMv - t->cuvTripMv) * 10u + 505u) / 506u;
    uint32_t covHyst = (((uint32_t)t->covTripMv - t->covClearMv) * 10u + 505u) / 506u;
    /* TRM 13.6.1.2: 3.3 ms units with a 6.6 ms offset (1 = 10 ms); 0 disables. */
    uint32_t cuvSteps = ((uint32_t)t->cuvDelayMs * 10u + 16u) / 33u;
    uint32_t covSteps = ((uint32_t)t->covDelayMs * 10u + 16u) / 33u;
    uint16_t cuvDelay = (uint16_t)((cuvSteps <= 3u) ? 1u : ((cuvSteps - 2u > 2047u) ? 2047u : (cuvSteps - 2u)));
    uint16_t covDelay = (uint16_t)((covSteps <= 3u) ? 1u : ((covSteps - 2u > 2047u) ? 2047u : (covSteps - 2u)));

    afe_work.cellMap = t->cellMap;
    afe_values[AFE_CELL_MAP - 1u] = t->cellMap;
    afe_values[AFE_CUV_TRIP - 1u] = Afe_Clamp(cuv, 20u, 80u);
    afe_values[AFE_CUV_DELAY - 1u] = cuvDelay;
    afe_values[AFE_CUV_HYST - 1u] = Afe_Clamp(cuvHyst, 2u, 20u);
    afe_values[AFE_COV_TRIP - 1u] = Afe_Clamp(cov, 20u, 110u);
    afe_values[AFE_COV_DELAY - 1u] = covDelay;
    afe_values[AFE_COV_HYST - 1u] = Afe_Clamp(covHyst, 2u, 20u);
    afe_work.ntcMeasured = false;
    afe_writesCrc = BmsThresholds_Crc(t);
}

/*============================================================================*/
/*                              I2C TRANSPORT                                 */
/*============================================================================*/

/* TI I2C callback (the driver's software interrupt). */
static void Afe_I2cCallback(I2C_Handle handle, I2C_Transaction *transaction, bool ok)
{
    (void)handle;
    (void)transaction;

    afe_xferOk = ok;
    afe_xferDone = true;

    if (afe_wakeFn != NULL)
    {
        afe_wakeFn();
    }
}

static I2C_Handle Afe_OpenDriver(void)
{
    I2C_Params params;

    I2C_Params_init(&params);
    params.bitRate = I2C_100kHz;
    params.transferMode = I2C_MODE_CALLBACK;
    params.transferCallbackFxn = Afe_I2cCallback;

    return I2C_open(afe_i2cIndex, &params);
}

/* @return false if the transfer could not start (the caller fails the op). */
static bool Afe_Start(uint32_t tick, uint8_t txLen, uint8_t rxLen)
{
    int_fast16_t started;

    (void)memset(&afe_txn, 0, sizeof(afe_txn));
    afe_txn.targetAddress = AFE_I2C_ADDRESS;
    afe_txn.writeBuf = afe_tx;
    afe_txn.writeCount = txLen;
    afe_txn.readBuf = afe_rx;
    afe_txn.readCount = rxLen;

    afe_xferDone = false;
    afe_xferOk = false;
    afe_cancelSent = false;
    afe_xferDeadline = tick + AFE_TICKS_IO_TIMEOUT;

    started = I2C_transferTimeout(afe_i2c, &afe_txn, SemaphoreP_NO_WAIT);

    if (started != I2C_STATUS_SUCCESS)
    {
        return false;
    }

    afe_xferPending = true;

    return true;
}

/*
 * Pending transfer: AFE_RUN_DONE when it finished OK, AFE_RUN_FAILED with
 * lastError set, AFE_RUN_BUSY while waiting. A transfer past its deadline is
 * cancelled; a cancel that never calls back hands the driver to the BLE task.
 */
static Afe_RunResult Afe_Poll(uint32_t tick)
{
    if (afe_xferDone == true)
    {
        afe_xferPending = false;

        if ((afe_xferOk == true) && (afe_txn.status == I2C_STATUS_SUCCESS))
        {
            return AFE_RUN_DONE;
        }

        if ((afe_txn.status == I2C_STATUS_ADDR_NACK) || (afe_txn.status == I2C_STATUS_DATA_NACK))
        {
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_NACK;
        }
        else if (afe_cancelSent == true)
        {
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_TIMEOUT;
        }
        else
        {
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_BUS;
        }

        return AFE_RUN_FAILED;
    }

    if ((afe_cancelSent == false) && (Afe_Reached(tick, afe_xferDeadline) == true))
    {
        afe_cancelSent = true;
        afe_xferDeadline = tick + AFE_TICKS_CANCEL_GRACE;
        I2C_cancel(afe_i2c); /* the driver sends STOP and calls back */
    }
    else if ((afe_cancelSent == true) && (Afe_Reached(tick, afe_xferDeadline) == true))
    {
        /* The transaction still belongs to the driver until its callback. */
        afe_work.lastError = (uint8_t)BMS_AFE_ERR_TIMEOUT;

        if (afe_work.readsFailed < UINT32_MAX)
        {
            afe_work.readsFailed++;
        }

        Afe_Reg2Failed();
        Afe_RecordState(BMS_AFE_ST_RECOVER);
        afe_state = BMS_AFE_ST_RECOVER;
        afe_work.state = (uint8_t)BMS_AFE_ST_RECOVER;
        afe_recovered = false;
    }
    else
    {
        /* Still in flight. */
    }

    return AFE_RUN_BUSY;
}

/*============================================================================*/
/*                              OPERATION RUNNER                              */
/*============================================================================*/

static void Afe_Begin(const Afe_Op *op)
{
    afe_op = *op;
    afe_phase = 0u;
    afe_polls = 0u;
    afe_opActive = 1u;
}

static Afe_RunResult Afe_StartOrFail(uint32_t tick, uint8_t txLen, uint8_t rxLen)
{
    if (Afe_Start(tick, txLen, rxLen) == false)
    {
        afe_work.lastError = (uint8_t)BMS_AFE_ERR_BUS;

        return AFE_RUN_FAILED;
    }

    return AFE_RUN_BUSY;
}

/* Subcommand / data-memory address to 0x3E, then any data bytes. */
static uint8_t Afe_FillSubcommand(void)
{
    uint8_t len = 3u;

    afe_tx[0] = AFE_CMD_SUBCMD;
    afe_tx[1] = (uint8_t)afe_op.addr;
    afe_tx[2] = (uint8_t)(afe_op.addr >> 8);

    if (afe_op.kind == (uint8_t)AFE_OP_RAM_WRITE)
    {
        afe_tx[3] = afe_op.data[0];
        afe_tx[4] = afe_op.data[1];
        len = (uint8_t)(3u + afe_op.len);
    }

    return len;
}

/* One call per wake: starts at most one transaction. */
static Afe_RunResult Afe_RunOp(uint32_t tick)
{
    Afe_RunResult io;
    uint8_t sum;
    uint8_t index;

    if (afe_xferPending == true)
    {
        io = Afe_Poll(tick);

        if (io != AFE_RUN_DONE)
        {
            return io;
        }

        /* A transfer finished: act on it. */
        switch (afe_op.kind)
        {
            case AFE_OP_DIRECT_READ:
            case AFE_OP_DIRECT_WRITE:
                return AFE_RUN_DONE;

            case AFE_OP_SUB_CMD:
                afe_phase = 1u;
                afe_waitUntil = tick + 1u;
                break;

            case AFE_OP_RAM_WRITE:
                if (afe_phase == 0u)
                {
                    afe_phase = 1u; /* checksum and length next */
                }
                else
                {
                    afe_phase = 2u;
                    afe_waitUntil = tick + 1u;
                }

                break;

            case AFE_OP_WAIT_CFG:
                if ((((Afe_U16(afe_rx) & AFE_BATT_CFGUPDATE) != 0u) ? 1u : 0u) == afe_op.data[0])
                {
                    return AFE_RUN_DONE;
                }

                if (++afe_polls >= AFE_CFG_POLLS)
                {
                    afe_work.lastError = (uint8_t)BMS_AFE_ERR_CFG_MODE;

                    return AFE_RUN_FAILED;
                }

                afe_waitUntil = tick + 1u;
                afe_phase = 1u;
                break;

            case AFE_OP_SUB_READ:
            default:
                if (afe_phase == 0u)
                {
                    afe_phase = 1u;
                    afe_waitUntil = tick + AFE_TICKS_SUB_WAIT;
                }
                else if (afe_phase == 2u)
                {
                    if (Afe_U16(afe_rx) == afe_op.addr)
                    {
                        afe_phase = 3u; /* echo matches: read checksum and length */
                    }
                    else if (++afe_polls >= AFE_ECHO_POLLS)
                    {
                        afe_work.lastError = (uint8_t)BMS_AFE_ERR_ECHO;

                        return AFE_RUN_FAILED;
                    }
                    else
                    {
                        afe_phase = 1u;
                        afe_waitUntil = tick + 1u;
                    }
                }
                else if (afe_phase == 3u)
                {
                    /* Length counts 0x3E, 0x3F, 0x60 and 0x61 too (TRM 3.2). */
                    afe_subLen = (uint8_t)(afe_rx[1] - 4u);
                    afe_checksum = afe_rx[0]; /* checksum, kept for phase 4 */

                    if ((afe_rx[1] < (uint8_t)(4u + afe_op.len)) || (afe_rx[1] > 36u))
                    {
                        afe_work.lastError = (uint8_t)BMS_AFE_ERR_CHECKSUM;

                        return AFE_RUN_FAILED;
                    }

                    afe_phase = 4u;
                }
                else
                {
                    sum = (uint8_t)((uint8_t)afe_op.addr + (uint8_t)(afe_op.addr >> 8));

                    for (index = 0u; index < afe_subLen; index++)
                    {
                        sum = (uint8_t)(sum + afe_rx[index]);
                    }

                    sum = (uint8_t)~sum;

                    if (sum != afe_checksum)
                    {
                        afe_work.lastError = (uint8_t)BMS_AFE_ERR_CHECKSUM;

                        return AFE_RUN_FAILED;
                    }

                    return AFE_RUN_DONE;
                }

                break;
        }
    }

    /* Nothing in flight (or a sub-step just finished): start the next
     * transaction now, or keep waiting where the protocol needs a pause. */
    switch (afe_op.kind)
    {
        case AFE_OP_DIRECT_READ:
            afe_tx[0] = (uint8_t)afe_op.addr;

            return Afe_StartOrFail(tick, 1u, afe_op.len);

        case AFE_OP_DIRECT_WRITE:
            afe_tx[0] = (uint8_t)afe_op.addr;
            afe_tx[1] = afe_op.data[0];
            afe_tx[2] = afe_op.data[1];

            return Afe_StartOrFail(tick, 3u, 0u);

        case AFE_OP_SUB_CMD:
            if (afe_phase == 0u)
            {
                return Afe_StartOrFail(tick, Afe_FillSubcommand(), 0u);
            }

            return (Afe_Reached(tick, afe_waitUntil) == true) ? AFE_RUN_DONE : AFE_RUN_BUSY;

        case AFE_OP_RAM_WRITE:
            if (afe_phase == 0u)
            {
                return Afe_StartOrFail(tick, Afe_FillSubcommand(), 0u);
            }

            if (afe_phase == 1u)
            {
                sum = (uint8_t)((uint8_t)afe_op.addr + (uint8_t)(afe_op.addr >> 8) + afe_op.data[0]);

                if (afe_op.len == 2u)
                {
                    sum = (uint8_t)(sum + afe_op.data[1]);
                }

                afe_tx[0] = AFE_CMD_CHECKSUM;
                afe_tx[1] = (uint8_t)(~sum);
                afe_tx[2] = (uint8_t)(4u + afe_op.len);

                return Afe_StartOrFail(tick, 3u, 0u);
            }

            return (Afe_Reached(tick, afe_waitUntil) == true) ? AFE_RUN_DONE : AFE_RUN_BUSY;

        case AFE_OP_WAIT_CFG:
            if ((afe_phase == 1u) && (Afe_Reached(tick, afe_waitUntil) == false))
            {
                return AFE_RUN_BUSY;
            }

            afe_tx[0] = AFE_CMD_BATTERY_STATUS;

            return Afe_StartOrFail(tick, 1u, 2u);

        case AFE_OP_SUB_READ:
        default:
            if (afe_phase == 0u)
            {
                return Afe_StartOrFail(tick, Afe_FillSubcommand(), 0u);
            }

            if (afe_phase == 1u)
            {
                if (Afe_Reached(tick, afe_waitUntil) == false)
                {
                    return AFE_RUN_BUSY;
                }

                afe_phase = 2u;
                afe_tx[0] = AFE_CMD_SUBCMD;

                return Afe_StartOrFail(tick, 1u, 2u);
            }

            if (afe_phase == 3u)
            {
                afe_tx[0] = AFE_CMD_CHECKSUM;

                return Afe_StartOrFail(tick, 1u, 2u);
            }

            afe_tx[0] = AFE_CMD_DATA;

            return Afe_StartOrFail(tick, 1u, afe_subLen);
    }
}

/*============================================================================*/
/*                                 SCRIPTS                                    */
/*============================================================================*/

static void Afe_Set(Afe_Op *op, Afe_OpKind kind, uint16_t addr, uint8_t len)
{
    (void)memset(op, 0, sizeof(*op));
    op->kind = (uint8_t)kind;
    op->addr = addr;
    op->len = len;
}

/* @return false past the last operation. */
static bool Afe_ProbeOp(uint8_t index, Afe_Op *op)
{
    switch (index)
    {
        case 0u:
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_BATTERY_STATUS, 2u);

            return true;
        case 1u:
            Afe_Set(op, AFE_OP_SUB_READ, AFE_SUB_DEVICE_NUMBER, 2u);

            return true;
        case 2u:
            /* Stack voltage units; configuration cannot be read when SEALED. */
            if ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) == AFE_BATT_SEC_SEALED)
            {
                return false;
            }

            Afe_Set(op, AFE_OP_SUB_READ, AFE_DM_DA_CONFIG, 1u);

            return true;
        default:
            return false;
    }
}

static bool Afe_ConfigOp(uint8_t index, Afe_Op *op)
{
    uint8_t writes = AFE_WRITE_COUNT;

    if (afe_exitOnly == true)
    {
        if (index == 0u)
        {
            Afe_Set(op, AFE_OP_SUB_CMD, AFE_SUB_CONFIG_EXIT, 0u);

            return true;
        }

        if (index == 1u)
        {
            Afe_Set(op, AFE_OP_WAIT_CFG, AFE_CMD_BATTERY_STATUS, 2u);
            op->data[0] = 0u;

            return true;
        }

        return false;
    }

    if (index == 0u)
    {
        Afe_Set(op, AFE_OP_SUB_CMD, AFE_SUB_CONFIG_ENTER, 0u);

        return true;
    }

    if (index == 1u)
    {
        Afe_Set(op, AFE_OP_WAIT_CFG, AFE_CMD_BATTERY_STATUS, 2u);
        op->data[0] = 1u;

        return true;
    }

    if (index < (uint8_t)(2u + writes))
    {
        const Afe_Write *write = &afe_writes[index - 2u];

        Afe_Set(op, AFE_OP_RAM_WRITE, write->addr, write->len);
        uint16_t value = Afe_WriteValue(write);
        op->data[0] = (uint8_t)value;
        op->data[1] = (uint8_t)(value >> 8);

        return true;
    }

    if (index == (uint8_t)(2u + writes))
    {
        Afe_Set(op, AFE_OP_SUB_CMD, AFE_SUB_CONFIG_EXIT, 0u);

        return true;
    }

    if (index == (uint8_t)(3u + writes))
    {
        Afe_Set(op, AFE_OP_WAIT_CFG, AFE_CMD_BATTERY_STATUS, 2u);
        op->data[0] = 0u;

        return true;
    }

    return false;
}

static bool Afe_VerifyOp(uint8_t index, Afe_Op *op)
{
    if (index >= AFE_WRITE_COUNT)
    {
        return false;
    }

    Afe_Set(op, AFE_OP_SUB_READ, afe_writes[index].addr, afe_writes[index].len);

    return true;
}

static bool Afe_CycleOp(uint8_t index, Afe_Op *op)
{
    switch (index)
    {
        case 0u:
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_BATTERY_STATUS, 2u);

            return true;
        case 1u:
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_CELL1, 32u);

            return true;
        case 2u:
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_STACK, 2u);

            return true;
        case 3u:
            Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_ALARM_STATUS, 2u);

            return true;
        case 4u:
            if (afe_slowCycle == true)
            {
                Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_SAFETY_ALERT_A, 6u);

                return true;
            }

            return false;
        case 5u:
            if (afe_slowCycle == true)
            {
                Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_INT_TEMP, 18u);

                return true;
            }

            return false;
        case 6u:
            Afe_Set(op, AFE_OP_DIRECT_READ, 0x0Au, 8u); /* PF Alert/Status A..D */
            return true;                                /* reached only after the two slow-cycle reads */

        case 7u:
            /* Alarm Status latches (TRM 12.2: Safety/PF flags with the default
             * mask 0xF800) and holds ALERT low until cleared by writing 1s.
             * Clear exactly what was read, so the next new fault gives a new
             * ALERT edge (it wakes the board from low power). */
            if (afe_work.alarmStatus != 0u)
            {
                Afe_Set(op, AFE_OP_DIRECT_WRITE, AFE_CMD_ALARM_STATUS, 2u);
                op->data[0] = (uint8_t)afe_work.alarmStatus;
                op->data[1] = (uint8_t)(afe_work.alarmStatus >> 8);

                return true;
            }

            return false;
        default:
            return false;
    }
}

/*
 * REG2 request: Battery Status, REG12 Config, then REG12_CONTROL. Each check
 * that fails ends the script with nothing sent (outcome set here). See the
 * rules in bq76952_sm.h.
 */
static bool Afe_Reg2Op(uint8_t index, Afe_Op *op)
{
    uint16_t security;
    uint8_t config;
    uint8_t value;

    if (index == 0u)
    {
        Afe_Set(op, AFE_OP_DIRECT_READ, AFE_CMD_BATTERY_STATUS, 2u);

        return true;
    }

    if (index == 1u)
    {
        security = (uint16_t)(afe_work.batteryStatus & AFE_BATT_SEC_MASK);

        if ((security != AFE_BATT_SEC_FULL) && (security != AFE_BATT_SEC_UNSEALED))
        {
            afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_NOT_UNSEALED;

            return false;
        }

        if ((afe_work.batteryStatus & (AFE_BATT_CFGUPDATE | AFE_BATT_POR)) != 0u)
        {
            afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_CONFIG_PENDING;

            return false;
        }

        Afe_Set(op, AFE_OP_SUB_READ, AFE_DM_REG12_CONFIG, 1u);

        return true;
    }

    if (index == 2u)
    {
        config = afe_work.reg12Config;

        /* The MCU runs from REG1: its nibble is sent back exactly as it powers up. */
        if ((config & AFE_REG1_MASK) != AFE_REG1_ON_3V3)
        {
            afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_REG1_UNEXPECTED;

            return false;
        }

        /* Only 3.3 V is ever sent; REG2 must not be on at another voltage. */
        if (((config & AFE_REG2_EN) != 0u) && ((config & AFE_REG2V_MASK) != AFE_REG2V_3V3))
        {
            afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_VOLTAGE;

            return false;
        }

        value = (uint8_t)(AFE_REG1_ON_3V3 | AFE_REG2V_3V3);

        if (afe_reg2On == true)
        {
            value = (uint8_t)(value | AFE_REG2_EN);
        }

        afe_work.reg12Sent = value;
        Afe_Set(op, AFE_OP_RAM_WRITE, AFE_SUB_REG12_CONTROL, 1u);
        op->data[0] = value;

        return true;
    }

    return false;
}

/* @return true when a REG2 request is taken; an expired one is reported and dropped. */
static bool Afe_TakeReg2(uint32_t tick)
{
    uintptr_t key;
    uint8_t request;

    key = HwiP_disable();
    request = afe_reg2Request;
    afe_reg2Request = AFE_REG2_REQ_NONE;
    HwiP_restore(key);

    afe_reg2Stamped = false;

    if (request == AFE_REG2_REQ_NONE)
    {
        return false;
    }

    if (Afe_Reached(tick, afe_reg2Since + AFE_TICKS_REG2_EXPIRY) == true)
    {
        afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_EXPIRED;

        return false;
    }

    afe_reg2On = (request == AFE_REG2_REQ_ON);
    afe_work.reg2Outcome = (uint8_t)BMS_AFE_REG2_PENDING;

    return true;
}

/*============================================================================*/
/*                                SEQUENCER                                   */
/*============================================================================*/

static void Afe_Enter(BmsAfe_State state)
{
    if (state == BMS_AFE_ST_CONFIG || state == BMS_AFE_ST_PROBE)
    {
        afe_work.ntcMeasured = false;
    }

    Afe_RecordState(state);
    afe_state = state;
    afe_seq = 0u;
    afe_opActive = 0u;
    afe_work.state = (uint8_t)state;
}

static void Afe_Fail(uint32_t tick)
{
    if (afe_work.readsFailed < 0xFFFFFFFFu)
    {
        afe_work.readsFailed++;
    }

    Afe_Reg2Failed();

    if ((afe_work.lastError == (uint8_t)BMS_AFE_ERR_TIMEOUT) || (afe_work.lastError == (uint8_t)BMS_AFE_ERR_BUS))
    {
        afe_failsInRow++;
    }
    else
    {
        afe_failsInRow = 0u;
    }

    if (afe_state == BMS_AFE_ST_RECOVER)
    {
        return; /* Afe_Poll already handed the driver to the BLE task */
    }

    if (afe_failsInRow >= AFE_FAILS_TO_RECOVER)
    {
        afe_failsInRow = 0u;
        afe_recovered = false;
        Afe_Enter(BMS_AFE_ST_RECOVER);

        return;
    }

    if ((afe_state == BMS_AFE_ST_CONFIG) || (afe_state == BMS_AFE_ST_VERIFY))
    {
        afe_cfgAttempts++;

        if (afe_cfgAttempts >= AFE_CFG_ATTEMPTS)
        {
            afe_exitOnly = true; /* next CONFIG pass only leaves CONFIG_UPDATE */
        }
    }

    /* A failed measurement just waits for the next cycle; setup steps restart. */
    afe_backoffTo = ((afe_state == BMS_AFE_ST_WAKE) || (afe_state == BMS_AFE_ST_REG2))
                        ? BMS_AFE_ST_RUN
                        : ((afe_state == BMS_AFE_ST_VERIFY) ? BMS_AFE_ST_CONFIG : afe_state);
    afe_backoffUntil = tick + AFE_TICKS_BACKOFF;
    Afe_Enter(BMS_AFE_ST_BACKOFF);
}

static void Afe_TakeStaged(void)
{
    uintptr_t key;
    BmsThresholds thresholds;

    key = HwiP_disable();
    thresholds = afe_staged;
    afe_stagedPending = false;
    HwiP_restore(key);

    afe_cfgAttempts = 0u;
    afe_exitOnly = false;

    Afe_BuildWrites(&thresholds);
}

/* Same bit positions as the production voltage-build fault catalogue. */
static void Afe_UpdateFaultMap(const uint8_t pf[8])
{
    uint8_t a = afe_work.safety[1], b = afe_work.safety[3], c = afe_work.safety[5];
    uint32_t faults = 0;

    if ((a & 0x08u) || (c & 0x10u))
    {
        faults |= 1u << 0; /* COV or COV latch */
    }

    if (a & 0x04u)
    {
        faults |= 1u << 1; /* CUV */
    }

    if (b & 0x40u)
    {
        faults |= 1u << 8; /* internal OT */
    }

    if (c & 0x02u)
    {
        faults |= 1u << 9; /* AFE host watchdog */
    }

    if (pf[5] & 0x10u)
    {
        faults |= 1u << 10; /* VREF */
    }

    if (pf[5] & 0x20u)
    {
        faults |= 1u << 11; /* VSS */
    }

    if (b & 0xB3u)
    {
        faults |= 1u << 12; /* pin temperature protection */
    }

    if ((a & 0x0Cu) == 0x0Cu)
    {
        faults |= 1u << 13; /* open-wire indication */
    }

    if ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) == AFE_BATT_SEC_SEALED)
    {
        faults |= 1u << 14;
    }

    if (afe_work.batteryStatus & AFE_BATT_POR)
    {
        faults |= 1u << 15;
    }

    if (pf[1] || pf[3] || (pf[5] & 0xCFu) || pf[7])
    {
        faults |= 1u << 28;
    }

    afe_faultEdges |= (faults & ~afe_work.activeAfeFaults); /* SWI: the task cannot interleave */
    afe_work.activeAfeFaults = faults;
    afe_work.latchedAfeFaults |= faults;
    afe_work.faultSampleCycle = afe_work.cycles + 1u;
}

/* A finished operation's result, per state. */
static void Afe_Absorb(void)
{
    uint8_t channel;

    switch (afe_state)
    {
        case BMS_AFE_ST_PROBE:
            if (afe_seq == 0u)
            {
                Afe_SetBatteryStatus(Afe_U16(afe_rx));
            }
            else if (afe_seq == 1u)
            {
                afe_work.deviceNumber = Afe_U16(afe_rx);
            }
            else
            {
                afe_stackUnitMv = ((afe_rx[0] & AFE_DA_USER_VOLTS_CV) != 0u) ? 10u : 1u;
            }

            break;

        case BMS_AFE_ST_RUN:
            switch (afe_seq)
            {
                case 0u:
                    Afe_SetBatteryStatus(Afe_U16(afe_rx));
                    break;
                case 1u:
                    for (channel = 0u; channel < BMS_AFE_CHANNELS; channel++)
                    {
                        afe_work.channelMv[channel] = (int16_t)Afe_U16(&afe_rx[2u * channel]);
                    }

                    break;
                case 2u:
                    afe_work.stackMv = (uint32_t)Afe_U16(afe_rx) * afe_stackUnitMv;
                    break; /* user-volts */
                case 3u:
                    afe_work.alarmStatus = Afe_U16(afe_rx);
                    break;
                case 4u:
                    (void)memcpy(afe_work.safety, afe_rx, sizeof(afe_work.safety));
                    break;
                case 5u:
                {
                    /* Direct registers 0x68..0x79, two bytes per pin. */
                    static const uint8_t offsets[] = {8u, 10u, 12u, 2u, 4u, 16u};
                    _Static_assert(sizeof(offsets) == sizeof(afe_work.ntcDc) / sizeof(int16_t), "NTC map");
                    afe_work.dieTempDc = (int16_t)((int32_t)Afe_U16(afe_rx) - 2731);

                    for (channel = 0u; channel < sizeof(offsets); channel++)
                    {
                        uint16_t raw = Afe_U16(&afe_rx[offsets[channel]]);
                        afe_work.ntcDc[channel] = raw > INT16_MAX ? INT16_MAX : (int16_t)((int32_t)raw - 2731);
                    }

                    afe_work.ntcMeasured = (afe_work.configFlags & BMS_AFE_CFG_VERIFIED) != 0u;
                    break;
                }
                case 6u:
                    Afe_UpdateFaultMap(afe_rx);
                    break;
                default:
                    break;
            }

            break;

        case BMS_AFE_ST_REG2:
            if (afe_seq == 0u)
            {
                Afe_SetBatteryStatus(Afe_U16(afe_rx));
            }
            else if (afe_seq == 1u)
            {
                afe_work.reg12Config = afe_rx[0];
            }
            else
            {
                /* REG12_CONTROL written, checksum and length accepted. */
                afe_work.reg2Live = (uint8_t)((afe_reg2On == true) ? BMS_AFE_REG2_LIVE_ON : BMS_AFE_REG2_LIVE_OFF);
                afe_work.reg2Outcome =
                    (uint8_t)((afe_reg2On == true) ? BMS_AFE_REG2_SWITCHED_ON : BMS_AFE_REG2_SWITCHED_OFF);
            }

            break;

        default:
            break;
    }
}

/* Next operation of the current state; false when the state's script is done. */
static bool Afe_NextOp(Afe_Op *op)
{
    switch (afe_state)
    {
        case BMS_AFE_ST_WAKE:
            if (afe_seq != 0u)
            {
                return false;
            }

            /* TRM Command-Only Subcommands: both are volatile and allowed when sealed.
             * Low power lets the AFE sleep; it still measures every 5 s and
             * wakes itself on a fault or a charger (TRM 7.3). */
            Afe_Set(op, AFE_OP_SUB_CMD, (afe_lowPower == true) ? AFE_SUB_SLEEP_ENABLE : AFE_SUB_SLEEP_DISABLE, 0u);

            return true;
        case BMS_AFE_ST_PROBE:
            return Afe_ProbeOp(afe_seq, op);
        case BMS_AFE_ST_CONFIG:
            return Afe_ConfigOp(afe_seq, op);
        case BMS_AFE_ST_VERIFY:
            return Afe_VerifyOp(afe_seq, op);
        case BMS_AFE_ST_RUN:
            return Afe_CycleOp(afe_seq, op);
        case BMS_AFE_ST_REG2:
            return Afe_Reg2Op(afe_seq, op);
        default:
            return false;
    }
}

/* The state's script finished. @return true if a measurement cycle completed. */
static bool Afe_ScriptDone(uint32_t tick)
{
    switch (afe_state)
    {
        case BMS_AFE_ST_PROBE:
            if ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) == AFE_BATT_SEC_NOT_READY)
            {
                afe_work.lastError = (uint8_t)BMS_AFE_ERR_DEVICE_ID; /* not initialized: probe again */
                Afe_Fail(tick);
            }
            else if (afe_work.deviceNumber != AFE_DEVICE_NUMBER)
            {
                afe_work.lastError = (uint8_t)BMS_AFE_ERR_DEVICE_ID;
                Afe_Fail(tick);
            }
            else if ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) == AFE_BATT_SEC_SEALED)
            {
                afe_work.lastError = (uint8_t)BMS_AFE_ERR_SEALED; /* measure, but cannot configure */
                afe_work.configFlags = 0u;
                afe_nextCycle = tick;
                Afe_Enter(BMS_AFE_ST_WAKE);
            }
            else
            {
                Afe_Enter(BMS_AFE_ST_CONFIG);
            }

            return false;

        case BMS_AFE_ST_CONFIG:
            if (afe_exitOnly == true)
            {
                afe_work.configFlags = 0u; /* settings not applied: measure anyway */
                afe_nextCycle = tick;
                Afe_Enter(BMS_AFE_ST_WAKE);

                return false;
            }

            afe_work.configFlags = BMS_AFE_CFG_APPLIED;
            Afe_Enter(BMS_AFE_ST_VERIFY);

            return false;

        case BMS_AFE_ST_VERIFY:
            afe_work.configFlags = (uint8_t)(BMS_AFE_CFG_APPLIED | BMS_AFE_CFG_VERIFIED);
            afe_work.appliedCrc = afe_writesCrc;
            afe_work.lastError = (uint8_t)BMS_AFE_ERR_NONE;
            afe_cfgAttempts = 0u;
            afe_nextCycle = tick;
            Afe_Enter(BMS_AFE_ST_WAKE);

            return false;

        case BMS_AFE_ST_WAKE:
            Afe_Enter(BMS_AFE_ST_RUN);

            return false;

        case BMS_AFE_ST_REG2:
            /* Sent or refused (outcome set): measuring resumes at once. */
            Afe_Enter(BMS_AFE_ST_RUN);

            return false;

        case BMS_AFE_ST_RUN:
            afe_work.cycles++;
            afe_failsInRow = 0u;
            afe_reading = afe_work;
            Afe_Enter(BMS_AFE_ST_RUN);

            /* Settings lost (AFE reset) or left in CONFIG_UPDATE: apply again.
             * A reset earns fresh attempts; a stuck CONFIG_UPDATE keeps the count. */
            if (((afe_work.batteryStatus & (AFE_BATT_POR | AFE_BATT_CFGUPDATE)) != 0u) &&
                ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) != AFE_BATT_SEC_SEALED))
            {
                if ((afe_work.batteryStatus & AFE_BATT_POR) != 0u)
                {
                    afe_cfgAttempts = 0u;
                    afe_exitOnly = false;
                }

                afe_work.configFlags = 0u;
                Afe_Enter(BMS_AFE_ST_CONFIG);
            }
            else if ((afe_lowPower == true) && ((afe_work.batteryStatus & AFE_BATT_SLEEP_ALLOWED) == 0u))
            {
                /* Low power but SLEEP not allowed (AFE reset or refused): ask again, once per 5 s cycle. */
                Afe_Enter(BMS_AFE_ST_WAKE);
            }
            else if ((afe_lowPower == false) && afe_slowCycle &&
                     (afe_work.batteryStatus & (AFE_BATT_SLEEP_ALLOWED | AFE_BATT_SLEEP)) != 0u)
            {
                /* A sealed reset or a rejected command can restore SLEEP_EN.
                 * Recheck with normal telemetry and retry at most once a second. */
                Afe_Enter(BMS_AFE_ST_WAKE);
            }

            return true;

        default:
            return false;
    }
}

/* VERIFY: compare a read-back with what was written. */
static bool Afe_VerifyMatches(void)
{
    const Afe_Write *write = &afe_writes[afe_seq];

    uint16_t value = Afe_WriteValue(write);

    return (afe_rx[0] == (uint8_t)value) && ((write->len < 2u) || (afe_rx[1] == (uint8_t)(value >> 8)));
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

void BmsAfe_SetWakeFn(void (*wakeFn)(void))
{
    afe_wakeFn = wakeFn;
}

bool BmsAfe_Open(uint_least8_t i2cIndex, const BmsThresholds *thresholds)
{
    (void)memset(&afe_work, 0, sizeof(afe_work));
    (void)memset(&afe_reading, 0, sizeof(afe_reading));

    afe_i2cIndex = i2cIndex;
    Afe_BuildWrites(thresholds);

    I2C_init();
    afe_i2c = Afe_OpenDriver();

    if (afe_i2c == NULL)
    {
        afe_work.lastError = (uint8_t)BMS_AFE_ERR_DRIVER;
        afe_recovered = false;
        Afe_Enter(BMS_AFE_ST_RECOVER);

        return false;
    }

    Afe_Enter(BMS_AFE_ST_PROBE);

    return true;
}

const BmsAfe_Reading *BmsAfe_Latest(void)
{
    return &afe_reading;
}

bool BmsAfe_NeedsRecovery(void)
{
    return (afe_state == BMS_AFE_ST_RECOVER) && (afe_recovered == false);
}

void BmsAfe_RequestConfig(const BmsThresholds *thresholds)
{
    uintptr_t key;

    if (thresholds == NULL)
    {
        return;
    }

    key = HwiP_disable();
    afe_staged = *thresholds;
    afe_stagedPending = true;
    HwiP_restore(key);

    if (afe_wakeFn != NULL)
    {
        afe_wakeFn(); /* the core may be waiting out a low-power cycle */
    }
}

uint32_t BmsAfe_TakeFaultEdges(void)
{
    uintptr_t key;
    uint32_t edges;

    key = HwiP_disable();
    edges = afe_faultEdges;
    afe_faultEdges = 0u;
    HwiP_restore(key);

    return edges;
}

void BmsAfe_RequestReg2(bool on)
{
    uintptr_t key;

    key = HwiP_disable();
    afe_reg2Request = (on == true) ? AFE_REG2_REQ_ON : AFE_REG2_REQ_OFF;
    afe_reg2Stamped = false; /* the expiry counts from this request */
    HwiP_restore(key);

    if (afe_wakeFn != NULL)
    {
        afe_wakeFn();
    }
}

void BmsAfe_SetLowPower(bool lowPower)
{
    afe_lowPowerReq = lowPower; /* one byte; taken at the next cycle boundary */

    if (afe_wakeFn != NULL)
    {
        afe_wakeFn();
    }
}

uint32_t BmsAfe_IdleTicks(uint32_t tick)
{
    int32_t left;

    /* Idle only between measurement cycles, with nothing requested or in flight. */
    if ((afe_state != BMS_AFE_ST_RUN) || (afe_opActive != 0u) || (afe_seq != 0u) || (afe_xferPending == true) ||
        (afe_stagedPending == true) || (afe_reg2Request != AFE_REG2_REQ_NONE) || (afe_lowPowerReq != afe_lowPower) ||
        (afe_readNow == true))
    {
        return 0u;
    }

    left = (int32_t)(afe_nextCycle - tick);

    return (left > 0) ? (uint32_t)left : 0u;
}

void BmsAfe_ReadNow(void)
{
    afe_readNow = true; /* one byte; any context */
}

bool BmsAfe_LowPower(void)
{
    return afe_lowPower;
}

/*
 * Free the bus only if a target holds SDA low: both lines as inputs (external
 * pull-ups), SDA low and SCL high with no clock for 1 ms. Otherwise the lines
 * are left alone. Then nine clocks and a STOP.
 */
static void Afe_BusClear(void)
{
    uint32_t start = Afe_NowUs();
    uint8_t pulse;
    bool held = true;

    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SCL, GPIO_CFG_INPUT_INTERNAL | GPIO_CFG_IN_NOPULL);
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SDA, GPIO_CFG_INPUT_INTERNAL | GPIO_CFG_IN_NOPULL);

    do
    {
        if ((GPIO_read(CONFIG_GPIO_I2C_BMS_SDA) != 0u) || (GPIO_read(CONFIG_GPIO_I2C_BMS_SCL) == 0u))
        {
            held = false;
            break;
        }

        Afe_DelayUs(2u);
    } while ((Afe_NowUs() - start) < AFE_STUCK_US);

    if (held == false)
    {
        return;
    }

    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SCL, GPIO_CFG_OUTPUT_INTERNAL | GPIO_CFG_OUT_OD_NOPULL | GPIO_CFG_OUT_HIGH);

    for (pulse = 0u; (pulse < AFE_CLEAR_PULSES) && (GPIO_read(CONFIG_GPIO_I2C_BMS_SDA) == 0u); pulse++)
    {
        GPIO_write(CONFIG_GPIO_I2C_BMS_SCL, 0u);
        Afe_DelayUs(AFE_CLEAR_HALF_US);
        GPIO_write(CONFIG_GPIO_I2C_BMS_SCL, 1u);
        Afe_DelayUs(AFE_CLEAR_HALF_US);
    }

    /* STOP: SDA rises while SCL is high. */
    GPIO_write(CONFIG_GPIO_I2C_BMS_SCL, 0u);
    Afe_DelayUs(AFE_CLEAR_HALF_US);
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SDA, GPIO_CFG_OUTPUT_INTERNAL | GPIO_CFG_OUT_OD_NOPULL | GPIO_CFG_OUT_LOW);
    Afe_DelayUs(AFE_CLEAR_HALF_US);
    GPIO_write(CONFIG_GPIO_I2C_BMS_SCL, 1u);
    Afe_DelayUs(AFE_CLEAR_HALF_US);
    GPIO_write(CONFIG_GPIO_I2C_BMS_SDA, 1u);
    Afe_DelayUs(AFE_CLEAR_HALF_US);
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SDA, GPIO_CFG_INPUT_INTERNAL | GPIO_CFG_IN_NOPULL);
    GPIO_setConfig(CONFIG_GPIO_I2C_BMS_SCL, GPIO_CFG_INPUT_INTERNAL | GPIO_CFG_IN_NOPULL);
}

void BmsAfe_Recover(void)
{
    I2C_Handle handle;
    uintptr_t key;

    if (BmsAfe_NeedsRecovery() == false)
    {
        return;
    }

    /* SDK I2CLPF3_close requires an empty transaction queue. Cancellation
     * requests a STOP asynchronously. Free a held bus, restore the I2C pins
     * and let the driver return the transaction before closing the handle. */
    if (afe_xferPending && !afe_xferDone)
    {
        GPIO_PinConfig sclConfig, sdaConfig;
        uint32_t sclMux = GPIO_getMux(CONFIG_GPIO_I2C_BMS_SCL);
        uint32_t sdaMux = GPIO_getMux(CONFIG_GPIO_I2C_BMS_SDA);
        GPIO_getConfig(CONFIG_GPIO_I2C_BMS_SCL, &sclConfig);
        GPIO_getConfig(CONFIG_GPIO_I2C_BMS_SDA, &sdaConfig);
        Afe_BusClear();
        GPIO_setConfigAndMux(CONFIG_GPIO_I2C_BMS_SDA, sdaConfig, sdaMux);
        GPIO_setConfigAndMux(CONFIG_GPIO_I2C_BMS_SCL, sclConfig, sclMux);

        if (!afe_xferDone)
        {
            I2C_cancel(afe_i2c);
        }

        return;
    }

    /* In task context the callback's SWI has completed its queue cleanup. */
    if (afe_i2c != NULL)
    {
        I2C_close(afe_i2c);
        afe_i2c = NULL;
    }

    Afe_BusClear();

    handle = Afe_OpenDriver();

    if (handle == NULL)
    {
        afe_work.lastError = (uint8_t)BMS_AFE_ERR_DRIVER;

        return; /* tried again on the next BLE task pass */
    }

    afe_i2c = handle;
    afe_xferPending = false;

    key = HwiP_disable();
    afe_faultEdges |= BMS_AFE_EDGE_I2C_REOPEN;
    HwiP_restore(key);

    if (afe_work.busRecoveries < 255u)
    {
        afe_work.busRecoveries++;
    }

    afe_recovered = true;
}

bool BmsAfe_Step(uint32_t tick)
{
    Afe_Op op;
    Afe_RunResult result;
    bool cycleDone = false;
    uint8_t guard;

    /* Start the expiry clock of a REG2 request the first time it is seen. */
    if ((afe_reg2Request != AFE_REG2_REQ_NONE) && (afe_reg2Stamped == false))
    {
        afe_reg2Since = tick;
        afe_reg2Stamped = true;
    }

    /* Bounded: each pass starts at most one transaction or finishes waiting. */
    for (guard = 0u; guard < 8u; guard++)
    {
        switch (afe_state)
        {
            case BMS_AFE_ST_IDLE:
                return cycleDone;

            case BMS_AFE_ST_RECOVER:
                if (afe_recovered == true)
                {
                    Afe_Enter(BMS_AFE_ST_PROBE);
                    break;
                }

                return cycleDone;

            case BMS_AFE_ST_BACKOFF:
                if (Afe_Reached(tick, afe_backoffUntil) == false)
                {
                    return cycleDone;
                }

                afe_nextCycle = tick;
                Afe_Enter(afe_backoffTo);
                break;

            case BMS_AFE_ST_RUN:
                if (afe_opActive == 0u)
                {
                    if ((afe_seq == 0u) && (afe_stagedPending == true) &&
                        ((afe_work.batteryStatus & AFE_BATT_SEC_MASK) != AFE_BATT_SEC_SEALED))
                    {
                        Afe_TakeStaged();
                        Afe_Enter(BMS_AFE_ST_CONFIG);
                        break;
                    }

                    /* Low power on or off: switch the AFE's SLEEP permission now. */
                    if ((afe_seq == 0u) && (afe_lowPowerReq != afe_lowPower))
                    {
                        afe_lowPower = afe_lowPowerReq;
                        afe_nextCycle = tick;
                        Afe_Enter(BMS_AFE_ST_WAKE);
                        break;
                    }

                    /* Thresholds first; REG2 at the next cycle boundary. */
                    if ((afe_seq == 0u) && (afe_reg2Request != AFE_REG2_REQ_NONE) && (Afe_TakeReg2(tick) == true))
                    {
                        Afe_Enter(BMS_AFE_ST_REG2);
                        break;
                    }

                    if ((afe_seq == 0u) && (afe_readNow == true))
                    {
                        afe_readNow = false;
                        afe_nextCycle = tick; /* ALERT: do not wait out the 5 s period */
                    }

                    if ((afe_seq == 0u) && (Afe_Reached(tick, afe_nextCycle) == false))
                    {
                        return cycleDone;
                    }

                    if (afe_seq == 0u)
                    {
                        /* Fixed rate; after an overrun start fresh, never catch up. */
                        uint32_t period = (afe_lowPower == true) ? AFE_TICKS_CYCLE_LP : AFE_TICKS_CYCLE;

                        afe_nextCycle = (Afe_Reached(tick, afe_nextCycle + period) == true) ? (tick + period)
                                                                                            : (afe_nextCycle + period);
                        afe_slowCount++;
                        /* Every low-power cycle reads everything (safety, temperatures). */
                        afe_slowCycle = (afe_slowCount >= AFE_SLOW_EVERY) || (afe_lowPower == true);

                        if (afe_slowCycle == true)
                        {
                            afe_slowCount = 0u;
                        }
                    }
                }

                /* fall through to run the script */
            case BMS_AFE_ST_PROBE:
            case BMS_AFE_ST_CONFIG:
            case BMS_AFE_ST_VERIFY:
            default:
                if (afe_opActive == 0u)
                {
                    if (Afe_NextOp(&op) == false)
                    {
                        cycleDone = (Afe_ScriptDone(tick) == true) || cycleDone;
                        break;
                    }

                    Afe_Begin(&op);
                }

                result = Afe_RunOp(tick);

                if (result == AFE_RUN_BUSY)
                {
                    return cycleDone;
                }

                afe_opActive = 0u;

                if (result == AFE_RUN_FAILED)
                {
                    Afe_Fail(tick);

                    return cycleDone;
                }

                if ((afe_state == BMS_AFE_ST_VERIFY) && (Afe_VerifyMatches() == false))
                {
                    afe_work.lastError = (uint8_t)BMS_AFE_ERR_VERIFY;
                    afe_work.configFlags = BMS_AFE_CFG_APPLIED;
                    Afe_Fail(tick);

                    return cycleDone;
                }

                Afe_Absorb();
                afe_seq++;
                break;
        }
    }

    return cycleDone;
}
