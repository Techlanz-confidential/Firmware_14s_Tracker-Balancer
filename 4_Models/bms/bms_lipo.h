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
 * @param[in,out] pfMean          Mean cell voltage, V; a torn scan is replaced by the last clean one.
 * @param[in]     u16MinMv        Lowest cell, mV.
 * @param[in]     u16MaxMv        Highest cell, mV.
 * @param[in]     u32PeriodTicks  Reading cadence, 10 ms ticks.
 * @param[in]     bReseeded       The filters restart on this reading.
 * @param[in]     bConnected      A central is connected.
 * @param[in]     u16ButtonS      SW1 hold, s.
 *
 * @return The voltage for the SOC model.
 */
float BmsLipo_Step(float *pfMean, uint16_t u16MinMv, uint16_t u16MaxMv, uint32_t u32PeriodTicks, bool bReseeded,
                   bool bConnected, uint16_t u16ButtonS);

/** @brief After the SOC model's step: keep its slope for the next reading. */
void BmsLipo_SocDone(uint32_t u32PeriodTicks);

#endif /* BMS_LIPO_H */
