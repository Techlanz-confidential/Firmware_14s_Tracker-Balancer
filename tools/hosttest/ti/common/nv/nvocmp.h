#include <stdint.h>
#define NVINTF_SYSID_APP 7
typedef struct { uint8_t systemID; uint16_t itemID, subID; } NVINTF_itemID_t;
typedef struct {
    uint8_t (*readItem)(NVINTF_itemID_t, uint16_t, uint16_t, void *);
    uint8_t (*writeItem)(NVINTF_itemID_t, uint16_t, void *);
} NVINTF_nvFuncts_t;
void NVOCMP_loadApiPtrsMin(NVINTF_nvFuncts_t *);
