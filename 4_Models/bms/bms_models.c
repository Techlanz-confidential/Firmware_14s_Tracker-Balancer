/*
 * Start here after BmsCore_OnCellsReady (core SWI, no BLE or RTOS calls).
 *
 * Battery_Process(input, result)
 *   -> ReadConnectedCells: selected mV -> min/max in mV, mean in V
 *   -> FilterCellMean: reject torn scans, then median of three means when awake
 *   -> voltage LiPo:  guarded state chart -> voltage SOC -> restore slope
 *   -> voltage LiHV:  voltage SOC -> sleep slope -> state chart
 *   -> current:       current SOC with I*R correction -> state chart with actual A
 *   -> PublishResult: write sample->model before the core publishes the reading
 *
 * Each generated .c owns its input assignments and tuning. No generated state
 * is accessed here. Estimator selection is compile-time, chemistry is runtime.
 */
#include "bms_models.h"
#include "bms_ocv.h"
#include <stddef.h>

/* All times in 10 ms core ticks unless the name says otherwise. */
#define CHART_STANDBY (0u)
#define CHART_CHARGE  (3u)

#define CELL_MAX_MV       (5500)    /* over this no cell voltage: the AFE's range ends at 5.5 V        */
#define WARMUP_STEPS      (20u)     /* valid readings (2 s) before the SOC is trusted                  */
#define GAP_TICKS         (100u)    /* awake: a pause up to 1 s (AFE busy or a retry) is no gap        */
#define INVALID_TICKS     (100u)    /* and the last results stay for 1 s of unusable readings          */
#define SPREAD_JUMP_MV    (80u)     /* cell spread jump of a scan torn by a charger pulse              */
#define SPREAD_STREAK     (8u)      /* a wider spread is real after 0.8 s                              */
#define BOOT_SOC_TRUST    (15)      /* %: a saved SOC this close to the model's is used at boot        */
#define CYCLE_SUMMING     (1u)      /* cycle_count chart: adding up                                    */
#define CELL_IR_MAX_MOHM  (50u)     /* larger configured values are not a cell resistance              */
#define CYCLE_SUM_VOLTAGE (50.0F)   /* the voltage chart's sum for a cycle: 0.25 per SOC % change       */
#define MIN_CAPACITY_MAH  (100u)

/*============================================================================*/
/*                                  STATE                                     */
/*============================================================================*/

/* Written by the BLE task, read by the SWI (single aligned writes). */
#if BMS_CURRENT_SENSING
static volatile uint16_t packCapacityMah = 22000u;
static volatile uint16_t cellIrMohm;
#endif
static volatile uint32_t ocvEpoch; /* counts changes of the OCV curve                       */
static volatile bool cycleClear;   /* the cycle count was reset over BLE                    */
static BmsOcv_Curve activeCurve = BMS_OCV_LIHV;

/* Written by the SWI, read by the BLE task. */
static volatile uint32_t totalCycles = 1u;
static volatile uint16_t cycleProgress;   /* towards the next cycle, of BMS_CYCLE_PROGRESS_FULL */
static volatile uint8_t readySoc = 0xFFu; /* the SOC displayed now, 0xFF: none                  */

/* The previous reading. */
static uint32_t lastTick;
static uint32_t lastPeriod; /* 0: no valid reading yet */
static uint16_t lastMap;
static uint32_t appliedOcvEpoch;
static uint8_t warmup; /* readings since the last restart, saturates */
static bool started;   /* generated models initialised               */

/* Scan filter: the median of three means, and the last clean scan. */
static float previousMean_V[2];
static CellScan cleanScan;
static uint16_t cleanSpreadMv;
static uint8_t spreadStreak;

/* SOC over a power cycle, and the cycle count. */
static uint8_t bootSoc = 0xFFu; /* SOC before the power cut, until the first ready result */
static uint8_t previousSoc;
static bool socBaseline; /* previousSoc is valid                                       */
static uint32_t socGained;
static uint32_t cycleBase = 1u; /* cycles before the model started to count               */
static uint16_t cycleCarry;     /* progress to add once the cycle chart is summing        */

#ifdef BMS_MODELS_DEBUG
static uint8_t lastChargeExit;
static uint32_t validSteps;
#endif

/*============================================================================*/
/*                          SETTINGS AND RESULTS (BLE task)                   */
/*============================================================================*/

/** @brief Boot: the cycle count and the progress towards the next one, from the usage record in flash. */
void BmsModels_RestoreCycles(uint32_t count, uint16_t progress)
{
    cycleBase = count;
    totalCycles = count;
    cycleCarry = progress;
    cycleProgress = progress;
}

uint32_t BmsModels_TotalCycles(void)
{
    return totalCycles;
}

