/**
 * @file    protocol_build.c
 * @brief   Reference builder for the BMS to indicator protocol, version 5.
 *
 *   protocol_build_load(): one LOAD message, protocol version 5
 *
 *   | header 4 bytes | values | cells, 2 bytes each | CRC-8 |      14 cells: 50 bytes, 12 cells: 46 bytes
 *
 *   The CRC-8 (polynomial 0x07, start 0) covers everything before it. The indicator drops a message with a
 *   wrong CRC, length or version without an answer. docs/PROTOCOL.md describes version 7, which the BMS
 *   does not send yet.
 */

#include "protocol_build.h"

#define PB_VERSION 5U
#define PB_TYPE_LOAD 1U
#define PB_LOAD_BASE_LENGTH 22U
#define PB_WORD_SIZE 2U
#define PB_BYTE_BITS 8U
#define PB_LOW_BYTE 0xFFU
#define PB_CRC_POLYNOMIAL 0x07U
#define PB_CRC_TOP_BIT 0x80U
#define PB_STATUS_BLE_SHIFT 1U
#define PB_STATUS_UPDATE_SHIFT 2U

#define PB_OFFSET_VERSION 0U
#define PB_OFFSET_TYPE 1U
#define PB_OFFSET_LENGTH 2U
#define PB_OFFSET_COUNTER 3U
#define PB_OFFSET_CELL_COUNT 4U
#define PB_OFFSET_SOC 5U
#define PB_OFFSET_SOH 6U
#define PB_OFFSET_PACK_VOLTAGE 7U
#define PB_OFFSET_CYCLES 9U
#define PB_OFFSET_TEMP_MAX 11U
#define PB_OFFSET_TEMP_MIN 12U
#define PB_OFFSET_IMBALANCE 13U
#define PB_OFFSET_STATUS 15U
#define PB_OFFSET_TIME_TO_FULL 16U
#define PB_OFFSET_UPDATE_PERCENT 18U
#define PB_OFFSET_SW_MAJOR 19U
#define PB_OFFSET_SW_MINOR 20U
#define PB_OFFSET_CELLS 21U

/**
 * @brief Checks that a cell count is one of the allowed values.
 * @param count  Cell count to check.
 * @return 1 when allowed, 0 otherwise.
 */
static uint8_t cell_count_allowed(uint8_t count)
{
    uint8_t allowed = 0U;

    if ((count == 6U) || (count == 12U) || (count == 14U) || (count == 18U))
    {
        allowed = 1U;
    }
    return allowed;
}

/**
 * @brief Writes a 16-bit value, low byte first.
 * @param out    Address of the low byte.
 * @param value  Value to write.
 */
static void put_u16(uint8_t *out, uint16_t value)
{
    /* Low byte of the little-endian word at the caller-selected field offset. */
    out[0] = (uint8_t)(value & PB_LOW_BYTE);
    /* High byte occupies the next wire byte. */
    out[1] = (uint8_t)(value >> PB_BYTE_BITS);
}

/**
 * @brief Writes the four header bytes of a message.
 * @param out      Message buffer.
 * @param type     PB_TYPE_LOAD.
 * @param length   Total message length.
 * @param counter  Press counter.
 */
static void put_header(uint8_t *out, uint8_t type, uint8_t length, uint8_t counter)
{
    /* Byte 0 selects the receiver layout. */
    out[PB_OFFSET_VERSION] = PB_VERSION;
    /* Byte 1 selects LOAD. */
    out[PB_OFFSET_TYPE] = type;
    /* Byte 2 counts the complete frame including the trailing CRC. */
    out[PB_OFFSET_LENGTH] = length;
    /* Byte 3 lets a repeated refresh retain the current display screen. */
    out[PB_OFFSET_COUNTER] = counter;
}

/**
 * @brief Computes the CRC-8 of a block (polynomial 0x07, start value 0).
 * @param data    Bytes to check.
 * @param length  Number of bytes.
 * @return The CRC value.
 */
