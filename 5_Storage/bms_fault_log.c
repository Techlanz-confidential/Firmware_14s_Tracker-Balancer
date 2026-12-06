/**
 * @file  bms_fault_log.c
 * @brief Persistent fault log in NVOCMP with 60 s startup suppression (BLE task only).
 *
 * Stores up to BMS_FAULT_LOG_DEPTH (100) CRC-protected 48-byte records in NVOCMP
 * application subitems while keeping legacy 32- and 44-slot BLE customer records
 * readable across upgrades. Startup fault edges during the first 60 s are discarded
 * so bench/debugger attachment transients do not pollute persistent history.
 */
#include "bms_fault_log.h"

#include <string.h>

#include "ti/common/nv/nvintf.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

#include <ti/common/nv/nvocmp.h>
#include "bms_crc.h"
#include "bms_nv_layout.h"

/*============================================================================*/
/*                                 LAYOUT                                     */
/*============================================================================*/

#define BMS_FAULTLOG_CRC_BYTES      (offsetof(BmsFaultLog_Record, crc))
#define BMS_FAULTLOG_FLAG_MEASURED  (1u << 0)
#define BMS_FAULTLOG_FLAG_REG2_SHFT (1u)
#define BMS_FAULTLOG_LEGACY_44      (44u)

_Static_assert(sizeof(BmsFaultLog_Record) == 48u, "fault record is 48 bytes on the wire");
_Static_assert(offsetof(BmsFaultLog_Record, batteryStatus) == 20u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, safety) == 36u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, version) == 44u, "record layout");
_Static_assert(offsetof(BmsFaultLog_Record, crc) == 46u, "record layout");
_Static_assert((BMS_NV_FAULT_LOG_LAST - BMS_NV_FAULT_LOG_FIRST + 1) == BMS_FAULT_LOG_LEGACY_DEPTH, "slots 0..31");
_Static_assert((BMS_NV_FAULT_LOG_LAST - BMS_NV_FAULT_LOG_FIRST + 1) +
                   (BMS_NV_FAULT_LOG_EXT_LAST - BMS_NV_FAULT_LOG_EXT_FIRST + 1) ==
               44u,
               "one NV item per slot");
_Static_assert(BMS_FAULT_LOG_DEPTH <= 255u, "slot and age are uint8_t");
_Static_assert(BMS_FAULT_LOG_BOOT_TOKENS <= BMS_FAULT_LOG_BURST, "token bucket");

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

static BmsFaultLog_Record BmsFaultLog_stBuf;
static NVINTF_nvFuncts_t  BmsFaultLog_stNv;
static bool               BmsFaultLog_bHeld;
static bool               BmsFaultLog_bStartupElapsed;
static uint32_t           BmsFaultLog_u32StartupEndS;
static uint32_t           BmsFaultLog_u32LastSeq;
static uint32_t           BmsFaultLog_u32PendingFaults;
static uint8_t            BmsFaultLog_u8PendingBatches;
static uint8_t            BmsFaultLog_u8Stored;
static uint8_t            BmsFaultLog_u8Tokens;
static uint8_t            BmsFaultLog_u8Status;
static uint16_t           BmsFaultLog_u16WriteFailures;
static uint16_t           BmsFaultLog_u16MergedTotal;
static uint32_t           BmsFaultLog_u32RefillAtS;
static uint32_t           BmsFaultLog_u32NextWriteAtS;

/*============================================================================*/
/*                             INTERNAL HELPERS                               */
/*============================================================================*/

/**
 * @brief Wrap-safe check whether @p u32NowS has reached or passed @p u32WhenS.
 *
 * @param[in] u32NowS   Current uptime in seconds.
 * @param[in] u32WhenS  Target deadline in seconds.
 *
 * @return true if @p u32NowS is at or past @p u32WhenS.
 */
static bool BmsFaultLog_TimeReached(uint32_t u32NowS, uint32_t u32WhenS)
{
    return ((int32_t)(u32NowS - u32WhenS) >= 0);
}

