/* Flash of the key store tests (keystore.test). */
#ifndef FLASH_FAKE_H
#define FLASH_FAKE_H
#include <stdint.h>
const void *flashFake_Ptr(uint32_t address);
uint32_t FlashEraseSector(uint32_t address);
uint32_t FlashProgram(uint8_t *src, uint32_t address, uint32_t count);
#endif
