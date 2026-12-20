/**
 * @file  bms_soc_display.h
 * @brief SOC display (J12 indicator, STM8) over UART, BLE task only.
 *
 * Compiled only with BMS_SOC_DISPLAY_UART = 1 (bms_features.h); otherwise the
 * calls below are empty and the module costs no RAM or flash.
 *
 * An awake SW1 press requests REG2 and starts a display window. Wait for the
 * accepted ON and STM8 boot before sending LOAD. Subsequent presses advance
 * the screen and renew the window. Park TX before requesting power off.
 */
#ifndef BMS_SOC_DISPLAY_H
#define BMS_SOC_DISPLAY_H

#include <stdbool.h>
#include <stdint.h>

#include "bms_features.h"

#ifdef __cplusplus
extern "C"
{
#endif

#define BMS_SOCD_BAUD    (9600u)
#define BMS_SOCD_BOOT_MS (1800u)  /* STM8 start-up after REG2 on */
#define BMS_SOCD_LIVE_MS (10000u) /* OLED timeout */
/* Redisplay the current screen while its live interval is open. */
#define BMS_SOCD_REFRESH_MS (5000u)
#define BMS_SOCD_STARTUP_MS (1500u) /* OTP initially powers REG1 and REG2 */
#define BMS_SOCD_OFF_RETRY_MS (6000u) /* longer than the AFE request expiry */

#if (BMS_SOC_DISPLAY_UART == 1)

/** @brief BLE task, once: DIO20 to high impedance (GPIO_init drives it high). */
void BmsSocDisplay_Start(void);
void BmsSocDisplay_RequestPower(bool on, uint32_t nowMs);

/** @brief BLE task, every 333 ms. @p connected: a central is connected. */
void BmsSocDisplay_Service(bool connected);

/** @brief Messages written / refused by the UART driver (diagnostics). */
uint32_t BmsSocDisplay_Sent(void);
uint32_t BmsSocDisplay_Failed(void);

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
/** @brief Trigger the existing SOC indicator display sequence without simulating SW1 (cmd 0x1E 0x02). */
bool BmsSocDisplay_TriggerTest(uint32_t nowMs);
#endif

#else

static inline void BmsSocDisplay_Start(void)
{
}

static inline void BmsSocDisplay_Service(bool connected)
{
    (void)connected;
}

#endif

#ifdef __cplusplus
}
#endif

#endif /* BMS_SOC_DISPLAY_H */
