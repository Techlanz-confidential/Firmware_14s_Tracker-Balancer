/******************************************************************************

@file  app_main.c

@brief This file contains the application main functionality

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

******************************************************************************


*****************************************************************************/

//*****************************************************************************
//! Includes
//*****************************************************************************
#include "ti_ble_config.h"
#include "ti/ble/app_util/framework/bleapputil_api.h"
#include "app_main.h"

#include "2_AFE_Layer/bms_core.h"
#include "3_BLE/bms_telemetry.h"
#include "5_Storage/bms_thresholds.h"
#include "7_Recovery/bms_recovery.h"

/* Start-up steps in the reset record (BMS_RECOVERY_STARTUP code). */
#define APP_START_TELEMETRY  (1u) /* GATT service or its timer          */
#define APP_START_PERIPHERAL (2u) /* advertising sets / GAP handlers    */

//*****************************************************************************
//! Defines
//*****************************************************************************

//*****************************************************************************
//! Globals
//*****************************************************************************

// Parameters that should be given as input to the BLEAppUtil_init function
BLEAppUtil_GeneralParams_t appMainParams =
{
    .taskPriority = 1,
    .taskStackSize = 1024,
    .profileRole = (BLEAppUtil_Profile_Roles_e)(HOST_CONFIG),
    .addressMode = DEFAULT_ADDRESS_MODE,
    .deviceNameAtt = attDeviceName,
    .pDeviceRandomAddress = pRandomAddress,
};

#if defined( HOST_CONFIG ) && ( HOST_CONFIG & ( PERIPHERAL_CFG | CENTRAL_CFG ) )
BLEAppUtil_PeriCentParams_t appMainPeriCentParams =
{
#if defined( HOST_CONFIG ) && ( HOST_CONFIG & ( PERIPHERAL_CFG ) )
 .connParamUpdateDecision = DEFAULT_PARAM_UPDATE_REQ_DECISION,
#endif //#if defined( HOST_CONFIG ) && ( HOST_CONFIG & ( PERIPHERAL_CFG ) )

#ifdef GAP_BOND_MGR
 .gapBondParams = &gapBondParams
#endif //GAP_BOND_MGR
};
#else //observer || broadcaster
BLEAppUtil_PeriCentParams_t appMainPeriCentParams;
#endif //#if defined( HOST_CONFIG ) && ( HOST_CONFIG & ( PERIPHERAL_CFG | CENTRAL_CFG ) )



//*****************************************************************************
//! Functions
//*****************************************************************************

/*********************************************************************
 * @fn      criticalErrorHandler
 *
 * @brief   Application task entry point
 *
 * @return  none
 */
void criticalErrorHandler(int32 errorCode , void* pInfo)
{
    /*
     * BLEAppUtil (SDK 9.23) stores this callback but never calls it; the
     * stack's fatal errors arrive in AssertHandler (main_freertos.c) instead.
     * Kept for the BLEAppUtil_init signature.
     */
    (void)errorCode;
    (void)pInfo;
}

/*********************************************************************
 * @fn      App_StackInitDone
 *
 * @brief   This function will be called when the BLE stack init is
 *          done.
 *          It should call the applications modules start functions.
 *
 * @return  none
 */
void App_StackInitDoneHandler(gapDeviceInitDoneEvent_t *deviceInitDoneData)
{
    bStatus_t status = SUCCESS;
    static BmsThresholds bmsThresholds;
    BmsThresholds_Source bmsSource;

    (void)deviceInitDoneData;

    /*
     * BMS, in place of TI's sample GATT service and menu. Thresholds come from
     * NVM (RAM defaults if absent), here in the BLE task as the NV API
     * requires. Then the telemetry service, then the 10 ms timer and BMS
     * software interrupt, which apply and verify the thresholds on the AFE.
     */
    bmsSource = BmsThresholds_Load(&bmsThresholds);
    status = BmsTelemetry_Start(&bmsThresholds, bmsSource);
    if (status != SUCCESS)
    {
        /*
         * No GATT service or no service timer: the board could never be read
         * or serviced. Reset once (the AFE engine has not started this boot,
         * so it cannot be inside CONFIG_UPDATE); if the retry fails too, stay
         * up: a reset loop would only hide a build or memory problem.
         */
        if (BmsRecovery_StartupMayReset(BmsRecovery_Last()) == true)
        {
            BmsRecovery_ResetNow(BMS_RECOVERY_STARTUP, APP_START_TELEMETRY, (uint8_t)status);
        }
    }

    /* A false start is retried by every telemetry service pass: no reset. */
    (void)BmsCore_Start(&bmsThresholds);

    // Peripheral role: advertise and accept the central's connection.
    status = Peripheral_start();
    
    /*Recovery Reason of BLE Stack why it may have reset*/
    if ((status != SUCCESS) && (BmsRecovery_StartupMayReset(BmsRecovery_Last()) == true))
    {
        /* Not advertising: nobody can connect. Reset once, after the AFE
         * engine is out of CONFIG_UPDATE (served by the telemetry pass). */
        BmsRecovery_Request(BMS_RECOVERY_STARTUP, APP_START_PERIPHERAL, (uint8_t)status);
    }

    /*
     * Answers the central's connection-parameter requests and watches for
     * HCI hardware errors. Without it a central's update request goes
     * unanswered (the central may end the link, the board advertises again):
     * degraded, not dead, so no reset.
     */
    (void)Connection_start();
}

/*********************************************************************
 * @fn      appMain
 *
 * @brief   Application main function
 *
 * @return  none
 */
void appMain(void)
{
    // Call the BLEAppUtil module init function
    BLEAppUtil_init(&criticalErrorHandler, &App_StackInitDoneHandler,
                    &appMainParams, &appMainPeriCentParams);
}
