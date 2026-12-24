/**
 * @file  bms_flash.h
 * @brief Raw internal-flash region for the fault log (BLE task only).
 *
 * Ten 2 KB pages at 0x79000..0x7DFFF, above the NVOCMP area (0x76000..0x78FFF)
 * and outside both OAD slots and the MCUboot map, so neither an OAD update nor
 * NVOCMP compaction touches it. The region is memory mapped: records are read in
 * place through BmsFlash_LogPtr() with no RAM copy. The image (hex) holds no data
 * here; tools/check_nvm_layout.py checks that.
 */
#ifndef BMS_FLASH_H
#define BMS_FLASH_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#define BMS_FLASH_LOG_BASE  (0x79000u) /**< First byte of the fault-log region.   */
#define BMS_FLASH_PAGE      (0x800u)   /**< CC23X0 flash sector size.            */
#define BMS_FLASH_LOG_PAGES (10u)      /**< Pages in the fault-log region (210 slots). */
#define BMS_FLASH_LOG_SIZE  (BMS_FLASH_LOG_PAGES * BMS_FLASH_PAGE)

/**
 * @brief Address of byte @p u32Offset of the fault-log region (memory mapped).
 */
const uint8_t *BmsFlash_LogPtr(uint32_t u32Offset);

/**
 * @brief Erase the page starting at @p u32Offset (a multiple of BMS_FLASH_PAGE).
 *
 * @return true when the page now reads all 0xFF.
 */
bool BmsFlash_LogErase(uint32_t u32Offset);

/**
 * @brief Program @p u32Len bytes at @p u32Offset (bits only go 1 -> 0) and verify.
 *
 * @param[in] u32Offset  Byte offset in the region.
 * @param[in] pvSrc      Source in RAM (never flash).
 * @param[in] u32Len     Byte count.
 *
 * @return true when the flash now holds exactly @p pvSrc.
 */
bool BmsFlash_LogProgram(uint32_t u32Offset, const void *pvSrc, uint32_t u32Len);

#ifdef __cplusplus
}
#endif

#endif /* BMS_FLASH_H */