/**
 * @brief Check and latch completion of the 60 s startup suppression window.
 *
 * @param[in] u32NowS  Current uptime in seconds.
 *
 * @return true while still within the startup suppression window.
 */
static bool BmsFaultLog_IsStartupSuppressed(uint32_t u32NowS)
{
    /* Fast path: startup suppression permanently clears once 60 s has elapsed. */
    if (BmsFaultLog_bStartupElapsed == true)
    {
        return false;
    }

    /* Latch end of 60 s bench/debugger connection window using wrap-safe check. */
    if (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32StartupEndS) == true)
    {
        BmsFaultLog_bStartupElapsed = true;
        return false;
    }

    return true;
}

/**
 * @brief Compute CRC16-CCITT over the payload portion of @p pstRecord.
 *
 * @param[in] pstRecord  Fault-log record to checksum.
 *
 * @return 16-bit CRC value.
 */
static uint16_t BmsFaultLog_CalcCrc(const BmsFaultLog_Record *pstRecord)
{
    return BmsCrc16(pstRecord, BMS_FAULTLOG_CRC_BYTES);
}

/**
 * @brief Map a legacy slot index (0..43) to its BLE customer NV item ID.
 *
 * @param[in] u8Slot  Legacy slot index.
 *
 * @return Corresponding osalSnvId_t value.
 */
static osalSnvId_t BmsFaultLog_LegacySnvId(uint8_t u8Slot)
{
    if (u8Slot < BMS_FAULT_LOG_LEGACY_DEPTH)
    {
        return (osalSnvId_t)((uint32_t)BMS_NV_FAULT_LOG_FIRST + u8Slot);
    }

    return (osalSnvId_t)((uint32_t)BMS_NV_FAULT_LOG_EXT_FIRST + (u8Slot - BMS_FAULT_LOG_LEGACY_DEPTH));
}

/**
 * @brief Build the NVOCMP application item descriptor for slot @p u8Slot.
 *
 * @param[in] u8Slot  Ring slot index (0 .. BMS_FAULT_LOG_DEPTH - 1).
 *
 * @return NVOCMP item identifier.
 */
static NVINTF_itemID_t BmsFaultLog_AppItemId(uint8_t u8Slot)
{
    NVINTF_itemID_t stId = { .systemID = NVINTF_SYSID_APP, .itemID = 1u, .subID = u8Slot };
    return stId;
}

/**
 * @brief Validate sequence, version, and CRC of the record in BmsFaultLog_stBuf.
 *
 * @return true if the buffered record is structurally valid.
 */
static bool BmsFaultLog_IsBufValid(void)
{
    return (BmsFaultLog_stBuf.seq != 0u) &&
           (BmsFaultLog_stBuf.version == BMS_FAULT_LOG_VERSION) &&
           (BmsFaultLog_CalcCrc(&BmsFaultLog_stBuf) == BmsFaultLog_stBuf.crc);
}

/**
 * @brief Read a specific application NV slot and verify it holds sequence @p u32Seq.
 *
 * @param[in] u8Slot  Ring slot index.
 * @param[in] u32Seq  Expected record sequence number.
 *
 * @return true if read succeeded, record is valid, and sequence matches.
 */
static bool BmsFaultLog_ReadAppSlotSeq(uint8_t u8Slot, uint32_t u32Seq)
{
    uint8_t u8Rc;

    if (BmsFaultLog_stNv.readItem == NULL)
    {
        return false;
    }

    u8Rc = BmsFaultLog_stNv.readItem(BmsFaultLog_AppItemId(u8Slot), 0u, sizeof(BmsFaultLog_stBuf), &BmsFaultLog_stBuf);
    return (u8Rc == SUCCESS) && (BmsFaultLog_IsBufValid() == true) && (BmsFaultLog_stBuf.seq == u32Seq);
}

