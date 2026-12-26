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
#include "7_Recovery/bms_recovery.h"

/*============================================================================*/
/*                                CONSTANTS                                   */
/*============================================================================*/

#define APP_START_TELEMETRY          (1u)
#define APP_START_PERIPHERAL         (2u)
#define APP_START_CONNECTION         (3u)
#define APP_START_SCHEDULER          (4u)

#define APP_TASK_PERIOD_AFE_REC_MS   (100u)
#define APP_TASK_PERIOD_CONFIG_MS    (100u)
#define APP_TASK_PERIOD_DISPLAY_MS   (200u)
#define APP_TASK_PERIOD_PWRMODE_MS   (200u)
#define APP_TASK_PERIOD_WATCHDOG_MS  (333u)
#define APP_TASK_PERIOD_FAULTLOG_MS  (333u)
#define APP_TASK_PERIOD_BLE_TLM_MS   (100u)
#define APP_TASK_PERIOD_USAGE_MS     (1000u)

/*============================================================================*/
/*                             BLE STACK PARAMS                               */
/*============================================================================*/

BLEAppUtil_GeneralParams_t appMainParams =
{
    .taskPriority          = 1,
    /* 2048 B covers BLEAppUtil + BmsTlm_BuildAckFrame + BmsConfig/Thresholds + NVOCMP compaction. */
    .taskStackSize         = 2048,
    .profileRole           = (BLEAppUtil_Profile_Roles_e)(HOST_CONFIG),
    .addressMode           = DEFAULT_ADDRESS_MODE,
    .deviceNameAtt         = attDeviceName,
    .pDeviceRandomAddress  = pRandomAddress,
};

