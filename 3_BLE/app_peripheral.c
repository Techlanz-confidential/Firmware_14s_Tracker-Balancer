/******************************************************************************

@file  app_peripheral.c

@brief This example file demonstrates how to activate the peripheral role with
the help of BLEAppUtil APIs.

Two structures are used for event handling, one for connection events and one
for advertising events.
In each, eventMask is used to specify the events that will be received
and handled.
In addition, fill the BLEAppUtil_AdvInit_t structure with variables generated
by the Sysconfig.

In the events handler functions, write what actions are done after each event.
In this example, after a connection is made, activation is performed for
re-advertising up to the maximum connections.

In the Peripheral_start() function at the bottom of the file, registration,
initialization and activation are done using the BLEAppUtil API functions,
using the structures defined in the file.

More details on the functions and structures can be seen next to the usage.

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

#if defined( HOST_CONFIG ) && ( HOST_CONFIG & ( PERIPHERAL_CFG ) )

//*****************************************************************************
//! Includes
//*****************************************************************************
#include "bms_telemetry.h"
#include "2_AFE_Layer/bms_core.h"
#include "bms_advertise.h"
#include "ti_ble_config.h"
#include "ti/ble/app_util/framework/bleapputil_api.h"
#include "ti/ble/stack_util/health_toolkit/assert.h"
#include "1_Init/app_main.h"
#include "7_Recovery/bms_recovery.h"
#include "6_SOC_Indicator/bms_find.h"

//*****************************************************************************
//! Prototypes
//*****************************************************************************
void Peripheral_GAPConnEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData);
static void Peripheral_GAPAdvEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData);

//*****************************************************************************
//! Globals
//*****************************************************************************

BLEAppUtil_EventHandler_t peripheralConnHandler =
{
    .handlerType    = BLEAPPUTIL_GAP_CONN_TYPE,
    .pEventHandler  = Peripheral_GAPConnEventHandler,
    .eventMask      = BLEAPPUTIL_LINK_ESTABLISHED_EVENT |
                      BLEAPPUTIL_LINK_TERMINATED_EVENT,
};

BLEAppUtil_EventHandler_t peripheralAdvHandler =
{
    .handlerType    = BLEAPPUTIL_GAP_ADV_TYPE,
    .pEventHandler  = Peripheral_GAPAdvEventHandler,
    .eventMask      = BLEAPPUTIL_ADV_INSUFFICIENT_MEMORY,
};

//! Stores adv handles
uint8_t peripheralAdvHandles[BLE_CONFIG_NUM_ADV_SETS];

/**
 * @brief Start SysConfig advertising sets and report any non-benign radio/stack failure.
 */
static bStatus_t Peripheral_StartAdvChecked(void)
{
    uint8_t   u8AdvStatuses[BLE_CONFIG_NUM_ADV_SETS];
    bStatus_t eWorst = SUCCESS;
    int       i;

    /* Ask SysConfig helper to enable all advertising sets and collect per-set results. */
    BleConfig_startAdvSets(peripheralAdvHandles, u8AdvStatuses, BLE_CONFIG_NUM_ADV_SETS);
    for (i = 0; i < BLE_CONFIG_NUM_ADV_SETS; i++)
    {
        /* Treat already-active as benign; latch BLE fault bit on any real start failure. */
        if ((u8AdvStatuses[i] != SUCCESS) && (u8AdvStatuses[i] != bleAlreadyInRequestedMode))
        {
            BmsTelemetry_ReportRadioFault(true);
            eWorst = u8AdvStatuses[i];
        }
    }

    return eWorst;
}

/**
 * @brief Handle GAP advertising heap/radio memory exhaustion events cleanly.
 *
 * @param[in] event     BLEAppUtil GAP advertising event ID.
 * @param[in] pMsgData  Advertising event payload (NULL on insufficient-memory events).
 */
static void Peripheral_GAPAdvEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData)
{
    (void)pMsgData;

    /* Avoid acting on discardable ADV_END_AFTER_DISABLE callbacks; BmsAdv + conn handlers restart adv. */
    if (event == BLEAPPUTIL_ADV_INSUFFICIENT_MEMORY)
    {
        /* Stack heap/radio buffer exhausted during advertising: request deferred safe reset. */
        BmsTelemetry_ReportRadioFault(true);
        BmsRecovery_Request(BMS_RECOVERY_STACK_ASSERT, HAL_ASSERT_CAUSE_OUT_OF_MEMORY, 0u);
    }
}

//*****************************************************************************
//! Functions
//*****************************************************************************