/**
 * @brief Locate record @p u32Seq in the 100-slot ring or legacy 44/32-slot rings.
 *
 * @param[in] u32Seq  Target sequence number.
 *
 * @return true if found valid in BmsFaultLog_stBuf.
 */
static bool BmsFaultLog_FindSeq(uint32_t u32Seq)
{
    static const uint8_t au8LegacyDepths[2] = { BMS_FAULTLOG_LEGACY_44, BMS_FAULT_LOG_LEGACY_DEPTH };
    uint8_t u8Idx;

    /* Probe primary 100-slot NVOCMP ring first (seq % 100). */
    if (BmsFaultLog_ReadAppSlotSeq((uint8_t)(u32Seq % BMS_FAULT_LOG_DEPTH), u32Seq) == true)
    {
        return true;
    }

    /* Fall back to legacy 44-slot and 32-slot BLE customer items for pre-upgrade history. */
    for (u8Idx = 0u; u8Idx < (uint8_t)(sizeof(au8LegacyDepths) / sizeof(au8LegacyDepths[0])); u8Idx++)
    {
        uint8_t u8Slot = (uint8_t)(u32Seq % au8LegacyDepths[u8Idx]);
        if ((osal_snv_read(BmsFaultLog_LegacySnvId(u8Slot), sizeof(BmsFaultLog_stBuf), &BmsFaultLog_stBuf) == SUCCESS) &&
            (BmsFaultLog_IsBufValid() == true) &&
            (BmsFaultLog_stBuf.seq == u32Seq))
        {
            return true;
        }
    }

    return false;
}

/**
 * @brief Populate cell and NTC min/max telemetry inside BmsFaultLog_stBuf.
 *
 * @param[in] pstReading  Latest AFE reading snapshot (non-NULL).
 */
static void BmsFaultLog_FillMeasurements(const BmsAfe_Reading *pstReading)
{
    uint8_t  u8Ch;
    uint16_t u16MinMv = 0xFFFFu;
    uint16_t u16MaxMv = 0u;
    int16_t  s16MinDc = INT16_MAX;
    int16_t  s16MaxDc = INT16_MIN;
    uint32_t u32Stack10mV = pstReading->stackMv / 10u;

    /* Copy live AFE fault mask, hardware status registers, stack voltage, and engine state. */
    BmsFaultLog_stBuf.activeFaults  = pstReading->activeAfeFaults;
    BmsFaultLog_stBuf.batteryStatus = pstReading->batteryStatus;
    BmsFaultLog_stBuf.alarmStatus   = pstReading->alarmStatus;
    BmsFaultLog_stBuf.stack10mV     = (uint16_t)((u32Stack10mV > 0xFFFFu) ? 0xFFFFu : u32Stack10mV);
    BmsFaultLog_stBuf.dieTempDc     = pstReading->dieTempDc;
    BmsFaultLog_stBuf.safety[0]     = pstReading->safety[1];
    BmsFaultLog_stBuf.safety[1]     = pstReading->safety[3];
    BmsFaultLog_stBuf.safety[2]     = pstReading->safety[5];
    BmsFaultLog_stBuf.afeState      = pstReading->state;
    BmsFaultLog_stBuf.lastError     = pstReading->lastError;
    BmsFaultLog_stBuf.busRecoveries = pstReading->busRecoveries;
    BmsFaultLog_stBuf.flags         = (uint8_t)(BMS_FAULTLOG_FLAG_MEASURED |
                                                ((pstReading->reg2Live & 3u) << BMS_FAULTLOG_FLAG_REG2_SHFT));

    /* Find min/max voltages across only populated VC channels (negative clamped to 0). */
    for (u8Ch = 0u; u8Ch < BMS_AFE_CHANNELS; u8Ch++)
    {
        uint16_t u16Mv;

        if ((pstReading->cellMap & (1u << u8Ch)) == 0u)
        {
            continue;
        }

        u16Mv = (pstReading->channelMv[u8Ch] > 0) ? (uint16_t)pstReading->channelMv[u8Ch] : 0u;
        u16MinMv = (u16Mv < u16MinMv) ? u16Mv : u16MinMv;
        u16MaxMv = (u16Mv > u16MaxMv) ? u16Mv : u16MaxMv;
    }

    BmsFaultLog_stBuf.minCellMv = (u16MinMv == 0xFFFFu) ? 0u : u16MinMv;
    BmsFaultLog_stBuf.maxCellMv = u16MaxMv;

    /* Leave NTC min/max at zero if thermistor channels have not completed initial config/read. */
    if (pstReading->ntcMeasured == false)
    {
        return;
    }

    /* Extract coldest and hottest thermistor readings across enabled pins (skip disabled TS2). */
    for (u8Ch = 0u; u8Ch < (uint8_t)(sizeof(pstReading->ntcDc) / sizeof(pstReading->ntcDc[0])); u8Ch++)
    {
        if (u8Ch == 1u)
        {
            continue; /* TS2 is disabled in hardware mask 0x3D. */
        }

        s16MinDc = (pstReading->ntcDc[u8Ch] < s16MinDc) ? pstReading->ntcDc[u8Ch] : s16MinDc;
        s16MaxDc = (pstReading->ntcDc[u8Ch] > s16MaxDc) ? pstReading->ntcDc[u8Ch] : s16MaxDc;
    }

    BmsFaultLog_stBuf.minNtcDc = s16MinDc;
    BmsFaultLog_stBuf.maxNtcDc = s16MaxDc;
}

