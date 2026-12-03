#ifndef BMS_NV_LAYOUT_H
#define BMS_NV_LAYOUT_H
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

/* Logical items within NVOCMP. Physical pages rotate during compaction. */
enum {
    BMS_NV_THRESHOLD_V1 = BLE_NVID_CUST_START,
    BMS_NV_USAGE,
    BMS_NV_THRESHOLDS_A,
    BMS_NV_THRESHOLDS_B,
    BMS_NV_FAULT_LOG_FIRST,                      /* 32 slots, see bms_fault_log.h */
    BMS_NV_FAULT_LOG_LAST = BMS_NV_FAULT_LOG_FIRST + 31,
    BMS_NV_CONFIG_A,                             /* device configuration, two alternating slots */
    BMS_NV_CONFIG_B,
    BMS_NV_LAST_ITEM = BMS_NV_CONFIG_B
};
_Static_assert(BMS_NV_LAST_ITEM <= BLE_NVID_CUST_END, "customer NV item range");
#endif
