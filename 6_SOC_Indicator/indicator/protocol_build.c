/**
 * @file    protocol_build.c
 * @brief   Reference builder for the BMS to indicator protocol, version 8.
 *
 *   protocol_build_load(): one LOAD message, protocol version 8
 *
 *   | header 4 bytes | fixed values 24 bytes | cells, 2 bytes each | CRC-8 |
 *   6S: 41 B, 12S: 53 B, 14S: 57 B, 18S: 65 B (29 + 2N).
 *
 *   The CRC-8 (polynomial 0x07, start 0) covers everything before it. The indicator drops a message with a
 *   wrong CRC, length or version without an answer.
 */

#include "protocol_build.h"

#define PB_VERSION 8U
#define PB_TYPE_LOAD 1U
#define PB_LOAD_BASE_LENGTH 29U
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
#define PB_OFFSET_FAULT_FLAGS 21U
#define PB_OFFSET_WARN_FLAGS 25U
#define PB_OFFSET_FLIGHT_TIME 26U
#define PB_OFFSET_CELLS 28U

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
    out[0] = (uint8_t)(value & PB_LOW_BYTE);
    out[1] = (uint8_t)(value >> PB_BYTE_BITS);
}

/**
 * @brief Writes a 32-bit value, low byte first.
 * @param out    Address of the lowest byte.
 * @param value  Value to write.
 */
static void put_u32(uint8_t *out, uint32_t value)
{
    out[0] = (uint8_t)(value & PB_LOW_BYTE);
    out[1] = (uint8_t)((value >> 8U) & PB_LOW_BYTE);
    out[2] = (uint8_t)((value >> 16U) & PB_LOW_BYTE);
    out[3] = (uint8_t)((value >> 24U) & PB_LOW_BYTE);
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
    out[PB_OFFSET_VERSION] = PB_VERSION;
    out[PB_OFFSET_TYPE] = type;
    out[PB_OFFSET_LENGTH] = length;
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

    for (index = 0U; index < length; index++)
    {
        crc = (uint8_t)(crc ^ data[index]);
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
 * @brief Builds a protocol version 8 LOAD message.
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
        length = (uint8_t)(PB_LOAD_BASE_LENGTH + (PB_WORD_SIZE * load->cell_count));
        put_header(out, PB_TYPE_LOAD, length, counter);
        out[PB_OFFSET_CELL_COUNT] = load->cell_count;
        out[PB_OFFSET_SOC] = load->soc_percent;
        out[PB_OFFSET_SOH] = load->soh_percent;
        put_u16(&out[PB_OFFSET_PACK_VOLTAGE], load->pack_voltage_cv);
        put_u16(&out[PB_OFFSET_CYCLES], load->cycle_count);
        out[PB_OFFSET_TEMP_MAX] = (uint8_t)load->temp_max_c;
        out[PB_OFFSET_TEMP_MIN] = (uint8_t)load->temp_min_c;
        put_u16(&out[PB_OFFSET_IMBALANCE], load->imbalance_cv);
        out[PB_OFFSET_STATUS] = (uint8_t)((load->charging & 1U) | ((load->ble_connected & 1U) << PB_STATUS_BLE_SHIFT) |
                                          ((load->ota_active & 1U) << PB_STATUS_UPDATE_SHIFT));
        put_u16(&out[PB_OFFSET_TIME_TO_FULL], load->time_to_full_min);
        out[PB_OFFSET_UPDATE_PERCENT] = (load->ota_percent > 100U) ? 100U : load->ota_percent;
        out[PB_OFFSET_SW_MAJOR] = load->sw_version_major;
        out[PB_OFFSET_SW_MINOR] = load->sw_version_minor;
        put_u32(&out[PB_OFFSET_FAULT_FLAGS], load->fault_flags);
        out[PB_OFFSET_WARN_FLAGS] = load->warning_flags;
        put_u16(&out[PB_OFFSET_FLIGHT_TIME], load->flight_time_min);
        for (index = 0U; index < load->cell_count; index++)
        {
            put_u16(&out[PB_OFFSET_CELLS + (PB_WORD_SIZE * index)], load->cell_voltage_cv[index]);
        }
        out[length - 1U] = protocol_crc8(out, (uint8_t)(length - 1U));
    }
    return length;
}