/**
 * @brief Build the next 48-byte record in BmsFaultLog_stBuf and compute its CRC.
 *
 * @param[in] pstReading      Latest AFE snapshot (or NULL).
 * @param[in] u64Epoch        Current Unix epoch seconds.
 * @param[in] u32NowS         Current uptime in seconds.
 * @param[in] u8PeriphFaults  Peripheral fault byte.
 */
static void BmsFaultLog_BuildRecord(const BmsAfe_Reading *pstReading, uint64_t u64Epoch, uint32_t u32NowS,
                                    uint8_t u8PeriphFaults)
{
    /* Clear fixed 48-byte record frame and assign monotonic seq, clamped epoch, and merged count. */
    (void)memset(&BmsFaultLog_stBuf, 0, sizeof(BmsFaultLog_stBuf));
    BmsFaultLog_stBuf.seq          = BmsFaultLog_u32LastSeq + 1u;
    BmsFaultLog_stBuf.epoch        = (u64Epoch > 0xFFFFFFFFULL) ? 0xFFFFFFFFu : (uint32_t)u64Epoch;
    BmsFaultLog_stBuf.uptimeS      = u32NowS;
    BmsFaultLog_stBuf.newFaults    = BmsFaultLog_u32PendingFaults;
    BmsFaultLog_stBuf.periphFaults = u8PeriphFaults;
    BmsFaultLog_stBuf.merged       = (BmsFaultLog_u8PendingBatches > 0u) ? (uint8_t)(BmsFaultLog_u8PendingBatches - 1u) : 0u;
    BmsFaultLog_stBuf.version      = BMS_FAULT_LOG_VERSION;

    /* Snapshot live cell min/max, current, temp, state, and AFE register fields if available. */
    if (pstReading != NULL)
    {
        BmsFaultLog_FillMeasurements(pstReading);
    }

    /* Append CRC-16 over record bytes preceding the CRC field. */
    BmsFaultLog_stBuf.crc = BmsFaultLog_CalcCrc(&BmsFaultLog_stBuf);
}

/**
 * @brief Refill wear-limiting tokens based on elapsed time since last refill.
 *
 * @param[in] u32NowS  Current uptime in seconds.
 */
