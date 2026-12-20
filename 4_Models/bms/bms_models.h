/**
 * @file  bms_models.h
 * @brief Public wrapper API for the current-sense SOC estimator (Adaptive V001) and state chart (V001).
 */
#ifndef BMS_MODELS_H
#define BMS_MODELS_H

#include <stdbool.h>
#include <stdint.h>

/** @brief Output snapshot produced by BmsModels_Step() on each AFE acquisition cycle. */
typedef struct
{
    uint8_t socPercent;       /**< Estimated pack state of charge, 0..100%.                  */
    uint8_t estimatorState;   /**< Estimator sub-state (1 Init, 2 Rest, 3 Active).           */
    uint8_t batteryState;     /**< State chart output (0 Standby, 2 Discharge, 3 Charge, 11 Sleep). */
    uint8_t ready;            /**< 1 once warmup (20 valid contiguous steps) completes.       */
    bool sampleValid;         /**< true when the input cell set and timing passed checks.     */
    uint8_t lastChargeExit;   /**< 0 none/active, 1 exited Charge via zero-current counter.   */
    uint16_t intervalTicks;   /**< Elapsed 10 ms ticks since the previous valid sample.       */
    uint16_t chartVoltage100uV; /**< Filtered cell voltage from SOC estimator, 0.1 mV units.  */
    float meanV;              /**< Raw pack mean cell voltage in volts.                       */
    float socInputV;          /**< Median-filtered single-cell voltage fed to SOC model (V).  */
    float chartSlope;         /**< Filtered voltage derivative from SOC estimator (V/s).      */
    uint32_t steps;           /**< Total valid model steps executed since boot.               */
    uint32_t socGained;       /**< Cumulative positive SOC percentage points since boot.      */
    float cycleCount;         /**< Restored base plus accumulated charge-discharge cycles.    */
    float capacitySum;        /**< Integrated SOC delta-capacity accumulator (Ah).            */
    uint8_t cycleChartState;  /**< Cycle-count subchart state (1 summing, 2 init/reset).      */
} BmsModel_Result;

/** @brief BLE task: the state chart's app configuration request input (a
 *  submitted configuration or threshold change is waiting to be saved).
 *  With autoConfirm the wrapper confirms it for the chart in Standby, as a
 *  3 s SW1 hold would, so the chart enters Configuration confirmation (5). */
void BmsChart_SetConfigRequest(bool request, bool autoConfirm);

/** @brief Restore the persisted whole cycle count from NV storage once at startup. */
void BmsModels_RestoreCycles(uint32_t count);

/** @brief Read the current lock-free cumulative cycle count for telemetry and NV persistence. */
uint32_t BmsModels_TotalCycles(void);

/** @brief Return true when the battery state chart is in Sleep (11) or Storage (12). */
bool BmsChart_InSleep(void);

/** @brief Core SWI: the state chart's passive balancing input (pas_bal_en). True
 *  while Standby levelling runs, which keeps the chart in Standby (no Sleep).
 *  One-byte write, read by the chart step in the same SWI. */
void BmsChart_SetPassiveBalancing(bool active);

/**
 * @brief Update nominal pack capacity used by Coulomb counting and cycle summation.
 *
 * @param[in] capacityMah  Nominal pack capacity in milliampere-hours (clamped >= 100 mAh).
 */
void BmsModels_SetCapacity(uint16_t capacityMah);

/**
 * @brief Select active OCV-to-SOC curve from configuration chemistry name and re-seed on change.
 */
void BmsModels_SetChemistry(const char *pcszChemistry);

/**
 * @brief Trigger an OCV re-seed on the next valid step after updating the Custom OCV table.
 */
void BmsModels_NotifyOcvUpdated(void);

/**
 * @brief Validate pack cell voltages/current, execute chart + SOC models, and update @p result.
 *
 * @param[in]  cells          Per-channel AFE cell voltages in mV.
 * @param[in]  cellMap        16-bit mask of active series cells on this pack.
 * @param[in]  tick           Current 10 ms core tick counter.
 * @param[in]  periodTicks    Active sampling period in 10 ms ticks (10 awake, 200 low-power).
 * @param[in]  currentMa      Signed pack current in mA (+ charging, - discharging).
 * @param[in]  connected      true while a BLE central is connected.
 * @param[in]  buttonSeconds  Debounced SW1 hold duration in whole seconds.
 * @param[out] result         Output snapshot populated on return.
 */
void BmsModels_Step(const int16_t cells[16], uint16_t cellMap, uint32_t tick, uint32_t periodTicks, int32_t currentMa,
                    bool connected, uint16_t buttonSeconds, BmsModel_Result *result);

#endif /* BMS_MODELS_H */