#if defined( HOST_CONFIG ) && ( HOST_CONFIG & ( PERIPHERAL_CFG | CENTRAL_CFG ) )
BLEAppUtil_PeriCentParams_t appMainPeriCentParams =
{
#if defined( HOST_CONFIG ) && ( HOST_CONFIG & ( PERIPHERAL_CFG ) )
    .connParamUpdateDecision = DEFAULT_PARAM_UPDATE_REQ_DECISION,
#endif
#ifdef GAP_BOND_MGR
    .gapBondParams           = &gapBondParams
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
 * @param[in] u32NowMs  Current scheduler millisecond timestamp (unused).
 */
static void App_TaskWatchdogAndRecovery(uint32_t u32NowMs)
{
    (void)u32NowMs;
    BmsRecovery_Service(BmsTelemetry_SaveBeforeReset);
}

/**
 * @brief Scheduler task: reopen the I2C driver in task context when requested by SWI.
 *
 * @param[in] u32NowMs  Current scheduler millisecond timestamp (unused).
 */
static void App_TaskAfeRecovery(uint32_t u32NowMs)
{
    (void)u32NowMs;
    BmsCore_ServiceFromTask();
    /* Step buzzer state machine at 100 ms resolution (hits every Short-Short-Long-Short edge). */
    BmsBuzzer_Service(BmsCore_LowPower() == false,
                      BmsAfe_Reg2State() == BMS_AFE_REG2_LIVE_ON,
                      BmsCore_HasActiveFault(),
                      BmsCore_WarningMask() != 0u,
                      BmsCore_UptimeMs());
}

/**
 * @brief Scheduler task: update RTC usage seconds, Unix clock, and NVM cycle checkpoints.
 *
 * @param[in] u32NowMs  Current scheduler millisecond timestamp (unused).
 */
static void App_TaskUsageAndClock(uint32_t u32NowMs)
{
    static bool bLinked;
    bool        bLinkNow = (linkDB_NumActive() != 0u);
    bool        bShutdown = false;

    (void)u32NowMs;
    if ((bLinked == true) && (bLinkNow == false))
    {
        BmsUsage_SaveSoon(); /* what the app last showed is what comes back */
    }
    bLinked = bLinkNow;
    if (BmsCore_TakeShutdown() == true) /* empty: store everything, then the AFE takes our supply away */
    {
        BmsUsage_SaveSoon(); /* written by BmsUsage_Update below */
        BmsTelemetry_SaveBeforeReset();
        bShutdown = true;
    }
    BmsUsage_NoteSoc(BmsModels_ReadySoc());
    BmsUsage_Update(RTCGet48BitTime8Us(), BmsModels_TotalCycles(), BmsModels_CycleProgress());
    BmsRecovery_KeepClock(BmsUsage_Epoch());
    if (bShutdown == true)
    {
        BmsAfe_RequestShutdown();
    }
    OAD_ProcessBootConfirmation();
}

/**
 * @brief Scheduler task: drive the UART2 SOC indicator and REG2 display power session.
 *
 * @param[in] u32NowMs  Current scheduler millisecond timestamp (unused).
 */
static void App_TaskSocDisplay(uint32_t u32NowMs)
{
    uint32_t u32UptimeMs = BmsCore_UptimeMs();

    (void)u32NowMs;
    BmsSocDisplay_Service(linkDB_NumActive() != 0u);
    /* Find-my-battery shares this 200 ms task (the scheduler table is full). */
    BmsFind_Service(u32UptimeMs, BmsCore_LowPower() == false);
}

/*============================================================================*/
/*                         ORDERED STARTUP STAGES                             */
/*============================================================================*/

/**
 * @brief Stage 1: Load NVM thresholds, usage/cycles, fault log (60 s suppression), and config.
 *
 * @param[out] pstThresholds  Loaded protection thresholds.
 * @param[out] peSource       Threshold source (NVM or defaults).
 */
static void App_InitPersistentStorage(BmsThresholds *pstThresholds, BmsThresholds_Source *peSource)
{
    /* Load stored pack geometry, balancing deltas, and user config fields. */
    (void)BmsConfig_Load();
    /* Restore OV/UV/temperature protection thresholds from NVM (or defaults). */
    BmsThresholds_SetOldTempDelay(BmsConfig_Live()->otDelayMs);
    *peSource = BmsThresholds_Load(pstThresholds);
    /* Seed usage/epoch timer from the 48-bit CC2340 RTC and NVM checkpoint. */
    BmsUsage_Start(RTCGet48BitTime8Us());
    /* A reset without a power cut (watchdog, assert, OTA) keeps the synced clock. */
    (void)BmsUsage_SetEpoch(BmsRecovery_KeptClock()); /* 0 is refused: wait for the app */
    /* Restore whole charge-cycle counter for the MATLAB SOC/cycle estimator. */
    BmsModels_RestoreCycles(BmsUsage_SavedCycles(), BmsUsage_SavedProgress());
    BmsModels_RestoreSoc(BmsUsage_SavedSoc());
    /* Initialize persistent fault ring buffer and arm 60 s startup suppression. */
    BmsFaultLog_Init(BmsCore_UptimeSeconds());
    /* Flight logs disabled and commented out (re-enable when flight-summary algorithm lands). */
    /* BmsFlightLog_Init(); */
    BmsCurrentCal_Load(); /* multi-point current calibration (buildMode 2) */
}

/**
 * @brief Stage 2: Start BLE GATT telemetry, peripheral advertising, and connection handling.
 *
 * @param[in] pstThresholds  Loaded protection thresholds.
 * @param[in] eSource        Threshold source (NVM or defaults).
 */
static void App_InitBleServices(const BmsThresholds *pstThresholds, BmsThresholds_Source eSource)
{
    bStatus_t eStatus;

    /* Register custom 0xFFF0 GATT service and initial telemetry thresholds. */
    eStatus = BmsTelemetry_Start(pstThresholds, eSource);
    if ((eStatus != SUCCESS) && (BmsRecovery_StartupMayReset(BmsRecovery_Last()) == true))
    {
        BmsRecovery_ResetNow(BMS_RECOVERY_STARTUP, APP_START_TELEMETRY, (uint8_t)eStatus);
    }

    /* Bring up GAP peripheral advertising set with live telemetry payload. */
    eStatus = Peripheral_start();
    if ((eStatus != SUCCESS) && (BmsRecovery_StartupMayReset(BmsRecovery_Last()) == true))
    {
        BmsRecovery_Request(BMS_RECOVERY_STARTUP, APP_START_PERIPHERAL, (uint8_t)eStatus);
    }

    /* Register GAP connection, parameter update, GATT flow, and HCI error handlers. */
    eStatus = Connection_start();
    if ((eStatus != SUCCESS) && (BmsRecovery_StartupMayReset(BmsRecovery_Last()) == true))
    {
        BmsRecovery_Request(BMS_RECOVERY_STARTUP, APP_START_CONNECTION, (uint8_t)eStatus);
    }

#ifdef OAD_CFG
    (void)OAD_Start();
#endif
}

/**
 * @brief Stage 3: Initialize the 10 ms AFE/DIO23 core engine and 20 s hardware watchdog.
 *
 * @param[in] pstThresholds  Loaded protection thresholds.
 */
static void App_InitNonBleHardware(const BmsThresholds *pstThresholds)
{
    bool bWdtActive;

    /* Start the 10 ms ClockP/SwiP BMS acquisition, DIO23 cutoff, and balancing core. */
    /* On failure the core owns the DIO23 inhibit and reports BMS_CORE_CUT_STARTUP. */
    (void)BmsCore_Start(pstThresholds);
    /* Start the 20 s LFCLK hardware watchdog that keeps running during standby. */
    bWdtActive = BmsRecovery_StartWatchdog();
    /* Expose watchdog status inside telemetry frame 0xAD for diagnostics. */
    BmsTelemetry_SetWatchdogActive(bWdtActive);
}

/**
 * @brief Stage 4: Build the bare-metal RTC cooperative schedule and start its wake timer.
 */
static void App_InitScheduler(void)
{
    uint8_t u8BleTaskId = 0u;

    BmsSched_Init(RTCGet48BitTime8Us());

    /* Non-BLE periodic tasks (executed cooperatively in BLE task context). */
    (void)BmsSched_RegisterTask(App_TaskWatchdogAndRecovery, APP_TASK_PERIOD_WATCHDOG_MS, true, NULL);
    
    (void)BmsSched_RegisterTask(App_TaskAfeRecovery,         APP_TASK_PERIOD_AFE_REC_MS,  true, NULL);
    
    (void)BmsSched_RegisterTask(App_TaskUsageAndClock,       APP_TASK_PERIOD_USAGE_MS,    true, NULL);
    
    (void)BmsSched_RegisterTask(BmsTelemetry_ServiceFaultLog, APP_TASK_PERIOD_FAULTLOG_MS, true, NULL);
    
    (void)BmsSched_RegisterTask(BmsTelemetry_ServiceConfig,  APP_TASK_PERIOD_CONFIG_MS,   true, NULL);
    
    (void)BmsSched_RegisterTask(App_TaskSocDisplay,          APP_TASK_PERIOD_DISPLAY_MS,  true, NULL);
    
    (void)BmsSched_RegisterTask(BmsTelemetry_SyncPowerMode,  APP_TASK_PERIOD_PWRMODE_MS,  true, NULL);

    /* BLE advertising and GATT notification stream (period scales 100 ms <-> 2000 ms). */
    if (BmsSched_RegisterTask(BmsTelemetry_ServiceBle, APP_TASK_PERIOD_BLE_TLM_MS, true, &u8BleTaskId) == true)
    {
        BmsTelemetry_SetBleTaskId(u8BleTaskId);
    }

    if ((BmsSched_StartTimer() == false) && (BmsRecovery_StartupMayReset(BmsRecovery_Last()) == true))
    {
        BmsRecovery_Request(BMS_RECOVERY_STARTUP, APP_START_SCHEDULER, 1u);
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
    /* Record unrecoverable BLE framework/radio error in .TI.noinit SRAM and reboot cleanly. */
    AssertHandler(HAL_ASSERT_CAUSE_INTERNAL_ERROR, (uint8_t)errorCode);
}

/**
 * @brief BLE stack initialization callback: executes the 4-stage bare-metal startup sequence.
 *
 * @param[in] deviceInitDoneData  TI BLE stack device init completion event (unused).
 */
void App_StackInitDoneHandler(gapDeviceInitDoneEvent_t *deviceInitDoneData)
{
    static BmsThresholds App_stThresholds;
    BmsThresholds_Source eSource;

    (void)deviceInitDoneData;

    /* Stage 1: Load NVM thresholds, usage history, fault log, and config. */
    App_InitPersistentStorage(&App_stThresholds, &eSource);
    /* Stage 2: Start AFE polling, DIO23 protection, balancing, and watchdog. */
    App_InitNonBleHardware(&App_stThresholds);
    /* Stage 3: Register GATT telemetry service, advertising, and GAP events. */
    App_InitBleServices(&App_stThresholds, eSource);
    /* Stage 4: Register cooperative RTC tasks and arm wakeup timer. */
    App_InitScheduler();
}

/**
 * @brief Initialize BLEAppUtil task and register the stack-init completion handler.
 */
void appMain(void)
{
    BLEAppUtil_init(&criticalErrorHandler, &App_StackInitDoneHandler,
                    &appMainParams, &appMainPeriCentParams);
}
