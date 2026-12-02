#include <stdint.h>
typedef uint8_t osalSnvLen_t;
#define BLE_NVID_CUST_START 0x80u
#define SUCCESS 0
int osal_snv_write(unsigned id, osalSnvLen_t length, void *value);
int osal_snv_read(unsigned id, osalSnvLen_t length, void *value);
#define BLE_NVID_CUST_END (BLE_NVID_CUST_START + 15)
