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
 * @brief Address of byte @p offset of the fault-log region (memory mapped).
 */
const uint8_t *BmsFlash_LogPtr(uint32_t offset);

/**
 * @brief Erase the page starting at @p offset (a multiple of BMS_FLASH_PAGE).
 *
 * @return true when the page now reads all 0xFF.
 */
bool BmsFlash_LogErase(uint32_t offset);

/**
 * @brief Program @p len bytes at @p offset (bits only go 1 -> 0) and verify.
 *
 * @param[in] offset  Byte offset in the region.
 * @param[in] pvSrc      Source in RAM (never flash).
 * @param[in] len     Byte count.
 *
 * @return true when the flash now holds exactly @p pvSrc.
 */
bool BmsFlash_LogProgram(uint32_t offset, const void *pvSrc, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* BMS_FLASH_H */
