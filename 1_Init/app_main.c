/******************************************************************************

@file  app_main.c

@brief Application entry point and bare-metal-style initialization flow.

Group: WCS, BTS
Target Device: cc23xx

******************************************************************************

 Copyright (c) 2022-2026, Texas Instruments Incorporated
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

*****************************************************************************/

/*
 * From main() to the running application
 *
 *   main() (main_freertos.c)
 *     |  SystemRecovery_Init, Board_init, BmsSocDisplay_Start
 *   appMain()                          creates TI's BLE application task
 *     |
 *   vTaskStartScheduler()              FreeRTOS runs from here on
 *     |
 *   App_StackInitDoneHandler()         BLE task, once, when the radio stack is ready
 *     |-- 1 App_InitPersistentStorage  settings, thresholds, usage, fault log from flash
 *     |-- 2 App_InitNonBleHardware     AFE and protection (its own 10 ms clock), then the watchdog
 *     |-- 3 App_InitBleServices        GATT service, advertising, connection events, OAD
 *     +-- 4 App_InitScheduler          App_RunScheduledTasks below
 *
 * Protection starts before BLE, so a radio problem cannot delay it. After this, two things drive the firmware:
 *
 *   core SWI (bms_core.c), every 10 ms    AFE readings, protection, SOC and state models, balancing
 *   BLE task (App_RunScheduledTasks), every 100 ms  everything that may be slow: flash, BLE, display, buzzer
 *
 * The SWI interrupts the BLE task at any time. A blocked BLE task therefore delays no protection.
 */
#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/rtc.h)
/* clang-format on */

#include "ti_ble_config.h"
#include "ti/ble/app_util/framework/bleapputil_api.h"
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"
#include "ti/ble/stack_util/health_toolkit/assert.h"
#include "app_main.h"

extern void AssertHandler(uint8_t assertCause, uint8_t assertSubcause);

#include "1_Init/bms_scheduler.h"
#include "2_AFE_Layer/bms_core.h"
#include "1_Init/bms_build_config.h"
#include "3_BLE/bms_telemetry.h"
#include "3_BLE/Profiles/app_oad.h"
#include "4_Models/bms/bms_models.h"
#include "5_Storage/bms_config.h"
#include "5_Storage/bms_current_cal.h"
#include "5_Storage/bms_fault_log.h"
/* #include "5_Storage/bms_flight_log.h" */ /* flight logs disabled */
#include "5_Storage/bms_thresholds.h"
#include "5_Storage/bms_usage.h"
#include "6_SOC_Indicator/bms_buzzer.h"
#include "6_SOC_Indicator/bms_soc_display.h"
#include "6_SOC_Indicator/bms_find.h"
#include "7_Recovery/system_recovery.h"

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

/* Task periods, ms. All are multiples of 100, so that one wake-up serves every task that is due. In low power
 * the scheduler wakes every 2 s and runs all of them. The array below holds the initial periods. */
#define PERIOD_FAST_MS    (100u)  /* I2C recovery and buzzer pattern, configuration, BLE frames */
#define PERIOD_DISPLAY_MS (200u)  /* SOC display, find-my-battery, power mode                   */
#define PERIOD_SERVICE_MS (300u)  /* watchdog feed and pending resets, fault log                */
#define PERIOD_SECOND_MS  (1000u) /* usage time, clock, cycle checkpoint                        */

/*============================================================================*/
/*                             BLE STACK PARAMS                               */
/*============================================================================*/

BLEAppUtil_GeneralParams_t appMainParams = {
    .taskPriority = 1,
    /* 2048 B covers BLEAppUtil + BmsTlm_BuildAckFrame + BmsConfig/Thresholds + NVOCMP compaction. */
    .taskStackSize = 2048,
    .profileRole = (BLEAppUtil_Profile_Roles_e)(HOST_CONFIG),
    .addressMode = DEFAULT_ADDRESS_MODE,
    .deviceNameAtt = attDeviceName,
    .pDeviceRandomAddress = pRandomAddress,
};

