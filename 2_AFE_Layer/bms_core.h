/**
 * @file  bms_core.h
 * @brief BMS timing without RTOS tasks: a ClockP timer interrupt every 10 ms
 *        posts one software interrupt (TI SwiP), which steps the BQ76952
 *        engine. Finished readings go to a snapshot the BLE task copies.
 *
 * Only the BLE application task is an RTOS task. Nothing here blocks: the
 * software interrupt runs above every task, so each step must stay short.
 */
#ifndef BMS_CORE_H
#define BMS_CORE_H

#include <stdbool.h>
#include <stdint.h>

#include "bq76952_sm.h"
#include "5_Storage/bms_thresholds.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BMS_CORE_TICK_MS         (10u)
#define BMS_CORE_PERIOD_TICKS    (10u)  /* AFE reading every 100 ms        */
#define BMS_CORE_LP_PERIOD_TICKS (500u) /* every 5 s in low power (Sleep)  */

/**
 * @brief BLE task, once: open the AFE driver, stage @p thresholds, start the
 *        10 ms timer. @return false if the timer would not start.
 */
bool BmsCore_Start(const BmsThresholds *thresholds);

/**
 * @brief Any task: copy of the latest finished reading.
 * @return false if none has completed yet.
 */
bool BmsCore_GetReading(BmsAfe_Reading *out);

/* Duration of the current debounced SW1 hold in whole seconds. */
uint16_t BmsCore_ButtonSeconds(void);
/** @brief Debounced display presses since start, excluding the gesture that wakes Sleep. */
uint32_t BmsCore_ButtonPresses(uint32_t *lastPressMs);

/** @brief Any task: true while in low power (chart Sleep, no central). */
bool BmsCore_LowPower(void);

/** @brief One-shot waits armed since start (diagnostics: the MCU really waits). */
uint32_t BmsCore_Waits(void);
/* Saturating count of falling edges observed while ALERT is enabled. */
uint32_t BmsCore_AlertEdges(void);
/* Publish the GAP link state to the acquisition engine. Connecting requests a wake. */
void BmsCore_SetConnected(bool connected);
/* True after the sampling timer has been constructed. */
bool BmsCore_IsRunning(void);

/* DIO23 High allows charge. A manual allow remains subject to protection. */
void BmsCore_SetStorage(uint32_t minutes, uint16_t targetMv, uint16_t floorMv);
void BmsCore_RequestCharge(bool allow);
bool BmsCore_ChargeHigh(void);

/** @brief Milliseconds since BmsCore_Start (10 ms resolution). */
uint32_t BmsCore_UptimeMs(void);
uint32_t BmsCore_UptimeSeconds(void);
/* Longest measured software-interrupt invocation, including preemption, in microseconds. */
uint32_t BmsCore_PeakSwiUs(void);

/**
 * @brief BLE task, periodically: work that must not run in an interrupt
 *        (reopening the I2C driver after a stuck transfer).
 */
void BmsCore_ServiceFromTask(void);

#ifdef __cplusplus
}
#endif

#endif /* BMS_CORE_H */
