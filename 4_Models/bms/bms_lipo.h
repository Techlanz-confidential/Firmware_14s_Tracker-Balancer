/**
 * @file  bms_lipo.h
 * @brief State detection of 4.2 V cells (LiPo), as released on VWL_VTG_Prod. SWI context.
 */
#ifndef BMS_LIPO_H
#define BMS_LIPO_H

#include <stdbool.h>
#include <stdint.h>

/**
 * @brief Filter one awake or Sleep reading and step the chart on it; the SOC model comes after.
 *
 * @param[in,out] mean          Mean cell voltage, V; a torn scan is replaced by the last clean one.
 * @param[in]     minMv        Lowest cell, mV.
 * @param[in]     maxMv        Highest cell, mV.
 * @param[in]     periodTicks  Reading cadence, 10 ms ticks.
 * @param[in]     reseeded       The filters restart on this reading.
 * @param[in]     connected      A central is connected.
 * @param[in]     buttonS      SW1 hold, s.
 *
 * @return The voltage for the SOC model.
 */
float BmsLipo_Step(float *mean, uint16_t minMv, uint16_t maxMv, uint32_t periodTicks, bool reseeded, bool connected,
                   uint16_t buttonS);

/** @brief After the SOC model's step: keep its slope for the next reading. */
void BmsLipo_SocDone(uint32_t periodTicks);

#endif /* BMS_LIPO_H */