#if defined(HOST_CONFIG) && (HOST_CONFIG & (PERIPHERAL_CFG | CENTRAL_CFG))
BLEAppUtil_PeriCentParams_t appMainPeriCentParams = {
#if defined(HOST_CONFIG) && (HOST_CONFIG & (PERIPHERAL_CFG))
    .connParamUpdateDecision = DEFAULT_PARAM_UPDATE_REQ_DECISION,
#endif
#ifdef GAP_BOND_MGR
    .gapBondParams = &gapBondParams
#endif
};
#else
BLEAppUtil_PeriCentParams_t appMainPeriCentParams;
#endif

/*============================================================================*/
/*                          BARE-METAL TASK WRAPPERS                          */
/*============================================================================*/

/**
 * @brief Scheduler task: clear hardware watchdog and service deferred safe resets.
 *
 * @param[in] nowMs  Current scheduler millisecond timestamp (unused).
 */
static void App_TaskWatchdogAndRecovery(uint32_t nowMs)
{
    (void)nowMs;
    SystemRecovery_Process(BmsTelemetry_SaveBeforeReset);
}

/**
 * @brief Scheduler task: reopen the I2C driver in task context when requested by SWI.
 *
 * @param[in] nowMs  Current scheduler millisecond timestamp (unused).
 */
static void App_TaskAfeRecovery(uint32_t nowMs)
{
    (void)nowMs;
    BmsCore_ServiceFromTask();
    /* Step buzzer state machine at 100 ms resolution (hits every Short-Short-Long-Short edge). */
    BmsBuzzer_Service(BmsCore_LowPower() == false, BmsAfe_Reg2State() == BMS_AFE_REG2_LIVE_ON, BmsCore_HasActiveFault(),
                      BmsCore_WarningMask() != 0u, BmsCore_UptimeMs());
}

/**
 * @brief Scheduler task: update RTC usage seconds, Unix clock, and NVM cycle checkpoints.
 *
 * @param[in] nowMs  Current scheduler millisecond timestamp (unused).
 */
static void App_TaskUsageAndClock(uint32_t nowMs)
{
    static bool linked;
    bool linkNow = (linkDB_NumActive() != 0u);
    bool shutdown = false;

    (void)nowMs;
    if ((linked == true) && (linkNow == false))
    {
        BmsUsage_SaveSoon(); /* what the app last showed is what comes back */
    }
    linked = linkNow;
    if (BmsCore_TakeShutdown() == true) /* empty: store everything, then the AFE takes our supply away */
    {
        BmsUsage_SaveSoon(); /* written by BmsUsage_Update below */
        BmsTelemetry_SaveBeforeReset();
        shutdown = true;
    }
    BmsUsage_NoteSoc(BmsModels_ReadySoc());
    BmsUsage_Update(RTCGet48BitTime8Us(), BmsModels_TotalCycles(), BmsModels_CycleProgress());
    SystemRecovery_SaveClock(BmsUsage_Epoch());
    if (shutdown == true)
    {
        BmsAfe_RequestShutdown();
    }
    OAD_ProcessBootConfirmation();
}

/**
 * @brief Scheduler task: drive the UART2 SOC indicator and REG2 display power session.
 *
 * @param[in] nowMs  Current scheduler millisecond timestamp (unused).
 */
static void App_TaskSocDisplay(uint32_t nowMs)
{
    uint32_t uptimeMs = BmsCore_UptimeMs();

    (void)nowMs;
    BmsSocDisplay_Service(linkDB_NumActive() != 0u);
    /* Find-my-battery has the same period. */
    BmsFind_Service(uptimeMs, BmsCore_LowPower() == false);
}

/*============================================================================*/
/*                         ORDERED STARTUP STAGES                             */
/*============================================================================*/

/**
 * @brief Stage 1: Load NVM thresholds, usage/cycles, fault log (60 s suppression), and config.
 *
 * @param[out] thresholds  Loaded protection thresholds.
 * @param[out] source       Threshold source (NVM or defaults).
 */
