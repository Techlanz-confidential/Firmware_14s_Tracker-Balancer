#ifndef BMS_CRC_H
#define BMS_CRC_H
#include <stdint.h>
#include <stddef.h>

static inline uint16_t BmsCrc16(const void *data, size_t length)
{
    /* Process the stored representation byte by byte, in address order. */
    const uint8_t *bms_bytes = (const uint8_t *)data;
    /* CRC-16/CCITT-FALSE seed; polynomial 0x1021, MSB first, no final XOR. */
    uint16_t bms_crc = 0xFFFFu;
    size_t bms_index;
    uint8_t bms_bit;

    /* A missing buffer returns the caller-visible sentinel. */
    if (data == NULL)
    {
        return 0u;
    }

    for (bms_index = 0u; bms_index < length; bms_index++)
    {
        /* Mix the next byte into the high end before advancing the register eight bits. */
        bms_crc = (uint16_t)(bms_crc ^ ((uint16_t)bms_bytes[bms_index] << 8));

        /* Apply the feedback polynomial whenever the outgoing high bit is set. */
        for (bms_bit = 0u; bms_bit < 8u; bms_bit++)
        {
            bms_crc = ((bms_crc & 0x8000u) != 0u) ? (uint16_t)((bms_crc << 1) ^ 0x1021u) : (uint16_t)(bms_crc << 1);
        }
    }

    return bms_crc;
}

#endif