uint16_t BmsModels_CycleProgress(void)
{
    return cycleProgress;
}

void BmsModels_ClearCycleProgress(void)
{
    cycleClear = true;
}

void BmsModels_RestoreSoc(uint8_t socPercent)
{
    bootSoc = socPercent;
}

uint8_t BmsModels_ReadySoc(void)
{
    return readySoc;
}

void BmsModels_SetChemistry(const char *chemistry)
{
    BmsOcv_Curve nextCurve = BmsOcv_SetChemistry(chemistry);

    if (nextCurve != activeCurve)
    {
        activeCurve = nextCurve;
        ocvEpoch++;
    }
}

void BmsModels_NotifyOcvUpdated(void)
{
    if (BmsOcv_ActiveCurve() == BMS_OCV_CUSTOM)
    {
        activeCurve = BMS_OCV_CUSTOM;
        ocvEpoch++;
    }
}

void BmsModels_SetPack(uint16_t capacityMah, uint16_t cellIrMilliOhm)
{
#if BMS_CURRENT_SENSING
    packCapacityMah = (capacityMah < MIN_CAPACITY_MAH) ? MIN_CAPACITY_MAH : capacityMah;
    cellIrMohm = (cellIrMilliOhm > CELL_IR_MAX_MOHM) ? 0u : cellIrMilliOhm;
#else
    (void)capacityMah;
    (void)cellIrMilliOhm;
#endif
}

/*============================================================================*/
/*                              CELL READINGS                                 */
/*============================================================================*/

/**
 * @brief Check the used channels and find their minimum, maximum and mean.
 * @return false if a used cell reads 0 mV or less (open wire) or over 5.5 V: the scan must not reach the models.
 */
static bool ReadConnectedCells(const int16_t cells[16], uint16_t cellMap, CellScan *scan)
{
    uint32_t sumMv = 0u; /* 16 x 5500 fits */
    uint8_t count = 0u;
    uint8_t channel;

    scan->minMv = UINT16_MAX;
    scan->maxMv = 0u;

    for (channel = 0u; channel < 16u; channel++)
    {
        uint16_t mv;

        if ((cellMap & (1u << channel)) == 0u) /* not used on this pack (VC11..VC14 on 12S) */
        {
            continue;
        }
        if ((cells[channel] <= 0) || (cells[channel] > CELL_MAX_MV))
        {
            return false;
        }

        mv = (uint16_t)cells[channel];
        scan->minMv = (mv < scan->minMv) ? mv : scan->minMv;
        scan->maxMv = (mv > scan->maxMv) ? mv : scan->maxMv;
        sumMv += mv;
        count++;
    }

    scan->meanV = (float)sumMv / ((float)count * 1000.0F);
    return true;
}

/** @brief Unusable reading: the results stay ready for a second, then the warm-up starts again. */
static void HandleInvalidScan(uint32_t tick, uint8_t wasReady, BmsModel_Result *result)
{
    if ((lastPeriod == 0u) || ((tick - lastTick) > INVALID_TICKS))
    {
        warmup = 0u;
    }
    else
    {
        result->ready = wasReady;
    }
}

/** @brief Longest pause between two readings that does not restart the filters. */
static uint32_t AllowedGapTicks(uint32_t periodTicks)
{
    return ((2u * periodTicks) > GAP_TICKS) ? (2u * periodTicks) : GAP_TICKS;
}

/** @brief Middle of three values: drops a single outlier. */
static float MedianOfThree(float a, float b, float c)
{
    if (a > b)
    {
        float swap = a;
        a = b;
        b = swap;
    }

    return (c < a) ? a : ((c > b) ? b : c);
}

/**
 * @brief Replace a scan torn by a charger pulse by the last clean one; return the median of three means.
 *
 * A hobby charger shares the sense wires through the balance port. A pulse during a scan spreads the
 * cells by hundreds of mV. Example: a spread of 12 mV, then 312 mV: over 12 + 80, so the scan is replaced;
 * if it stays that wide for 8 scans (0.8 s) it is real and accepted.
 */
static float FilterCellMean(CellScan *scan)
{
    uint16_t spreadMv = (uint16_t)(scan->maxMv - scan->minMv);
    float filtered;

    if ((spreadMv > (uint16_t)(cleanSpreadMv + SPREAD_JUMP_MV)) && (spreadStreak < SPREAD_STREAK))
    {
        spreadStreak++;
        *scan = cleanScan;
    }
    else
    {
        spreadStreak = 0u;
        cleanSpreadMv = spreadMv;
        cleanScan = *scan;
    }

    filtered = MedianOfThree(previousMean_V[0], previousMean_V[1], scan->meanV);
    previousMean_V[0] = previousMean_V[1];
    previousMean_V[1] = scan->meanV;

    return filtered;
}

