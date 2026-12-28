/**
 * @file  bms_flash.c
 * @brief Raw internal-flash region for the fault log: erase, program, verify.
 *
 * Same sequence as the TI NVS driver (NVSLPF3): ROM flash calls with interrupts off,
 * at most 8 bytes per program call so interrupts are never held off for long.
 *
 *   BmsFlash_LogProgram(offset, data, length)
 *        |
 *   inside the ten log pages? -- no --> false
 *        |
 *   per 8 bytes: interrupts off -> FlashProgram() (ROM) -> interrupts on
 *        |
 *   compare with the source -> true or false
 */
#include "bms_flash.h"

#include <string.h>

#include <ti/devices/DeviceFamily.h>
/* TI include path macro: the argument is a path, not a division. */
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/flash.h)
/* clang-format on */
#include <ti/drivers/dpl/HwiP.h>

#define BMS_FLASH_PROGRAM_STEP (8u)

_Static_assert((BMS_FLASH_LOG_BASE % BMS_FLASH_PAGE) == 0u, "region starts on a page");
_Static_assert((BMS_FLASH_LOG_BASE + BMS_FLASH_LOG_SIZE) <= 0x80000u, "region inside the 512 KB flash");
_Static_assert(BMS_FLASH_LOG_BASE >= (0x76000u + 0x3000u), "region above the NVOCMP pages");

const uint8_t *BmsFlash_LogPtr(uint32_t offset)
{
    return (const uint8_t *)(BMS_FLASH_LOG_BASE + offset);
}

bool BmsFlash_LogErase(uint32_t offset)
{
    uintptr_t key;
    uint32_t status;
    uint32_t idx;
    const uint32_t *page;

    if (((offset % BMS_FLASH_PAGE) != 0u) || (offset >= BMS_FLASH_LOG_SIZE))
    {
        return false;
    }

    key = HwiP_disable();
    status = FlashEraseSector(BMS_FLASH_LOG_BASE + offset);
    HwiP_restore(key);

    /* Blank check: an interrupted or failed erase must not be written over. */
    page = (const uint32_t *)BmsFlash_LogPtr(offset);
    for (idx = 0u; (status == FAPI_STATUS_SUCCESS) && (idx < (BMS_FLASH_PAGE / 4u)); idx++)
    {
        if (page[idx] != 0xFFFFFFFFu)
        {
            status = FAPI_STATUS_FSM_ERROR;
        }
    }

    return (status == FAPI_STATUS_SUCCESS);
}

bool BmsFlash_LogProgram(uint32_t offset, const void *pvSrc, uint32_t len)
{
    const uint8_t *src = (const uint8_t *)pvSrc;
    uint32_t done;
    uintptr_t key;
    uint32_t status = FAPI_STATUS_SUCCESS;

    if ((offset > BMS_FLASH_LOG_SIZE) || (len > (BMS_FLASH_LOG_SIZE - offset)))
    {
        return false;
    }

    for (done = 0u; (done < len) && (status == FAPI_STATUS_SUCCESS); done += BMS_FLASH_PROGRAM_STEP)
    {
        uint32_t step = ((len - done) > BMS_FLASH_PROGRAM_STEP) ? BMS_FLASH_PROGRAM_STEP : (len - done);

        key = HwiP_disable();
        status = FlashProgram((uint8_t *)&src[done], BMS_FLASH_LOG_BASE + offset + done, step);
        HwiP_restore(key);
    }

    /* Read back: catches a failed program and bits already 0 that should be 1. */
    return (status == FAPI_STATUS_SUCCESS) && (memcmp(BmsFlash_LogPtr(offset), pvSrc, len) == 0);
}
