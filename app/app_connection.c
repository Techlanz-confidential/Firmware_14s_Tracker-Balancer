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
#include <app_main.h>

//*****************************************************************************
//! Prototypes
//*****************************************************************************
static void Connection_ConnEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData);

//*****************************************************************************
//! Globals
//*****************************************************************************

static BLEAppUtil_EventHandler_t connectionConnHandler =
{
    .handlerType    = BLEAPPUTIL_GAP_CONN_TYPE,
    .pEventHandler  = Connection_ConnEventHandler,
    .eventMask      = BLEAPPUTIL_LINK_PARAM_UPDATE_REQ_EVENT
};

//*****************************************************************************
//! Functions
//*****************************************************************************

/*
 * The central asks for new connection parameters (DEFAULT_PARAM_UPDATE_REQ_
 * DECISION passes the request here). Accept any request with peripheral
 * latency 0, as TI's example does; refuse the rest, so the board answers
 * every poll and its notifications are never held back by skipped events.
 */
static void Connection_ConnEventHandler(uint32 event, BLEAppUtil_msgHdr_t *pMsgData)
{
    gapUpdateLinkParamReqEvent_t *pReq;

    if (event == BLEAPPUTIL_LINK_PARAM_UPDATE_REQ_EVENT)
    {
        pReq = (gapUpdateLinkParamReqEvent_t *)pMsgData;
        BLEAppUtil_paramUpdateRsp(pReq, (pReq->req.connLatency == 0u) ? TRUE : FALSE);
    }
}

/*********************************************************************
 * @fn      Connection_start
 *
 * @brief   Register the connection event handler.
 *
 * @return  SUCCESS, errorInfo
 */
bStatus_t Connection_start(void)
{
    return BLEAppUtil_registerEventHandler(&connectionConnHandler);
}

#endif // ( HOST_CONFIG & ( CENTRAL_CFG | PERIPHERAL_CFG ) )