static void BmsFaultLog_RefillTokens(uint32_t u32NowS)
{
    /* Replenish one flash-write permit per refill interval up to burst capacity. */
    while ((BmsFaultLog_u8Tokens < BMS_FAULT_LOG_BURST) &&
           (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32RefillAtS) == true))
    {
        BmsFaultLog_u8Tokens++;
        BmsFaultLog_u32RefillAtS += BMS_FAULT_LOG_REFILL_S;
    }

    /* Push next refill deadline forward whenever the token bucket is already full. */
    if (BmsFaultLog_u8Tokens >= BMS_FAULT_LOG_BURST)
    {
        BmsFaultLog_u32RefillAtS = u32NowS + BMS_FAULT_LOG_REFILL_S;
    }
}

/*============================================================================*/
/*                                   API                                      */
/*============================================================================*/

/**
 * @brief Initialize the fault log at boot and arm the 60 s startup suppression window.
 */
void BmsFaultLog_Init(uint32_t u32NowS)
{
    uint8_t u8Slot;
    int     sRc;

    /* Reset RAM ring state, token bucket, and set 60 s startup suppression deadline. */
    BmsFaultLog_u32LastSeq       = 0u;
    BmsFaultLog_u8Stored         = 0u;
    BmsFaultLog_u8Status         = 0u;
    BmsFaultLog_bHeld            = false;
    BmsFaultLog_bStartupElapsed  = false;
    BmsFaultLog_u32PendingFaults = 0u;
    BmsFaultLog_u8PendingBatches = 0u;
    BmsFaultLog_u16WriteFailures = 0u;
    BmsFaultLog_u16MergedTotal   = 0u;
    BmsFaultLog_u8Tokens         = BMS_FAULT_LOG_BOOT_TOKENS;
    BmsFaultLog_u32RefillAtS     = u32NowS + BMS_FAULT_LOG_REFILL_S;
    BmsFaultLog_u32StartupEndS   = u32NowS + BMS_FAULT_LOG_STARTUP_DELAY_S;
    BmsFaultLog_u32NextWriteAtS  = BmsFaultLog_u32StartupEndS;

    /* Load NVOCMP low-level API table for NVINTF_SYSID_APP item storage. */
    NVOCMP_loadApiPtrsMin(&BmsFaultLog_stNv);

    /* Scan all 100 app slots (and 44 legacy customer slots) to find the newest valid sequence. */
    for (u8Slot = 0u; u8Slot < BMS_FAULT_LOG_DEPTH; u8Slot++)
    {
        sRc = BmsFaultLog_stNv.readItem(BmsFaultLog_AppItemId(u8Slot), 0u, sizeof(BmsFaultLog_stBuf),
                                        &BmsFaultLog_stBuf);
        if ((sRc == SUCCESS) && (BmsFaultLog_IsBufValid() == true) &&
            ((BmsFaultLog_stBuf.seq % BMS_FAULT_LOG_DEPTH) == u8Slot) &&
            (BmsFaultLog_stBuf.seq > BmsFaultLog_u32LastSeq))
        {
            BmsFaultLog_u32LastSeq = BmsFaultLog_stBuf.seq;
        }
        else if ((sRc != SUCCESS) && (sRc != NVINTF_NOTFOUND))
        {
            BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_READ_ERROR;
        }

        if (u8Slot >= BMS_FAULTLOG_LEGACY_44)
        {
            continue;
        }

        sRc = osal_snv_read(BmsFaultLog_LegacySnvId(u8Slot), sizeof(BmsFaultLog_stBuf), &BmsFaultLog_stBuf);
        if ((sRc == SUCCESS) && (BmsFaultLog_IsBufValid() == true) &&
            (((BmsFaultLog_stBuf.seq % BMS_FAULTLOG_LEGACY_44) == u8Slot) ||
             ((BmsFaultLog_stBuf.seq % BMS_FAULT_LOG_LEGACY_DEPTH) == u8Slot)) &&
            (BmsFaultLog_stBuf.seq > BmsFaultLog_u32LastSeq))
        {
            BmsFaultLog_u32LastSeq = BmsFaultLog_stBuf.seq;
        }
        else if ((sRc != SUCCESS) && (sRc != NVINTF_NOTFOUND))
        {
            BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_READ_ERROR;
        }
    }

    /* Count how many valid trailing history records remain readable from newest backwards. */
    for (u8Slot = 0u; (u8Slot < BMS_FAULT_LOG_DEPTH) && (u8Slot < BmsFaultLog_u32LastSeq); u8Slot++)
    {
        if (BmsFaultLog_FindSeq(BmsFaultLog_u32LastSeq - u8Slot) == true)
        {
            BmsFaultLog_u8Stored++;
        }
    }
}

