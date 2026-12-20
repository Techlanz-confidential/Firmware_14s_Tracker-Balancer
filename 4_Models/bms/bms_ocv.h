/**
 * @file  bms_ocv.h
 * @brief Chemistry-selectable OCV-to-SOC lookup curves (LiPo, LiHV, LiFePO4, Custom).
 */
#ifndef BMS_OCV_H
#define BMS_OCV_H

#include <stdbool.h>
#include <stdint.h>

/** @brief Number of points in standard 5%-step curves (LiPo, LiFePO4, Custom). */
#define BMS_OCV_CUSTOM_POINTS (21u)

/** @brief Minimum/maximum per-point mV accepted for a Custom OCV curve. */
#define BMS_OCV_CUSTOM_MIN_MV (2000u)
#define BMS_OCV_CUSTOM_MAX_MV (4600u)

/** @brief Supported chemistry OCV curves. */
typedef enum
{
    BMS_OCV_LIPO = 0,
    BMS_OCV_LIHV = 1,
    BMS_OCV_LIFEPO4 = 2,
    BMS_OCV_CUSTOM = 3
} BmsOcv_Curve;

/**
 * @brief Select active OCV curve from @p pcszName (case-insensitive: LiPo, LiHV, LiFePO4/LFP, Custom).
 *
 * Unknown labels fall back to LiPo. Selecting "Custom" activates the custom curve if a valid
 * 21-point custom table has been loaded via BmsOcv_SetCustom(), else falls back to LiPo.
 *
 * @return Active curve after applying @p pcszName.
 */
BmsOcv_Curve BmsOcv_SetChemistry(const char *pcszName);

/**
 * @brief Validate and store the 21-point Custom OCV curve (5% SOC increments, 0%..100%).
 *
 * Each element must lie in [BMS_OCV_CUSTOM_MIN_MV, BMS_OCV_CUSTOM_MAX_MV] and be strictly ascending.
 */
bool BmsOcv_SetCustom(const uint16_t pu16Mv[BMS_OCV_CUSTOM_POINTS]);

/** @brief Check whether a candidate 21-point curve is in range and strictly ascending. */
bool BmsOcv_IsValidCustom(const uint16_t pu16Mv[BMS_OCV_CUSTOM_POINTS]);

/** @brief Copy out the stored Custom curve if valid (returns false if none stored). */
bool BmsOcv_GetCustom(uint16_t pu16Mv[BMS_OCV_CUSTOM_POINTS]);

/** @brief Return the currently active OCV curve (falls back to LiPo if Custom is unset). */
BmsOcv_Curve BmsOcv_ActiveCurve(void);

/** @brief Convert single-cell open-circuit voltage (V) into SOC percentage [0.0, 100.0]. */
float BmsOcv_Percent(float cellVolts);

#endif /* BMS_OCV_H */
