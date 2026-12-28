#ifndef BMS_NV_LAYOUT_H
#define BMS_NV_LAYOUT_H
#include "ti/ble/stack_util/icall/app/icall_ble_api.h"

/* Logical items within NVOCMP. Physical pages rotate during compaction. */
enum
{
    /* Keep every customer ID stable across upgrades. The first ID is the legacy record. */
    BMS_NV_THRESHOLD_V1 = BLE_NVID_CUST_START,
    /* Usage, cycles and SOC, every 2 min; time synchronization is RAM-only. */
    BMS_NV_USAGE,
    /* Alternate complete threshold records so an interrupted save leaves an older copy. */
    BMS_NV_THRESHOLDS_A,
    BMS_NV_THRESHOLDS_B,
    BMS_NV_FAULT_LOG_FIRST, /* fault log slots 0..31, see bms_fault_log.h */
    BMS_NV_FAULT_LOG_LAST = BMS_NV_FAULT_LOG_FIRST + 31,
    BMS_NV_CONFIG_A, /* device configuration, two alternating slots */
    BMS_NV_CONFIG_B,
    BMS_NV_FAULT_LOG_EXT_FIRST, /* fault log slots 32..43 (added in 0.6.2) */
    BMS_NV_FAULT_LOG_EXT_LAST = BMS_NV_FAULT_LOG_EXT_FIRST + 11,
    BMS_NV_LAST_ITEM = BMS_NV_FAULT_LOG_EXT_LAST
};

/* Check the inclusive final ID against the SDK customer namespace at build time. */
_Static_assert(BMS_NV_LAST_ITEM <= BLE_NVID_CUST_END, "customer NV item range");
#endif