/*********************************************************************
 * @fn      Peripheral_GAPConnEventHandler
 *
 * @brief   The purpose of this function is to handle connection related
 *          events that rise from the GAP and were registered in
 *          @ref BLEAppUtil_registerEventHandler
 *
 * @param   event - message event.
 * @param   pMsgData - pointer to message data.
 *
 * @return  none
 */
void Peripheral_GAPConnEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData)
{
    switch(event)
    {
        case BLEAPPUTIL_LINK_ESTABLISHED_EVENT:
        {
            /* Verify link actually came up (failed establishments like 0x3E also arrive here). */
            if (((const gapEstLinkReqEvent_t *)pMsgData)->hdr.status != SUCCESS)
            {
                /* Keep true active link count (usually false) so low-power Sleep is not blocked. */
                BmsCore_SetConnected(linkDB_NumActive() != 0u);
                /* Restart advertising immediately after a failed peer connection attempt. */
                (void)Peripheral_StartAdvChecked();
                break;
            }

            /* Low power (chart Sleep, slow advertising) before this link: the connection
             * itself is the wake-up, and it starts find-my-battery (REG2 + buzzer). Read
             * before SetConnected, whose SWI starts leaving low power at once. */
            bool bWokeFromSleep = BmsCore_LowPower();

            /* Notify core AFE engine and state chart that a central is now connected (exits Sleep). */
            BmsCore_SetConnected(true);
            /* Awake scheduler and telemetry cadence now, not at the next 2 s low-power wake. */
            BmsTelemetry_LinkUp();

            if (bWokeFromSleep == true)
            {
                BmsFind_Start(BMS_FIND_SRC_CONNECT, BmsCore_UptimeMs());
            }
            /* Re-advertise only if remaining connection slots exist (maxConnNum == 1 on this board). */
            if(linkDB_NumActive() < linkDB_NumConns())
            {
                /* Start advertising since there is room for more connections */
                (void)Peripheral_StartAdvChecked();
            }
            else
            {
                /* Stop advertising since there is no room for more connections */
                BleConfig_stopAdvSets(peripheralAdvHandles, NULL, BLE_CONFIG_NUM_ADV_SETS);
            }
            break;
        }

        case BLEAPPUTIL_LINK_TERMINATED_EVENT:
        {
            /* Cast generic message header to gapTerminateLinkEvent_t holding handle & HCI reason. */
            const gapTerminateLinkEvent_t *terminated = (const gapTerminateLinkEvent_t *)pMsgData;
            /* Sync connected state from linkDB so BMS can return to Sleep if idle. */
            BmsCore_SetConnected(linkDB_NumActive() != 0u);
            /* Notify telemetry service to clear pending commands, CCCs, and increment disconnect count. */
            BmsTelemetry_LinkTerminated(terminated->connectionHandle, terminated->reason);
            /* Resume discoverable advertising for future central connections. */
            (void)Peripheral_StartAdvChecked();
            break;
        }

        default:
        {
            break;
        }
    }
}

/*********************************************************************
 * @fn      Peripheral_start
 *
 * @brief   This function is called after stack initialization,
 *          the purpose of this function is to initialize and
 *          register the specific events handlers of the peripheral
 *          application module
 *
 * @return  SUCCESS, errorInfo
 */
bStatus_t Peripheral_start()
{
    bStatus_t status = SUCCESS;

    /* Register GAP establish/terminate callback handler with BLEAppUtil. */
    status = BLEAppUtil_registerEventHandler(&peripheralConnHandler);
    if(status != SUCCESS)
    {
        /* Propagate registration failure to Stage 3 startup policy. */
        return(status);
    }

    /* Register GAP advertising fault/recovery handler with BLEAppUtil. */
    status = BLEAppUtil_registerEventHandler(&peripheralAdvHandler);
    if(status != SUCCESS)
    {
        return(status);
    }

    /* Initialize SysConfig advertising sets and inspect per-set creation status. */
    uint8_t peripheralAdvHandlesStatuses[BLE_CONFIG_NUM_ADV_SETS];
    BleConfig_initAdvSets(peripheralAdvHandles, peripheralAdvHandlesStatuses);
    for (int i = 0; i < BLE_CONFIG_NUM_ADV_SETS; i++)
    {
        /* Abort startup with first non-SUCCESS advertising init code. */
        if (peripheralAdvHandlesStatuses[i] != SUCCESS)
        {
            return(peripheralAdvHandlesStatuses[i]);
        }
    }

    /* Attach primary advertising set handle to BmsAdv_Service() for live pack beacons. */
    BmsAdv_Attach(peripheralAdvHandles[0]);

    /* Begin advertising SysConfig default payload until first BmsAdv_Service() update. */
    status = Peripheral_StartAdvChecked();

    return(status);
}

#endif // ( HOST_CONFIG & ( PERIPHERAL_CFG ) )
