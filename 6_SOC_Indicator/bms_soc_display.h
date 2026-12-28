/**
 * @file  bms_soc_display.h
 * @brief SOC display (J12 indicator, STM8 hardware UART1) over UART2, BLE task only.
 *
 * Compiled only with BMS_SOC_DISPLAY_UART = 1 (bms_features.h); otherwise the
 * calls below are empty and the module costs no RAM or flash.
 *
 * Uses protocol version 8 at 115200 baud, 8N1 (hardware UART, no bit-banging).
 * An awake SW1 press, Storage mode, an awake fault/warning, or an ongoing OTA
 * update requests REG2 and drives LOAD frames carrying live telemetry, frozen
 * fault flags, warning flags, and OTA progress %. Park TX before power off.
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

#define BMS_SOCD_BAUD         (115200u)
#define BMS_SOCD_BOOT_MS      (1800u)  /* STM8 start-up after REG2 on */
#define BMS_SOCD_LIVE_MS      (10000u) /* OLED timeout */
#define BMS_SOCD_REFRESH_MS   (5000u)  /* Redisplay live values while open */
#define BMS_SOCD_MIN_GAP_MS   (150u)   /* Inter-frame gap for STM8 redraw (> 33 ms framing gap) */
#define BMS_SOCD_STARTUP_MS   (1500u)  /* OTP initially powers REG1 and REG2 */
#define BMS_SOCD_OFF_RETRY_MS (6000u)  /* longer than the AFE request expiry */

#if (BMS_SOC_DISPLAY_UART == 1)

/** @brief BLE task, once: DIO20 to high impedance (GPIO_init drives it high). */
void BmsSocDisplay_Start(void);
void BmsSocDisplay_RequestPower(bool on, uint32_t nowMs);

/** @brief BLE task, every 200 ms. @p connected: a central is connected. */
void BmsSocDisplay_Service(bool connected);

/** @brief Update live OTA status and progress % (0..100). Marks display dirty on >=2% step or edge. */
void BmsSocDisplay_SetOtaState(bool active, uint8_t percent);

/** @brief Update OTA status/percent and queue an immediate LOAD frame if the UART is already open. */
void BmsSocDisplay_FlushOta(bool active, uint8_t percent);

/** @brief True while UART is open and an OTA frame may still be shifting out before reset. */
bool BmsSocDisplay_IsOtaTxActive(void);

#if (BMS_SW1_TEST_CMD_ENABLED == 1)
/** @brief BLE task: trigger an immediate 10 s SOC indicator display session over UART2 + REG2. */
bool BmsSocDisplay_TriggerTest(uint32_t nowMs);
#endif

/** @brief Messages written / refused by the UART driver (diagnostics). */
uint32_t BmsSocDisplay_Sent(void);
uint32_t BmsSocDisplay_Failed(void);

#else

static inline void BmsSocDisplay_Start(void)
{
}

static inline void BmsSocDisplay_Service(bool connected)
{
    (void)connected;
}

static inline void BmsSocDisplay_SetOtaState(bool active, uint8_t percent)
{
    (void)active;
    (void)percent;
}

static inline void BmsSocDisplay_FlushOta(bool active, uint8_t percent)
{
    (void)active;
    (void)percent;
}

static inline bool BmsSocDisplay_IsOtaTxActive(void)
{
    return false;
}

#endif

#ifdef __cplusplus
}
#endif

#endif /* BMS_SOC_DISPLAY_H */
