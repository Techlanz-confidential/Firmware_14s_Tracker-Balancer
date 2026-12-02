#ifndef BMS_CRC_H
#define BMS_CRC_H
#include <stdint.h>
#include <stddef.h>

static inline uint16_t BmsCrc16(const void *data, size_t length)
{
    const uint8_t *bms_bytes = (const uint8_t *)data;
    uint16_t bms_crc = 0xFFFFu;
    size_t bms_index;
    uint8_t bms_bit;

    if (data == NULL)
    {
        return 0u;
    }

    for (bms_index = 0u; bms_index < length; bms_index++)
    {
        bms_crc = (uint16_t)(bms_crc ^ ((uint16_t)bms_bytes[bms_index] << 8));

        for (bms_bit = 0u; bms_bit < 8u; bms_bit++)
        {
            bms_crc = ((bms_crc & 0x8000u) != 0u) ? (uint16_t)((bms_crc << 1) ^ 0x1021u) : (uint16_t)(bms_crc << 1);
        }
    }

    return bms_crc;
}

#endif
