/**
 * @file  key_rotation_service.h
 * @brief BLE GATT service 0xFFB0 for signed L2 key rotation (oad_updater.py).
 */
#ifndef KEY_ROTATION_SERVICE_H
#define KEY_ROTATION_SERVICE_H

#include <stdbool.h>
#include "ti/ble/stack_util/comdef.h"

#ifdef __cplusplus
extern "C" {
#endif

bStatus_t KeyRotation_AddService(void);
void      KeyRotation_SetPolicyCheck(bool (*policyFn)(void));
void      KeyRotation_setActiveConnHandle(uint16 connHandle);

#ifdef __cplusplus
}
#endif

#endif /* KEY_ROTATION_SERVICE_H */