static void App_InitPersistentStorage(BmsThresholds *thresholds, BmsThresholds_Source *source)
{
    /* Load stored pack geometry, balancing deltas, and user config fields. */
    (void)BmsConfig_Load();
    /* Restore OV/UV/temperature protection thresholds from NVM (or defaults). */
    BmsThresholds_SetOldTempDelay(BmsConfig_Live()->otDelayMs);
    *source = BmsThresholds_Load(thresholds);
    /* Seed usage/epoch timer from the 48-bit CC2340 RTC and NVM checkpoint. */
    BmsUsage_Start(RTCGet48BitTime8Us());
    /* A reset without a power cut (watchdog, assert, OTA) keeps the synced clock. */
    (void)BmsUsage_SetEpoch(SystemRecovery_GetSavedClock()); /* 0 is refused: wait for the app */
    /* Restore whole charge-cycle counter for the MATLAB SOC/cycle estimator. */
    BmsModels_RestoreCycles(BmsUsage_SavedCycles(), BmsUsage_SavedProgress());
    BmsModels_RestoreSoc(BmsUsage_SavedSoc());
    /* Initialize persistent fault ring buffer and arm 60 s startup suppression. */
    BmsFaultLog_Init(BmsCore_UptimeSeconds());
    /* Flight logs disabled and commented out (re-enable when flight-summary algorithm lands). */
    /* BmsFlightLog_Init(); */
    if (BMS_CURRENT_SENSING)
    {
        BmsCurrentCal_Load(); /* multi-point current calibration */
    }
}

/**
 * @brief Stage 3: Start BLE GATT telemetry, peripheral advertising, and connection handling.
 *
 * @param[in] thresholds  Loaded protection thresholds.
 * @param[in] source        Threshold source (NVM or defaults).
 */
static void App_InitBleServices(const BmsThresholds *thresholds, BmsThresholds_Source source)
{
    bStatus_t status;

    /* Register custom 0xFFF0 GATT service and initial telemetry thresholds. */
    status = BmsTelemetry_Start(thresholds, source);
    if ((status != SUCCESS) && (SystemRecovery_CanRetryStartup() == true))
    {
        SystemRecovery_ResetNow(true);
    }

    /* Bring up GAP peripheral advertising set with live telemetry payload. */
    status = Peripheral_start();
    if ((status != SUCCESS) && (SystemRecovery_CanRetryStartup() == true))
    {
        SystemRecovery_RequestReset(true);
    }

    /* Register GAP connection, parameter update, GATT flow, and HCI error handlers. */
    status = Connection_start();
    if ((status != SUCCESS) && (SystemRecovery_CanRetryStartup() == true))
    {
        SystemRecovery_RequestReset(true);
    }

#ifdef OAD_CFG
    (void)OAD_Start();
#endif
}

/**
 * @brief Stage 2: Initialize the 10 ms AFE/DIO23 core engine and 20 s hardware watchdog.
 *
 * @param[in] thresholds  Loaded protection thresholds.
 */
static void App_InitNonBleHardware(const BmsThresholds *thresholds)
{
    bool wdtActive;

    /* Start the 10 ms ClockP/SwiP BMS acquisition, DIO23 cutoff, and balancing core. */
    /* On failure the core owns the DIO23 inhibit and reports BMS_CORE_CUT_STARTUP. */
    (void)BmsCore_Start(thresholds);
    /* Start the 20 s LFCLK hardware watchdog that keeps running during standby. */
    wdtActive = SystemRecovery_StartWatchdog();
    /* Expose watchdog status inside telemetry frame 0xAD for diagnostics. */
    BmsTelemetry_SetWatchdogActive(wdtActive);
}

/* The timer only wakes the BLE task. These are cooperative services, not
 * eight RTOS threads. Acquisition and cutoff stay in the independent core SWI. */
enum
{
    TASK_WATCHDOG,
    TASK_AFE,
    TASK_USAGE,
    TASK_FAULT_LOG,
    TASK_CONFIG,
    TASK_DISPLAY,
    TASK_POWER,
    TASK_BLE,
    APP_TASK_COUNT
};
_Static_assert(APP_TASK_COUNT <= BMS_SCHED_MAX_TASKS, "too many timer slots");

