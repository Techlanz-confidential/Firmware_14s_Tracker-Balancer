/**
 * @file  bms_soc_current.h
 * @brief Coulomb-counting SOC model with OCV correction, used by the current build.
 */
#ifndef BMS_SOC_CURRENT_H
#define BMS_SOC_CURRENT_H
#include <stdbool.h>
#include <stdint.h>

/** What one step of either SOC model produces. */
typedef struct
{
    uint8_t socPercent;
    uint8_t cycleState;
    float cycleCount; /**< Whole cycles, starts at 1. */
    float
        capacitySum; /**< Progress to the next one: Ah in and out, a cycle at twice the capacity (voltage model: 0..50). */
} BmsSocCurrent_Out;

/** @brief After a gap: restart the voltage filter. With newSoc also restart the SOC from the OCV. */
void BmsSocCurrent_Restart(bool newSoc);

/**
 * @brief One step. The pack current is the chart's input, rtVxx_bsw_batt_current.
 * @param cellV      Mean cell voltage, less the I x R drop, V.
 * @param stepTicks  Time this step covers, 10 ms ticks.
 */
void BmsSocCurrent_Step(float cellV, float capacityAh, uint32_t stepTicks, BmsSocCurrent_Out *out);

/** @brief Go on from this SOC, %, instead of the OCV one: after a restart, following BmsSocCurrent_Step. */
void BmsSocCurrent_Seed(uint8_t socPercent);

/** @brief Set the charge summed towards the next cycle, Ah. */
void BmsSocCurrent_SetCapacitySum(float ah);
#endif
