/******************************************************************************

 @file  main_freertos.c

 @brief main entry of the BLE stack sample application.

 Group: WCS, BTS
 Target Device: cc23xx

 ******************************************************************************
 
 Copyright (c) 2013-2026, Texas Instruments Incorporated
 All rights reserved.

 Redistribution and use in source and binary forms, with or without
 modification, are permitted provided that the following conditions
 are met:

 *  Redistributions of source code must retain the above copyright
    notice, this list of conditions and the following disclaimer.

 *  Redistributions in binary form must reproduce the above copyright
    notice, this list of conditions and the following disclaimer in the
    documentation and/or other materials provided with the distribution.

 *  Neither the name of Texas Instruments Incorporated nor the names of
    its contributors may be used to endorse or promote products derived
    from this software without specific prior written permission.

 THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT OWNER OR
 CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS;
 OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY,
 WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE,
 EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

 ******************************************************************************
 
 
 *****************************************************************************/

/*******************************************************************************
 * INCLUDES
 */

/* RTOS header files */
#include <FreeRTOS.h>
#include <stdint.h>
#include <task.h>
#ifdef __ICCARM__
#include <DLib_Threads.h>
#endif
#include <ti/drivers/Power.h>
#include <ti/devices/DeviceFamily.h>

#include "ti/ble/stack_util/icall/app/icall.h"
#include "ti/ble/stack_util/health_toolkit/assert.h"
#include "ti/ble/stack_util/bcomdef.h"

#ifndef USE_DEFAULT_USER_CFG
#include "ti/ble/app_util/config/ble_user_config.h"
// BLE user defined configuration
icall_userCfg_t user0Cfg = BLE_USER_CFG;
#endif // USE_DEFAULT_USER_CFG

#ifdef MS_OAD
#include "ti/ble/profiles/oad/ms_oad_profile.h"
#endif

/*******************************************************************************
 * MACROS
 */

/*******************************************************************************
 * CONSTANTS
 */

/*******************************************************************************
 * TYPEDEFS
 */

/*******************************************************************************
 * LOCAL VARIABLES
 */

/*******************************************************************************
 * GLOBAL VARIABLES
 */

/*******************************************************************************
 * EXTERNS
 */
extern void appMain(void);
extern void AssertHandler(uint8 assertCause, uint8 assertSubcause);

#include "7_Recovery/system_recovery.h" /* clock retention and fatal resets */
#include "6_SOC_Indicator/bms_soc_display.h"

/*
 * Reset vector -> C runtime (copies .data, clears .bss, skips .TI.noinit) -> main()
 *
 *   main()
 *     |-- SystemRecovery_Init()    take over the clock kept in SRAM, consume the startup retry marker
 *     |-- assert callbacks         a fatal BLE stack error ends in AssertHandler() -> reset
 *     |-- Board_init()             SysConfig pins, power driver
 *     |-- BmsSocDisplay_Start()    hold the display's UART pin Low while the display has no supply
 *     |-- appMain()                create the BLE application task (app_main.c)
 *     +-- vTaskStartScheduler()    never returns
 *
 * The rest of the start-up continues in App_StackInitDoneHandler() (app_main.c).
 */
int main(void)
{
    /* Restore the clock and consume the one-shot startup retry guard. */
    SystemRecovery_Init();

    /* Forward fatal BLE errors to the reset handler. */
    halAssertCback = AssertHandler;
    RegisterAssertCback(AssertHandler);

    /* Initialize SysConfig GPIOs (including DIO23 High, DIO10 PullDown, I2C, UART2),
   * Power driver, and RTC clock domain from Board_init(). */
    Board_init();
    /* Hold DIO20/UART2 SOC display TX parked in low state immediately after GPIO init. */
    BmsSocDisplay_Start();

    /* Populate user0Cfg (icall_userCfg_t from ble_user_config.c) with DPL timer scale. */
    user0Cfg.appServiceInfo->timerTickPeriod = ICall_getTickPeriod();
    user0Cfg.appServiceInfo->timerMaxMillisecond = ICall_getMaxMSecs();

    /* Initialize BLEAppUtil task (and register App_StackInitDoneHandler). */
#if defined(MS_OAD)
    if (MSOAD_InitIfRequired() == false)
    {
#ifndef MS_OAD_HALF_MODE_BUILD
        appMain();
#endif
    }
#else // !defined(MS_OAD)
    appMain();
#endif

    /* Hand control to FreeRTOS scheduler (never returns). */
    vTaskStartScheduler();

    return 0;
}

/**
 * @brief FreeRTOS stack overflow callback forwarding to AssertHandler().
 *
 * @param[in] pxTask      Task handle of the overflowing FreeRTOS task.
 * @param[in] taskName    Null-terminated task name string.
 */
void vApplicationStackOverflowHook(TaskHandle_t pxTask, char *taskName)
{
    (void)pxTask;

    /* Forward task overflow to AssertHandler with HAL_ASSERT_CAUSE_STACK_OVERFLOW_ERROR
     * and the overflowing task name's first ASCII character as assertSubcause. */
    AssertHandler(HAL_ASSERT_CAUSE_STACK_OVERFLOW_ERROR, (taskName != NULL) ? (uint8_t)taskName[0] : 0u);
}

/**
 * @fn          AssertHandler
 *
 * @brief       This is the Application's callback handler for asserts raised
 *              in the stack.  When EXT_HAL_ASSERT is defined in the Stack Wrapper
 *              project this function will be called when an assert is raised,
 *              and can be used to observe or trap a violation from expected
 *              behavior.
 *
 * @param[in]   assertCause     Assert cause as defined in hal_assert.h.
 * @param[in]   assertSubcause  Optional assert subcause (or task initial letter on overflow).
 */
void AssertHandler(uint8_t assertCause, uint8_t assertSubcause)
{
    /*
     * Every cause TI's BLE5-Stack guide lists here is unrecoverable for the
     * stack: OUT_OF_MEMORY (link managers / SM could not allocate a critical
     * callback), ICALL_ABORT, ICALL_TIMEOUT ("usually means that the stack has
     * hung"), INTERNAL_ERROR, WRONG_API_CALL, HW/HARDWARE_ERROR (also HCI
     * hardware error events, app_connection.c), RF_DRIVER_ERROR,
     * UNEXPECTED_ERROR, STACK_OVERFLOW_ERROR (vApplicationStackOverflowHook)
     * and LL_INIT_RNG_NOISE_FAILURE ("Device must be reset ... Power_reset()
     * MUST be called"). TI's example spins in all of them; for production TI
     * recommends removing the spin locks. Reset immediately.
     * The BQ76952 keeps protecting meanwhile (no AFE command is sent).
     *
     * TI's own halAssertHandler does the same when built with HAL_ASSERT_RESET.
     *
     * Debug: build with BMS_RECOVERY_SPIN_ON_ASSERT=1 to keep TI's spin lock
     * and inspect the call stack in the debugger.
     */
#if (BMS_RECOVERY_SPIN_ON_ASSERT != 0)
    /* Debug build: halt CPU inside spinlock so CCS debugger can inspect call stack. */
    (void)assertCause;
    (void)assertSubcause;
    HAL_ASSERT_SPINLOCK;
#else
    (void)assertCause;
    (void)assertSubcause;
    SystemRecovery_ResetNow(false);
#endif
}

/*******************************************************************************
 */