static const uint16_t initialPeriodMs[APP_TASK_COUNT] = {
    [TASK_WATCHDOG] = PERIOD_SERVICE_MS,
    [TASK_AFE] = PERIOD_FAST_MS,
    [TASK_USAGE] = PERIOD_SECOND_MS,
    [TASK_FAULT_LOG] = PERIOD_SERVICE_MS,
    [TASK_CONFIG] = PERIOD_FAST_MS,
    [TASK_DISPLAY] = PERIOD_DISPLAY_MS,
    [TASK_POWER] = PERIOD_DISPLAY_MS,
    [TASK_BLE] = PERIOD_FAST_MS,
};

/* Read top to bottom. Each service runs at most once per pass.
 * Power sync can change the BLE interval before the last check. */
uint8_t App_RunScheduledTasks(uint32_t nowMs)
{
    uint8_t ran = 0u;
    if (BmsSched_TaskDue(TASK_WATCHDOG))
    {
        App_TaskWatchdogAndRecovery(nowMs);
        ran++;
    }
    if (BmsSched_TaskDue(TASK_AFE))
    {
        App_TaskAfeRecovery(nowMs);
        ran++;
    }
    if (BmsSched_TaskDue(TASK_USAGE))
    {
        App_TaskUsageAndClock(nowMs);
        ran++;
    }
    if (BmsSched_TaskDue(TASK_FAULT_LOG))
    {
        BmsTelemetry_ServiceFaultLog(nowMs);
        ran++;
    }
    if (BmsSched_TaskDue(TASK_CONFIG))
    {
        BmsTelemetry_ServiceConfig(nowMs);
        ran++;
    }
    if (BmsSched_TaskDue(TASK_DISPLAY))
    {
        App_TaskSocDisplay(nowMs);
        ran++;
    }
    if (BmsSched_TaskDue(TASK_POWER))
    {
        BmsTelemetry_SyncPowerMode(nowMs);
        ran++;
    }
    if (BmsSched_TaskDue(TASK_BLE))
    {
        BmsTelemetry_ServiceBle(nowMs);
        ran++;
    }
    return ran;
}

static void App_InitScheduler(void)
{
    bool started = BmsSched_Init(RTCGet48BitTime8Us(), initialPeriodMs, APP_TASK_COUNT);
    BmsTelemetry_SetBleTaskId(TASK_BLE);
    started = started && BmsSched_StartTimer();
    if ((started == false) && (SystemRecovery_CanRetryStartup() == true))
    {
        SystemRecovery_RequestReset(true);
    }
}

/*============================================================================*/
/*                           TI SDK ENTRY POINTS                              */
/*============================================================================*/

/**
 * @brief Critical stack/framework error handler forwarding fatal BLE errors to AssertHandler().
 *
 * @param[in] errorCode  Stack or framework error status code.
 * @param[in] pInfo      Optional error context pointer (unused).
 */
void criticalErrorHandler(int32 errorCode, void *pInfo)
{
    (void)pInfo;
    AssertHandler(HAL_ASSERT_CAUSE_INTERNAL_ERROR, (uint8_t)errorCode);
}

/**
 * @brief BLE stack initialization callback: executes the 4-stage bare-metal startup sequence.
 *
 * @param[in] deviceInitDoneData  TI BLE stack device init completion event (unused).
 */
void App_StackInitDoneHandler(gapDeviceInitDoneEvent_t *deviceInitDoneData)
{
    static BmsThresholds app_thresholds;
    BmsThresholds_Source source;

    (void)deviceInitDoneData;

    /* Stage 1: Load NVM thresholds, usage history, fault log, and config. */
    App_InitPersistentStorage(&app_thresholds, &source);
    /* Stage 2: Start AFE polling, DIO23 protection, balancing, and watchdog. */
    App_InitNonBleHardware(&app_thresholds);
    /* Stage 3: Register GATT telemetry service, advertising, and GAP events. */
    App_InitBleServices(&app_thresholds, source);
    /* Stage 4: Set the cooperative service periods and arm wakeup timer. */
    App_InitScheduler();
}

/**
 * @brief Initialize BLEAppUtil task and register the stack-init completion handler.
 */
void appMain(void)
{
    BLEAppUtil_init(&criticalErrorHandler, &App_StackInitDoneHandler, &appMainParams, &appMainPeriCentParams);
}