uint8_t protocol_crc8(const uint8_t *data, uint8_t length)
{
    uint8_t crc = 0U;
    uint8_t index;
    uint8_t bit;

    /* Fold every payload byte MSB-first using standard 0x07 CRC-8 polynomial. */
    for (index = 0U; index < length; index++)
    {
        crc = (uint8_t)(crc ^ data[index]);
        /* Shift 8 bits, XORing 0x07 whenever the outgoing MSB was set. */
        for (bit = 0U; bit < PB_BYTE_BITS; bit++)
        {
            if ((crc & PB_CRC_TOP_BIT) != 0U)
            {
                crc = (uint8_t)((uint8_t)(crc << 1U) ^ PB_CRC_POLYNOMIAL);
            }
            else
            {
                crc = (uint8_t)(crc << 1U);
            }
        }
    }
    return crc;
}

/**
 * @brief Builds a LOAD message.
 * @param load     Battery data. cell_count must be 6, 12, 14 or 18.
 * @param counter  Press counter, 0 for the first message after power-up.
 * @param out      Buffer of at least PROTOCOL_MAX_LENGTH bytes.
 * @return Message length in bytes, or 0 when cell_count is not allowed.
 */
uint8_t protocol_build_load(const protocol_load_t *load, uint8_t counter, uint8_t *out)
{
    uint8_t length = 0U;
    uint8_t index;

    if (cell_count_allowed(load->cell_count) != 0U)
    {
        /* 21 fixed bytes, two bytes per cell, and one trailing CRC byte. */
        length = (uint8_t)(PB_LOAD_BASE_LENGTH + (PB_WORD_SIZE * load->cell_count));
        put_header(out, PB_TYPE_LOAD, length, counter);
        /* Byte 4 controls how many two-byte cell values follow the header. */
        out[PB_OFFSET_CELL_COUNT] = load->cell_count;
        /* Byte 5 is SOC in percent. */
        out[PB_OFFSET_SOC] = load->soc_percent;
        /* Byte 6 is SOH in percent. */
        out[PB_OFFSET_SOH] = load->soh_percent;
        /* Bytes 7-8 carry pack voltage in centivolts. */
        put_u16(&out[PB_OFFSET_PACK_VOLTAGE], load->pack_voltage_cv);
        /* Bytes 9-10 carry the cycle count. */
        put_u16(&out[PB_OFFSET_CYCLES], load->cycle_count);
        /* Byte 11 preserves the signed whole-degree maximum temperature. */
        out[PB_OFFSET_TEMP_MAX] = (uint8_t)load->temp_max_c;
        /* Byte 12 preserves the signed whole-degree minimum temperature. */
        out[PB_OFFSET_TEMP_MIN] = (uint8_t)load->temp_min_c;
        /* Bytes 13-14 carry the cell voltage spread in centivolts. */
        put_u16(&out[PB_OFFSET_IMBALANCE], load->imbalance_cv);
        /* Byte 15 packs charging, BLE connected and update active into bits 0, 1 and 2. */
        out[PB_OFFSET_STATUS] = (uint8_t)((load->charging & 1U) | ((load->ble_connected & 1U) << PB_STATUS_BLE_SHIFT) |
                                          ((load->ota_active & 1U) << PB_STATUS_UPDATE_SHIFT));
        /* Byte 18 is the update progress percentage. */
        out[PB_OFFSET_UPDATE_PERCENT] = load->ota_percent;
        /* Byte 19 is the software major version. */
        out[PB_OFFSET_SW_MAJOR] = load->sw_version_major;
        /* Byte 20 is the software minor version. */
        out[PB_OFFSET_SW_MINOR] = load->sw_version_minor;
        /* Bytes 16-17 carry the estimated minutes remaining. */
        put_u16(&out[PB_OFFSET_TIME_TO_FULL], load->time_to_full_min);
        for (index = 0U; index < load->cell_count; index++)
        {
            /* Two bytes per cell starting at byte 21, in centivolts. */
            put_u16(&out[PB_OFFSET_CELLS + (PB_WORD_SIZE * index)], load->cell_voltage_cv[index]);
        }
        /* The last byte covers every preceding byte, including the header. */
        out[length - 1U] = protocol_crc8(out, (uint8_t)(length - 1U));
    }
    return length;
}
