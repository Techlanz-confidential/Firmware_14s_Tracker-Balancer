/**
 * @file  bms_soc_display.h
 * @brief SOC display (J12 indicator, STM8) over UART, BLE task only.
 *
 * Compiled only with BMS_SOC_DISPLAY_UART = 1 (bms_features.h); otherwise the
 * calls below are empty and the module costs no RAM or flash.
 *
 * The display is powered from REG2. This module never switches REG2: it talks
 * only while REG2 is commanded on (BLE command 0x15, guarded in the AFE
 * engine) and has been for BMS_SOCD_BOOT_MS. While REG2 is off DIO20 is high
 * impedance, so no 3.3 V is pushed into the unpowered STM8.
 *
 * Messages (indicator protocol v5 LOAD, live values each time):
 *  - first SW1 press after the display got power: counter 0;
 *  - each later press: counter + presses (next screen);
 *  - while a screen is lit (BMS_SOCD_LIVE_MS after the last press), the LOAD
 *    is sent again every BMS_SOCD_REFRESH_MS with the same counter;
 *  - the STM8 sleeps 30 s after its last message and loses the message whose
 *    start bit wakes it, so a message after BMS_SOCD_QUIET_MS of silence is
 *    sent a second time on the next pass.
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
/* After this silence the first UART message may only wake the receiver. */
#define BMS_SOCD_QUIET_MS (25000u)

#if (BMS_SOC_DISPLAY_UART == 1)

/** @brief BLE task, once: DIO20 to high impedance (GPIO_init drives it high). */
void BmsSocDisplay_Start(void);

/** @brief BLE task, every 333 ms. @p connected: a central is connected. */
void BmsSocDisplay_Service(bool connected, uint32_t nowMs);

/** @brief Messages written / refused by the UART driver (diagnostics). */
uint32_t BmsSocDisplay_Sent(void);
uint32_t BmsSocDisplay_Failed(void);

#else

static inline void BmsSocDisplay_Start(void)
{
}

static inline void BmsSocDisplay_Service(bool connected, uint32_t nowMs)
{
    (void)connected;
    (void)nowMs;
}

#endif

#ifdef __cplusplus
}
#endif

#endif /* BMS_SOC_DISPLAY_H */
