#include <stdint.h>
typedef uint8_t osalSnvLen_t;
typedef uint16_t osalSnvId_t;
#define BLE_NVID_CUST_START 0x80u
#define SUCCESS 0
int osal_snv_write(unsigned id, osalSnvLen_t length, void *value);
int osal_snv_read(unsigned id, osalSnvLen_t length, void *value);
#define BLE_NVID_CUST_END (BLE_NVID_CUST_START + 49) /* SDK: MAX_NUM_NV_RECORDS 50 */

/* GAP advertiser subset (values as SDK 9.23 gap.h / gap_advertiser.h). */
typedef uint8_t bStatus_t;
#define bleAlreadyInRequestedMode 0x11
#define bleIncorrectMode 0x12
#define GAP_ADTYPE_FLAGS 0x01
#define GAP_ADTYPE_16BIT_MORE 0x02
#define GAP_ADTYPE_MANUFACTURER_SPECIFIC 0xFF
#define GAP_ADTYPE_FLAGS_GENERAL 0x02
#define GAP_ADTYPE_FLAGS_BREDR_NOT_SUPPORTED 0x04
#define GAP_ADV_FREE_OPTION_DONT_FREE 0
#define GAP_ADV_DATA_TYPE_ADV 0
#define GAP_ADV_DATA_TYPE_SCAN_RSP 1
#define GAP_ADTYPE_LOCAL_NAME_COMPLETE 0x09
#define GAP_ADTYPE_POWER_LEVEL 0x0A
#define GAP_ADTYPE_PERIPHERAL_CONN_INTERVAL_RANGE 0x12
#define GAP_ADV_ENABLE_OPTIONS_USE_MAX 0
bStatus_t GapAdv_prepareLoadByHandle(uint8_t handle, int freeOptions);
bStatus_t GapAdv_loadByHandle(uint8_t handle, int dataType, uint16_t len, uint8_t *pBuf);
bStatus_t GapAdv_abortLoad(void);
bStatus_t GapAdv_enable(uint8_t handle, int options, uint16_t durationOrMaxEvents);
#define bleNotReady 0x10
#define GAP_ADV_PARAM_PRIMARY_INTERVAL_MIN 0
#define GAP_ADV_PARAM_PRIMARY_INTERVAL_MAX 1
bStatus_t GapAdv_disable(uint8_t handle);
bStatus_t GapAdv_setParam(uint8_t handle, int paramId, void *value);
