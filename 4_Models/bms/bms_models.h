#ifndef BMS_MODELS_H
#define BMS_MODELS_H
#include <stdbool.h>
#include <stdint.h>

typedef struct
{
    /* SOC in percent: voltage-based or coulomb counting (BmsModels_SetPack). Check ready first. */
    uint8_t socPercent;
    /* V002 battery chart output. Sleep and Storage are 11 and 12. */
    uint8_t batteryState;
    /* Set after the estimator warm-up following a gap or cell-map change. */
    uint8_t ready;
    bool sampleValid;
    uint8_t cycleChartState;
    /* Whole cycles (restored at boot), the sum towards the next one, and the chart state (1 summing, 2 reset, 0 not run).
     * Voltage mode: the sum gains 0.25 per SOC % change, a cycle at 50. Current mode: the charge in and out in Ah, a cycle
     * at twice the pack capacity. */
    uint32_t socGained; /* cumulative positive SOC percentage points since boot */
    float cycleCount;
    float capacitySum;
#ifdef BMS_MODELS_DEBUG /* host tests and log replay only: nothing on the board reads these */
    uint8_t estimatorState;
    uint8_t lastChargeExit; /* 0 none, 1 went flat, 2 was falling */
    uint16_t intervalTicks; /* time between valid model steps, in 10 ms ticks */
    uint16_t chartVoltage100uV;
    float meanV;
    float socInputV;
    float chartSlope;
    uint32_t steps; /* valid steps since boot */
#endif
} BmsModel_Result;

/** @brief BLE task: the state chart's app configuration request input (a
 *  submitted configuration or threshold change is waiting to be saved).
 *  With autoConfirm the wrapper confirms it for the chart in Standby, as a
 *  3 s SW1 hold would, so the chart enters Configuration confirmation (5);
 *  without it a real 3 s SW1 hold is needed. Saves happen only in state 5. */
void BmsChart_SetConfigRequest(bool request, bool autoConfirm);

/** Progress towards the next cycle, in 1/20000 of it (1/100 of a SOC %): 100 % out and 100 % in make a cycle. */
#define BMS_CYCLE_PROGRESS_FULL (20000u)

/* Restore before starting the core. BLE task reads the total and the progress for NV checkpoints. */
void BmsModels_RestoreCycles(uint32_t count, uint16_t progress);
uint32_t BmsModels_TotalCycles(void);
uint16_t BmsModels_CycleProgress(void);
/** @brief BLE task: the cycle count was reset; its progress starts again too. */
void BmsModels_ClearCycleProgress(void);

/** @brief Select active OCV-to-SOC curve from configuration chemistry name and re-seed on change. */
void BmsModels_SetChemistry(const char *pcszChemistry);

/** @brief Schedule an OCV re-seed on the next valid step after updating the Custom OCV table. */
void BmsModels_NotifyOcvUpdated(void);

/** @brief Any task: true while the state chart is in Sleep or Storage (its
 *  battery state output 11 or 12). Reads the generated chart's output only. */
bool BmsChart_InSleep(void);

/** @brief Boot, before the first reading: the SOC displayed before the power cut (over 100: none). */
void BmsModels_RestoreSoc(uint8_t socPercent);

/** @brief Any task: the displayed SOC, %, or 0xFF while there is none. */
uint8_t BmsModels_ReadySoc(void);

/** @brief Core SWI: the state chart's passive balancing input (pas_bal_en). True
 *  while Standby levelling runs, which keeps the chart in Standby (no Sleep).
 *  One-byte write, read by the chart step in the same SWI. */
void BmsChart_SetPassiveBalancing(bool active);

/** @brief Core SWI: a BMS fault is active, the chart must not go to Sleep. */
void BmsChart_SetAwake(bool hold);

/**
 * @brief Any task: select the algorithm (configuration field buildMode) and the pack data it needs.
 * @param currentBased   true: state from the pack current, SOC by coulomb counting with OCV
 *                       correction. false: both from the cell voltages.
 * @param capacityMah    Pack capacity (coulomb counting only).
 * @param cellIrMilliOhm Cell resistance used to remove the I x R drop, 0 = none.
 */
void BmsModels_SetPack(bool currentBased, uint16_t capacityMah, uint16_t cellIrMilliOhm);

/** @param periodTicks 10 ms ticks between readings (10 awake, 200 in low power).
 *  @param currentMa   pack current, + charging; ignored unless current based. */
void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, int32_t currentMa, bool connected,
                    uint16_t buttonSeconds, BmsModel_Result *result);
#endif
