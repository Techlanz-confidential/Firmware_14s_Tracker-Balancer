/**
 * @file  app_oad.h
 * @brief Compact Dual-Image OAD integration (service init, safety gate, swap/confirm).
 */
#ifndef APP_OAD_H
#define APP_OAD_H

#include "ti/ble/stack_util/bcomdef.h"

#if defined(OAD_CFG) && defined(OAD_DUAL_IMAGE)
void OAD_GetRunningVersion(uint8_t version[3]);
/**
 * @brief Register the 0xFFC0 OAD service and BMS application safety callback.
 *
 * @return SUCCESS or BLE status error from OADProfile_start.
 */
bStatus_t OAD_Start(void);

/**
 * @brief Confirm the primary MCUboot slot once the BMS app runs stably after a swap.
 *
 * Intended to be called periodically (e.g. from the 1 s scheduler task).
 * Becomes a fast no-op once confirmed or when no swap is pending.
 */
void OAD_ProcessBootConfirmation(void);
#else
static inline bStatus_t OAD_Start(void)
{
    return SUCCESS;
}

static inline void OAD_ProcessBootConfirmation(void)
{
}
#endif

#endif /* APP_OAD_H */
