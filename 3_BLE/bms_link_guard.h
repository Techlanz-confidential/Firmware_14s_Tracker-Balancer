/**
 * @file  bms_link_guard.h
 * @brief Stalled-link recovery for the single central (BLE application task only).
 *
 * The old tracker's link stall: the central stays connected and keeps polling,
 * but the stack refuses every notification (blePending) and the link never
 * ends by itself. Supervision timeout does not fire, because the central is
 * still there. Nothing in the firmware dropped such a link.
 *
 * Policy, from bms_telemetry.c's 333 ms service pass:
 *   - A subscribed link with no notification accepted for BMS_LINK_STALE_MS
 *     (30 refused frames in a row) is stale.
 *   - First request: GAP_TerminateLinkReq (a normal terminate, sent to the
 *     central once the link drains).
 *   - Still stale BMS_LINK_RETRY_MS later: HCI_EXT_DisconnectImmedCmd (the
 *     link ends locally at once; the central times out by itself). Repeated
 *     every BMS_LINK_RETRY_MS while the link stays stale.
 * No MCU reset here: bms_recovery.h decides that (BmsRecovery_LinkWedged),
 * only after the terminate and two local disconnects failed to end the link.
 *
 * Header only, so the policy is host-tested without the BLE stack and the
 * CCS project needs no new source file (same pattern as bms_telemetry_clock.h).
 */
#ifndef BMS_LINK_GUARD_H
#define BMS_LINK_GUARD_H

#include <stdbool.h>
#include <stdint.h>

#define BMS_LINK_STALE_MS   (10000u) /* no notification accepted this long while subscribed */
#define BMS_LINK_RETRY_MS   (10000u) /* between disconnect requests on a stale link          */
#define BMS_LINK_NO_REQUEST (0xFFu)  /* lastStatus: no disconnect requested since boot      */

typedef enum
{
    BMS_LINK_ACT_NONE = 0,      /* nothing to do                                  */
    BMS_LINK_ACT_TERMINATE = 1, /* GAP_TerminateLinkReq on the link               */
    BMS_LINK_ACT_DROP_LOCAL = 2 /* HCI_EXT_DisconnectImmedCmd: end it locally     */
} BmsLinkGuard_Action;

typedef struct
{
    bool watching;      /* a subscribed link is being timed                    */
    uint32_t lastOkMs;  /* last accepted notification (or when watching began) */
    uint32_t lastTryMs; /* last disconnect request                             */
    uint8_t tries;      /* disconnect requests on this link (saturating)       */
    uint16_t requests;  /* disconnect requests since boot (saturating)         */
    uint8_t lastStatus; /* status of the last request, BMS_LINK_NO_REQUEST     */
} BmsLinkGuard;

static inline void BmsLinkGuard_Init(BmsLinkGuard *g)
{
    g->watching = false;
    g->lastOkMs = 0u;
    g->lastTryMs = 0u;
    g->tries = 0u;
    g->requests = 0u;
    g->lastStatus = BMS_LINK_NO_REQUEST;
}

/* The link ended: the next subscription is timed from its own start. */
static inline void BmsLinkGuard_LinkEnded(BmsLinkGuard *g)
{
    g->watching = false;
    g->tries = 0u;
}

/* The stack accepted a notification. */
static inline void BmsLinkGuard_Accepted(BmsLinkGuard *g, uint32_t nowMs)
{
    g->lastOkMs = nowMs;
}

/* Every service pass. Returns what to do now; the caller reports the
 * request's status with BmsLinkGuard_Result. Wrap-safe uptime arithmetic. */
static inline BmsLinkGuard_Action BmsLinkGuard_Step(BmsLinkGuard *g, bool subscribed, uint32_t nowMs)
{
    BmsLinkGuard_Action action;

    if (subscribed == false) /* nobody listening: nothing can be stale */
    {
        g->watching = false;

        return BMS_LINK_ACT_NONE;
    }

    if (g->watching == false) /* a new subscription: start timing it now */
    {
        g->watching = true;
        g->lastOkMs = nowMs;

        return BMS_LINK_ACT_NONE;
    }

    if ((uint32_t)(nowMs - g->lastOkMs) < BMS_LINK_STALE_MS) /* the link is draining */
    {
        return BMS_LINK_ACT_NONE;
    }

    if ((g->tries != 0u) && ((uint32_t)(nowMs - g->lastTryMs) < BMS_LINK_RETRY_MS)) /* give the request time */
    {
        return BMS_LINK_ACT_NONE;
    }

    action = (g->tries == 0u) ? BMS_LINK_ACT_TERMINATE : BMS_LINK_ACT_DROP_LOCAL;
    g->lastTryMs = nowMs;

    if (g->tries < UINT8_MAX)
    {
        g->tries++;
    }

    if (g->requests < UINT16_MAX)
    {
        g->requests++;
    }

    return action;
}

/* How long the watched link has had nothing accepted (0 when not watching). */
static inline uint32_t BmsLinkGuard_StaleMs(const BmsLinkGuard *g, uint32_t nowMs)
{
    return (g->watching == true) ? (uint32_t)(nowMs - g->lastOkMs) : 0u;
}

/* Status of the disconnect request just made (bStatus_t / hciStatus_t). */
static inline void BmsLinkGuard_Result(BmsLinkGuard *g, uint8_t status)
{
    g->lastStatus = status;
}

#endif /* BMS_LINK_GUARD_H */
