/**
 * @file  bms_find.h
 * @brief Find-my-battery: REG2 on and the buzzer for a short window. BLE task only.
 *
 * Triggers:
 *   - a central connects while the board is in low power (chart Sleep, slow
 *     advertising): the connection itself wakes the board and starts a find;
 *   - command 0x1D 01 00 00 while connected (0x1D 00 00 00 stops it).
 *
 * The buzzer J14 runs from +3.3V_LOAD (REG2), so a find first switches REG2 on
 * and calls BmsBuzzer_Start() only once the AFE reports REG2 on. REG2 also
 * powers the SOC display, so with the display compiled in the find shares the
 * display's timed REG2 session (one owner of REG2; same 10 s window).
 */
#ifndef BMS_FIND_H
#define BMS_FIND_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BMS_FIND_WINDOW_MS (10000u) /* a find lasts 10 s; a new trigger restarts it */

typedef enum
{
    BMS_FIND_SRC_COMMAND = 1, /**< command 0x1D 01 while connected       */
    BMS_FIND_SRC_CONNECT = 2  /**< a connection woke the board from Sleep */
} BmsFind_Source;

/** @brief Start (or restart) a find window. */
void BmsFind_Start(BmsFind_Source eSource, uint32_t u32NowMs);

/** @brief End a find now: buzzer off. REG2 follows its own session. */
void BmsFind_Stop(uint32_t u32NowMs);

/** @brief Scheduler (every 200 ms): start the buzzer once active and REG2 is on, end the window. */
void BmsFind_Service(uint32_t u32NowMs, bool bActive);

/** @brief True while a find window is running. */
bool BmsFind_Active(void);

/** @brief Source of the running or last find (0 = none since boot). */
uint8_t BmsFind_LastSource(void);

#ifdef __cplusplus
}
#endif

#endif /* BMS_FIND_H */
