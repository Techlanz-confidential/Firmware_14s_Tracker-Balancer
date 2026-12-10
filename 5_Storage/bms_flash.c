/**
 * @file  bms_flash.c
 * @brief Raw internal-flash region for the fault log: erase, program, verify.
 *
 * Same sequence as the TI NVS driver (NVSLPF3): ROM flash calls with interrupts off,
 * at most 8 bytes per program call so interrupts are never held off for long.
 */
#include "bms_flash.h"

#include <string.h>

#include <ti/devices/DeviceFamily.h>
#include DeviceFamily_constructPath(driverlib/flash.h)
#include <ti/drivers/dpl/HwiP.h>

#define BMS_FLASH_PROGRAM_STEP (8u)

_Static_assert((BMS_FLASH_LOG_BASE % BMS_FLASH_PAGE) == 0u, "region starts on a page");
_Static_assert((BMS_FLASH_LOG_BASE + BMS_FLASH_LOG_SIZE) <= 0x80000u, "region inside the 512 KB flash");
_Static_assert(BMS_FLASH_LOG_BASE >= (0x76000u + 0x3000u), "region above the NVOCMP pages");

const uint8_t *BmsFlash_LogPtr(uint32_t u32Offset)
{
    return (const uint8_t *)(BMS_FLASH_LOG_BASE + u32Offset);
}

bool BmsFlash_LogErase(uint32_t u32Offset)
{
    uintptr_t uKey;
    uint32_t  u32Status;
    uint32_t  u32Idx;
    const uint32_t *pu32Page;

    if (((u32Offset % BMS_FLASH_PAGE) != 0u) || (u32Offset >= BMS_FLASH_LOG_SIZE))
    {
        return false;
    }

    uKey      = HwiP_disable();
    u32Status = FlashEraseSector(BMS_FLASH_LOG_BASE + u32Offset);
    HwiP_restore(uKey);

    /* Blank check: an interrupted or failed erase must not be written over. */
    pu32Page = (const uint32_t *)BmsFlash_LogPtr(u32Offset);
    for (u32Idx = 0u; (u32Status == FAPI_STATUS_SUCCESS) && (u32Idx < (BMS_FLASH_PAGE / 4u)); u32Idx++)
    {
        if (pu32Page[u32Idx] != 0xFFFFFFFFu)
        {
            u32Status = FAPI_STATUS_FSM_ERROR;
        }
    }

    return (u32Status == FAPI_STATUS_SUCCESS);
}

bool BmsFlash_LogProgram(uint32_t u32Offset, const void *pvSrc, uint32_t u32Len)
{
    const uint8_t *pu8Src = (const uint8_t *)pvSrc;
    uint32_t       u32Done;
    uintptr_t      uKey;
    uint32_t       u32Status = FAPI_STATUS_SUCCESS;

    if ((u32Offset > BMS_FLASH_LOG_SIZE) || (u32Len > (BMS_FLASH_LOG_SIZE - u32Offset)))
    {
        return false;
    }

    for (u32Done = 0u; (u32Done < u32Len) && (u32Status == FAPI_STATUS_SUCCESS); u32Done += BMS_FLASH_PROGRAM_STEP)
    {
        uint32_t u32Step = ((u32Len - u32Done) > BMS_FLASH_PROGRAM_STEP) ? BMS_FLASH_PROGRAM_STEP : (u32Len - u32Done);

        uKey      = HwiP_disable();
        u32Status = FlashProgram((uint8_t *)&pu8Src[u32Done], BMS_FLASH_LOG_BASE + u32Offset + u32Done, u32Step);
        HwiP_restore(uKey);
    }

    /* Read back: catches a failed program and bits already 0 that should be 1. */
    return (u32Status == FAPI_STATUS_SUCCESS) && (memcmp(BmsFlash_LogPtr(u32Offset), pvSrc, u32Len) == 0);
}