/** @brief Start the scan filter again at this scan. */
static void RestartScanFilter(const CellScan *scan)
{
    cleanScan = *scan;
    previousMean_V[0] = scan->meanV;
    previousMean_V[1] = scan->meanV;
    cleanSpreadMv = (uint16_t)(scan->maxMv - scan->minMv);
    spreadStreak = 0u;
    warmup = 0u;
    socBaseline = false;
}

/**
 * @brief After a power cycle go on from the SOC that was displayed before it.
 *
 * The voltage of a pack that was just used says something else for a long time, and the display
 * would jump. If it differs by more than BOOT_SOC_TRUST the pack was charged or replaced meanwhile.
 */
static void RestoreSavedSoc(SocOutput *soc)
{
    int16_t apart = (int16_t)((int16_t)soc->socPercent - (int16_t)bootSoc);

    if ((bootSoc > 100u) || (apart > BOOT_SOC_TRUST) || (apart < -BOOT_SOC_TRUST))
    {
        return;
    }

    Soc_Seed(bootSoc);
    soc->socPercent = bootSoc;
}

/**
 * @brief Carry the cycle progress over a restart, and publish it for the checkpoint in flash.
 *
 * The voltage chart counts a cycle at a sum of 50 (0.25 per SOC % change), the current model at
 * twice the pack capacity in Ah (all of it out and in again).
 */
static void UpdateCycleProgress(SocOutput *soc)
{
#if BMS_CURRENT_SENSING
    const float full = (float)packCapacityMah * 0.002F; /* two passes through the pack, in Ah */
#else
    const float full = CYCLE_SUM_VOLTAGE;
#endif
    float progress;

    if (cycleClear == true)
    {
        cycleClear = false;
        cycleCarry = 0u;
        cycleProgress = 0u;
        if (soc->cycleState == CYCLE_SUMMING)
        {
            soc->capacitySum = 0.0F;
        }
    }
    else if (soc->cycleState != CYCLE_SUMMING)
    {
        cycleProgress = cycleCarry; /* a finished cycle's sum stays until the next SOC change */
        return;
    }
    else if (cycleCarry != 0u)
    {
        soc->capacitySum += ((float)cycleCarry / (float)BMS_CYCLE_PROGRESS_FULL) * full;
        cycleCarry = 0u;
    }
    else
    {
        progress = ((soc->capacitySum / full) * (float)BMS_CYCLE_PROGRESS_FULL) + 0.5F;
        cycleProgress = (progress >= (float)(BMS_CYCLE_PROGRESS_FULL - 1u)) ? (uint16_t)(BMS_CYCLE_PROGRESS_FULL - 1u)
                                                                            : (uint16_t)progress;
        return;
    }

    if (soc->cycleState != CYCLE_SUMMING)
    {
        return;
    }
    Soc_SetCapacitySum(soc->capacitySum);
}

/** @brief Copy this step's outputs into the reading the core is about to publish. */
static void PublishResult(const SocOutput *soc, BmsModel_Result *result)
{
    uint32_t completed;

    if (warmup < WARMUP_STEPS)
    {
        warmup++;
    }

    result->sampleValid = true;
    result->ready = (uint8_t)(warmup >= WARMUP_STEPS);
    result->socPercent = soc->socPercent;
    result->batteryState = BatteryState_Get();
    result->capacitySum = soc->capacitySum;
    result->cycleChartState = soc->cycleState;

    readySoc = 0xFFu;
    if (result->ready != 0u)
    {
        readySoc = soc->socPercent;
        bootSoc = 0xFFu;                                    /* used up */
        if (socBaseline && (soc->socPercent > previousSoc)) /* positive SOC changes since boot (frame 0xB3) */
        {
            socGained += soc->socPercent - previousSoc;
        }
        previousSoc = soc->socPercent;
        socBaseline = true;
        result->socGained = socGained;
    }

    completed = (soc->cycleCount >= 1.0F) ? ((uint32_t)soc->cycleCount - 1u) : 0u; /* the models start at 1 */
    totalCycles = (completed > (UINT32_MAX - cycleBase)) ? UINT32_MAX : (cycleBase + completed);
    result->cycleCount = (float)totalCycles;
}

