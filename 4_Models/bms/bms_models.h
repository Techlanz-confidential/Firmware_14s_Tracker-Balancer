#ifndef BMS_MODELS_H
#define BMS_MODELS_H
#include <stdbool.h>
#include <stdint.h>

typedef struct
{
    /* Voltage-based SOC in percent. Check ready before displaying it. */
    uint8_t socPercent;
    /* V003 estimator state code, included in the model telemetry page. */
    uint8_t estimatorState;
    /* V002 battery chart output. Sleep and Storage are 11 and 12. */
    uint8_t batteryState;
    /* Set after the estimator warm-up following a gap or cell-map change. */
    uint8_t ready;
    bool sampleValid;
    uint8_t lastChargeExit; /* 0 none, 1 exit counter, 2 falling slope present */
    uint16_t intervalTicks; /* time between valid model steps, in 10 ms ticks */
    uint16_t chartVoltage100uV;
    float meanV;
    float socInputV;
    float chartSlope;
    uint32_t steps; /* valid steps since boot */
    /* V003 cycle_count chart: Vxx_asw_cycle_count (whole count restored at boot), its capacity sum (+0.25 per SOC % change; a cycle
     * is counted at 2 x Ah = 50) and its state (1 summing, 2 reset, 0 not run). */
    uint32_t socGained; /* cumulative positive SOC percentage points since boot */
    float cycleCount;
    float capacitySum;
    uint8_t cycleChartState;
} BmsModel_Result;

/** @brief BLE task: the state chart's app configuration request input (a
 *  submitted configuration or threshold change is waiting to be saved).
 *  With autoConfirm the wrapper confirms it for the chart in Standby, as a
 *  3 s SW1 hold would, so the chart enters Configuration confirmation (5);
 *  without it a real 3 s SW1 hold is needed. Saves happen only in state 5. */
void BmsChart_SetConfigRequest(bool request, bool autoConfirm);

/* Restore before starting the core. BLE task reads the total for NV checkpoints. */
void BmsModels_RestoreCycles(uint32_t count);
uint32_t BmsModels_TotalCycles(void);

/** @brief Select active OCV-to-SOC curve from configuration chemistry name and re-seed on change. */
void BmsModels_SetChemistry(const char *pcszChemistry);

/** @brief Schedule an OCV re-seed on the next valid step after updating the Custom OCV table. */
void BmsModels_NotifyOcvUpdated(void);

/** @brief Any task: true while the state chart is in Sleep or Storage (its
 *  battery state output 11 or 12). Reads the generated chart's output only. */
bool BmsChart_InSleep(void);

/** @brief Core SWI: the state chart's passive balancing input (pas_bal_en). True
 *  while Standby levelling runs, which keeps the chart in Standby (no Sleep).
 *  One-byte write, read by the chart step in the same SWI. */
void BmsChart_SetPassiveBalancing(bool active);

/** @param periodTicks 10 ms ticks between readings (10 awake, 500 in low power). */
void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, bool connected,
                    uint16_t buttonSeconds, BmsModel_Result *result);
#endif
