/******************************************************************************

@file  app_connection.c

@brief Connection events for the BMS peripheral: answers the central's
connection-parameter update requests. (Reduced from TI's basic_ble example.)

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

#if ( HOST_CONFIG & ( CENTRAL_CFG | PERIPHERAL_CFG ) )

//*****************************************************************************
//! Includes
//*****************************************************************************
#include "ti_ble_config.h"
#include "ti/ble/app_util/framework/bleapputil_api.h"
#include "ti/ble/stack_util/health_toolkit/assert.h" /* HAL_ASSERT_CAUSE_HARDWARE_ERROR */
#include "1_Init/app_main.h"
#include "bms_telemetry.h"

//*****************************************************************************
//! Prototypes
//*****************************************************************************
static void Connection_ConnEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData);
static void Connection_HciEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData);
static void Connection_GattEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData);
extern void AssertHandler(uint8_t assertCause, uint8_t assertSubcause); /* main_freertos.c */

//*****************************************************************************
//! Globals
//*****************************************************************************

static BLEAppUtil_EventHandler_t connectionConnHandler =
{
    .handlerType    = BLEAPPUTIL_GAP_CONN_TYPE,
    .pEventHandler  = Connection_ConnEventHandler,
    .eventMask      = BLEAPPUTIL_LINK_PARAM_UPDATE_REQ_EVENT |
                      BLEAPPUTIL_LINK_PARAM_UPDATE_REJECT_EVENT
};

/* The controller's HCI Hardware Error event (TI host_test does the same). */
static BLEAppUtil_EventHandler_t connectionHciHandler =
{
    .handlerType    = BLEAPPUTIL_HCI_GAP_TYPE,
    .pEventHandler  = Connection_HciEventHandler,
    .eventMask      = BLEAPPUTIL_HCI_BLE_HARDWARE_ERROR_EVENT_CODE
};

/* Monitor ATT protocol flow-control violations that would otherwise wedge GATT transfers. */
static BLEAppUtil_EventHandler_t connectionGattHandler =
{
    .handlerType    = BLEAPPUTIL_GATT_TYPE,
    .pEventHandler  = Connection_GattEventHandler,
    .eventMask      = BLEAPPUTIL_ATT_FLOW_CTRL_VIOLATED_EVENT
};

//*****************************************************************************
//! Functions
//*****************************************************************************

/**
 * @brief Answer GAP link-parameter update requests sent by the connected BLE central.
 *
 * @param[in] event     BLEAppUtil event ID dispatched from bleapputil_process.c.
 * @param[in] pMsgData  Pointer to GAP message header (cast to gapUpdateLinkParamReqEvent_t).
 */
static void Connection_ConnEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData)
{
    gapUpdateLinkParamReqEvent_t *pReq;

    /* Check that this callback was triggered by a central connection-parameter update request. */
    if (event == BLEAPPUTIL_LINK_PARAM_UPDATE_REQ_EVENT)
    {
        /* Cast generic BLEAppUtil message header into TI GAP link-parameter request struct. */
        pReq = (gapUpdateLinkParamReqEvent_t *)pMsgData;
        /* Accept zero peripheral latency so notifications ship on every event; reject non-zero latency. */
        BLEAppUtil_paramUpdateRsp(pReq, (pReq->req.connLatency == 0u) ? TRUE : FALSE);
    }
    else if (event == BLEAPPUTIL_LINK_PARAM_UPDATE_REJECT_EVENT)
    {
        /* Record active/latched BLE peripheral fault when central/LL rejects link parameter negotiation. */
        BmsTelemetry_ReportRadioFault(true);
    }
}

/**
 * @brief Handle ATT/GATT protocol faults such as flow-control violations by dropping wedged links.
 *
 * @param[in] event     BLEAppUtil GATT event ID.
 * @param[in] pMsgData  Pointer to gattMsgEvent_t holding connHandle of offending central.
 */
static void Connection_GattEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData)
{
    if ((event == BLEAPPUTIL_ATT_FLOW_CTRL_VIOLATED_EVENT) && (pMsgData != NULL))
    {
        /* Mark BLE fault bit and terminate the violating ATT link so GATT does not wedge. */
        BmsTelemetry_ReportRadioFault(true);
        (void)BLEAppUtil_disconnect(((const gattMsgEvent_t *)pMsgData)->connHandle);
    }
}

/**
 * @brief Trap fatal HCI controller hardware errors and trigger a recorded safe MCU reset.
 *
 * @param[in] event     HCI GAP event ID from the BLE controller via BLEAppUtil.
 * @param[in] pMsgData  Pointer to hciEvt_HardwareError_t containing hardwareCode.
 */
static void Connection_HciEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData)
{
    /* Intercept unrecoverable LL/controller hardware errors before the link hangs silently. */
    if (event == BLEAPPUTIL_HCI_BLE_HARDWARE_ERROR_EVENT_CODE)
    {
        /* Pass HAL_ASSERT_CAUSE_HARDWARE_ERROR + controller hardwareCode to AssertHandler (main_freertos.c). */
        AssertHandler(HAL_ASSERT_CAUSE_HARDWARE_ERROR, ((hciEvt_HardwareError_t *)pMsgData)->hardwareCode);
    }
}

/*********************************************************************
 * @fn      Connection_start
 *
 * @brief   Register the GAP connection and HCI error event handlers during Stage 3 BLE init.
 *
 * @return  SUCCESS if both handlers registered cleanly; otherwise TI bStatus_t error code.
 */
bStatus_t Connection_start(void)
{
    /* Register GAP link-parameter update handler with BLEAppUtil dispatcher. */
    bStatus_t status = BLEAppUtil_registerEventHandler(&connectionConnHandler);

    /* Abort early and propagate stack error if first registration failed. */
    if (status != SUCCESS)
    {
        return status;
    }

    /* Register HCI hardware error handler to catch fatal RF/controller faults. */
    status = BLEAppUtil_registerEventHandler(&connectionHciHandler);
    if (status != SUCCESS)
    {
        return status;
    }

    /* Register GATT handler to trap ATT flow-control violations cleanly. */
    return BLEAppUtil_registerEventHandler(&connectionGattHandler);
}

#endif // ( HOST_CONFIG & ( CENTRAL_CFG | PERIPHERAL_CFG ) )