/** One sample in, one result out. Only the core SWI advances the models. */
void Battery_Process(const BatteryInput *input, BmsModel_Result *result)
{
    CellScan scan;
    SocOutput soc;
    if ((input == NULL) || (result == NULL))
    {
        return;
    }

    const uint32_t tick = input->nowTicks;
    const uint32_t periodTicks = input->periodTicks;
    const bool slowPoll = periodTicks >= BATTERY_SLOW_PERIOD_TICKS;
    const uint8_t wasReady = result->ready;
    result->socGained = socGained;
    result->cycleCount = (float)totalCycles;
    result->ready = 0u;
    result->sampleValid = false;
#ifdef BMS_MODELS_DEBUG
    result->steps = validSteps;
    result->lastChargeExit = lastChargeExit;
#endif

    if ((input->channel_mV == NULL) || (input->connectedMask == 0u)) /* no cells configured */
    {
        warmup = 0u;
        return;
    }
    if (ReadConnectedCells(input->channel_mV, input->connectedMask, &scan) == false)
    {
        HandleInvalidScan(tick, wasReady, result);
        return;
    }

    if (!started)
    {
        BatteryState_Init();
#if !BMS_CURRENT_SENSING
        VoltageSoc_Init();
#endif
        started = true;
    }

    /* Unsigned subtraction survives the tick counter wrapping. */
    const uint32_t elapsed = tick - lastTick;
    const bool newSoc = (lastPeriod == 0u) || (input->connectedMask != lastMap) || (appliedOcvEpoch != ocvEpoch);
    const bool restart = newSoc || (warmup == 0u) || (elapsed > AllowedGapTicks(periodTicks)) || (periodTicks != lastPeriod);
    const uint32_t stepTicks = restart ? periodTicks : elapsed;
    appliedOcvEpoch = ocvEpoch;

#if !BMS_CURRENT_SENSING
    const bool waking = restart && !slowPoll && (lastPeriod >= BATTERY_SLOW_PERIOD_TICKS) && !newSoc;
#endif
    if (restart)
    {
        RestartScanFilter(&scan);
    }

#ifdef BMS_MODELS_DEBUG
    result->intervalTicks = (lastPeriod == 0u) ? 0u : ((elapsed > UINT16_MAX) ? UINT16_MAX : (uint16_t)elapsed);
    const uint8_t previousState = BatteryState_Get();
#endif
    lastTick = tick;
    lastPeriod = periodTicks;
    lastMap = input->connectedMask;

    /* All builds share one scan history. The chart sees the accepted extrema.
     * A rejected burst never changes the original sample used by protection. */
    float filteredMean_V = slowPoll ? scan.meanV : FilterCellMean(&scan);
#if BMS_CURRENT_SENSING
    const float packCurrent_A = (float)input->packCurrent_mA * 0.001F;
    if (newSoc)
    {
        cycleBase = totalCycles;
        cycleCarry = cycleProgress;
    }
    if (restart)
    {
        CurrentSoc_Restart(newSoc);
    }
    const uint32_t gapTicks = (restart && !newSoc) ? elapsed : 0u;
    CurrentSoc_Step(filteredMean_V, packCurrent_A, cellIrMohm, packCapacityMah, stepTicks, gapTicks, &soc);
#else
    const bool useLiPo = VoltageSoc_Begin(newSoc, elapsed);
    if (restart)
    {
        VoltageSoc_Restart(newSoc, scan.meanV, waking);
    }
    if (useLiPo)
    {
        /* LiPo uses the previous slope, so the state chart must run first. */
        filteredMean_V = BatteryState_LiPoStep(&scan, filteredMean_V, input, restart);
    }
    VoltageSoc_Step(filteredMean_V, stepTicks, slowPoll, &soc);
#endif

    if (newSoc)
    {
        RestoreSavedSoc(&soc);
    }
    UpdateCycleProgress(&soc);

#if BMS_CURRENT_SENSING
    BatteryState_Step(scan.minMv, scan.maxMv, input->bleConnected, input->buttonHeld_s, packCurrent_A);
#else
    if (useLiPo)
    {
        BatteryState_LiPoAfterSoc(periodTicks);
    }
    else
    {
        VoltageSoc_SleepSlope(slowPoll, waking, scan.meanV, stepTicks);
        BatteryState_Step(scan.minMv, scan.maxMv, input->bleConnected, input->buttonHeld_s, 0.0F);
    }
#endif
    PublishResult(&soc, result);
#ifdef BMS_MODELS_DEBUG
    Soc_ReadDebug(result, filteredMean_V);
#if BMS_CURRENT_SENSING
    result->integratedCurrent_A = soc.integratedCurrent_A;
#endif
    if ((previousState == CHART_CHARGE) && (result->batteryState == CHART_STANDBY))
    {
        lastChargeExit = (result->chartSlope < -0.0001F) ? 2u : 1u; /* fell, or went flat */
    }
    result->meanV = scan.meanV;
    result->steps = ++validSteps;
    result->lastChargeExit = lastChargeExit;
#endif
}
