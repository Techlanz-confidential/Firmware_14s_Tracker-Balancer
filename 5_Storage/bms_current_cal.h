/**
 * @file  bms_current_cal.h
 * @brief Multi-point current calibration (current build, BLE command 0x23).
 *
 * Up to 10 points, each what the BMS showed and what a clamp meter showed at the same moment
 * (+ charging, - discharging). The fit gives one shunt value, which sets the AFE gain, and a
 * table with what is left at each point; the table corrects every CC3 reading after that,
 * linearly between the points and through 0 A.
 *
 * The table belongs to the shunt value it was made with. When the shunt changes any other way
 * (field 18, or the one-point pair 19/20) the table no longer applies.
 *
 * Currents are in 10 mA. BLE task only, except BmsCurrentCal_Apply (core SWI).
 */
#ifndef BMS_CURRENT_CAL_H
#define BMS_CURRENT_CAL_H

#include <stdbool.h>
#include <stdint.h>

#define BMS_CURRENT_CAL_POINTS (10u)

typedef enum
{
    BMS_CURRENT_CAL_IDLE = 0,
    BMS_CURRENT_CAL_STAGED = 1,     /**< Waiting for the configuration confirmation. */
    BMS_CURRENT_CAL_SAVED = 2,      /**< Stored and in use.                          */
    BMS_CURRENT_CAL_SAVE_FAILED = 3 /**< NV write failed: only the shunt changed.    */
} BmsCurrentCal_State;

/** @brief Once at start: read the stored table. */
void BmsCurrentCal_Load(void);

/** @brief Enter point @p index (0 starts a new set). @return false when out of order or range. */
bool BmsCurrentCal_SetPoint(uint8_t index, int16_t bms10mA, int16_t meter10mA);

/**
 * @brief Fit the first @p count points and stage the table.
 * @param liveShuntX10  Shunt in use while the points were taken, 0.1 uOhm.
 * @param newShuntX10   The fitted shunt: the caller stages it as configuration field 18.
 * @param badPoint      On failure the point that does not fit the others, 0xFF if none in particular.
 */
bool BmsCurrentCal_Fit(uint8_t count, uint16_t liveShuntX10, uint16_t *newShuntX10, uint8_t *badPoint);

/** @brief Stage an empty table: back to the shunt value alone. */
void BmsCurrentCal_StageClear(uint16_t liveShuntX10);

/** @brief The configuration was confirmed: store the staged table if it was made for this shunt. */
void BmsCurrentCal_Commit(uint16_t liveShuntX10);

/** @brief The configuration change was dropped. */
void BmsCurrentCal_Drop(void);

BmsCurrentCal_State BmsCurrentCal_GetState(void);

/** @brief Points in use with this shunt, and one of them (AFE reading, meter). */
uint8_t BmsCurrentCal_Count(uint16_t shuntX10);
bool BmsCurrentCal_GetPoint(uint8_t index, int16_t *raw10mA, int16_t *meter10mA);

/** @brief Correct an AFE reading taken with this shunt's gain. */
int16_t BmsCurrentCal_Apply(int16_t raw10mA, uint16_t shuntX10);

/** @brief The AFE reading behind a corrected value (inverse of Apply). */
int16_t BmsCurrentCal_Raw(int16_t corrected10mA, uint16_t shuntX10);

#endif