/**
 * @brief Record newly risen fault edges unless still inside the 60 s startup window.
 */
void BmsFaultLog_Note(uint32_t u32RisenFaults, uint32_t u32NowS)
{
    /* Nothing to latch when no new fault bits rose since the last poll. */
    if (u32RisenFaults == 0u)
    {
        return;
    }

    /* Discard startup/bench attachment transients during the first 60 s. */
    if (BmsFaultLog_IsStartupSuppressed(u32NowS) == true)
    {
        return;
    }

    /* Track how many extra fault batches merged while waiting for rate-limit spacing. */
    if ((BmsFaultLog_u32PendingFaults != 0u) && (BmsFaultLog_u16MergedTotal < UINT16_MAX))
    {
        BmsFaultLog_u16MergedTotal++;
    }

    BmsFaultLog_u32PendingFaults |= u32RisenFaults;

    if (BmsFaultLog_u8PendingBatches < UINT8_MAX)
    {
        BmsFaultLog_u8PendingBatches++;
    }
}

/**
 * @brief Check whether a pending fault record may be written to NVM at @p u32NowS.
 */
bool BmsFaultLog_Due(uint32_t u32NowS)
{
    /* Refill wear-limiting token bucket before testing write eligibility. */
    BmsFaultLog_RefillTokens(u32NowS);

    /* Never write fault records to flash before the 60 s startup window expires. */
    if (BmsFaultLog_IsStartupSuppressed(u32NowS) == true)
    {
        return false;
    }

    /* Permit flush only when pending faults exist, BLE readout is idle, tokens > 0, and spacing elapsed. */
    return (BmsFaultLog_u32PendingFaults != 0u) &&
           (BmsFaultLog_bHeld == false) &&
           (BmsFaultLog_u8Tokens > 0u) &&
           (BmsFaultLog_TimeReached(u32NowS, BmsFaultLog_u32NextWriteAtS) == true);
}

/**
 * @brief Write the pending fault-log record to NVM and verify by read-back.
 */
