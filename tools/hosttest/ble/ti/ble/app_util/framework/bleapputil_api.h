#ifndef TEST_BLE_UTIL_H
#define TEST_BLE_UTIL_H
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"
unsigned char BLEAppUtil_invokeFunctionNoData(void (*callback)(char *));
bStatus_t BLEAppUtil_disconnect(uint16_t handle);
#endif