bool BmsFaultLog_Write(const BmsAfe_Reading *pstReading, uint64_t u64Epoch, uint32_t u32NowS, uint8_t u8PeriphFaults)
{
    uint8_t  u8Slot;
    uint16_t u16Crc;
    uint32_t u32Seq;
    bool     bReplaces;
    bool     bOk;

    /* Enforce startup window, spacing, and token availability before touching NV. */
    if (BmsFaultLog_Due(u32NowS) == false)
    {
        return false;
    }

    /* Guard sequence counter against uint32 wrap. */
    if (BmsFaultLog_u32LastSeq == UINT32_MAX)
    {
        return false;
    }

    /* Detect whether this write overwrites an existing slot in the 100-entry ring. */
    bReplaces = (BmsFaultLog_u32LastSeq >= BMS_FAULT_LOG_DEPTH) &&
                (BmsFaultLog_FindSeq((BmsFaultLog_u32LastSeq + 1u) - BMS_FAULT_LOG_DEPTH) == true);

    /* Snapshot live fault flags + cell/NTC extrema and sign with CRC16. */
    BmsFaultLog_BuildRecord(pstReading, u64Epoch, u32NowS, u8PeriphFaults);
    u32Seq = BmsFaultLog_stBuf.seq;
    u16Crc = BmsFaultLog_stBuf.crc;
    u8Slot = (uint8_t)(u32Seq % BMS_FAULT_LOG_DEPTH);

    /* Each NV attempt consumes one token to bound flash wear on repeated failures. */
    BmsFaultLog_u8Tokens--;
    BmsFaultLog_u32NextWriteAtS = u32NowS + BMS_FAULT_LOG_SPACING_S;

    /* Persist record to NVOCMP and read back immediately to confirm integrity. */
    bOk = (BmsFaultLog_stNv.writeItem != NULL) &&
          (BmsFaultLog_stNv.writeItem(BmsFaultLog_AppItemId(u8Slot), sizeof(BmsFaultLog_stBuf),
                                      &BmsFaultLog_stBuf) == SUCCESS);
    bOk = bOk && (BmsFaultLog_ReadAppSlotSeq(u8Slot, u32Seq) == true) && (BmsFaultLog_stBuf.crc == u16Crc);

    if (bOk == false)
    {
        BmsFaultLog_u8Status |= BMS_FAULT_LOG_ST_WRITE_ERROR;
        if (BmsFaultLog_u16WriteFailures < UINT16_MAX)
        {
            BmsFaultLog_u16WriteFailures++;
        }
        return false;
    }

    /* Commit sequence advance and clear pending fault edge mask only after verified write. */
    BmsFaultLog_u8Status &= (uint8_t)~BMS_FAULT_LOG_ST_WRITE_ERROR;
    BmsFaultLog_u32LastSeq = u32Seq;

    if ((bReplaces == false) && (BmsFaultLog_u8Stored < BMS_FAULT_LOG_DEPTH))
    {
        BmsFaultLog_u8Stored++;
    }

    BmsFaultLog_u32PendingFaults = 0u;
    BmsFaultLog_u8PendingBatches = 0u;
    return true;
}

/**
 * @brief Read a persisted fault record by age from newest (0 = newest).
 */
const BmsFaultLog_Record *BmsFaultLog_Read(uint8_t u8Age)
{
    uint32_t u32Seq;

    /* Reject out-of-range age or index beyond total recorded fault sequence count. */
    if ((u8Age >= BMS_FAULT_LOG_DEPTH) || ((uint32_t)u8Age >= BmsFaultLog_u32LastSeq))
    {
        return NULL;
    }

    /* Hold shared read buffer lock while locating target monotonic sequence in NV ring. */
    u32Seq = BmsFaultLog_u32LastSeq - u8Age;
    BmsFaultLog_bHeld = true;

    if (BmsFaultLog_FindSeq(u32Seq) == false)
    {
        BmsFaultLog_bHeld = false;
        return NULL;
    }

    return &BmsFaultLog_stBuf;
}

/**
 * @brief Release the shared read buffer after BLE readout completes or disconnects.
 */
void BmsFaultLog_Release(void)
{
    BmsFaultLog_bHeld = false;
}

/**
 * @brief Copy current fault-log counters and token state without reading flash.
 */
void BmsFaultLog_GetSummary(BmsFaultLog_Summary *pstOut)
{
    /* Guard null caller pointer before populating diagnostic counters. */
    if (pstOut == NULL)
    {
        return;
    }

    /* Copy sequence, pending mask, flash failure/merge counters, tokens, and error status. */
    pstOut->lastSeq       = BmsFaultLog_u32LastSeq;
    pstOut->pendingFaults = BmsFaultLog_u32PendingFaults;
    pstOut->writeFailures = BmsFaultLog_u16WriteFailures;
    pstOut->mergedTotal   = BmsFaultLog_u16MergedTotal;
    pstOut->stored        = BmsFaultLog_u8Stored;
    pstOut->tokens        = BmsFaultLog_u8Tokens;
    pstOut->status        = BmsFaultLog_u8Status;
}
