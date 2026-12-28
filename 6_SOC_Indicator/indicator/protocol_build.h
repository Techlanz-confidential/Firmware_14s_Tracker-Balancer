/**
 * @file    protocol_build.h
 * @brief   Reference builder for the BMS to indicator protocol, version 8.
 *
 * Copy protocol_build.h and protocol_build.c into any project. They need only a C compiler
 * with <stdint.h>. The message layout is described in SOC_INDICATOR_PROTOCOL.md.
 */

#ifndef PROTOCOL_BUILD_H
#define PROTOCOL_BUILD_H

#include <stdint.h>

/** @brief Largest message, a LOAD for 18 cells (29 + 2 * 18). */
#define PROTOCOL_MAX_LENGTH 65U

/** @brief Largest number of cells in a LOAD message. */
#define PROTOCOL_MAX_CELLS 18U

/**
 * @brief Battery data for one LOAD message (protocol version 8).
 *
 * Voltages are in units of 10 mV and temperatures in degrees C.
 * Use 0xFFFF for an unavailable voltage and -128 for an unavailable temperature. Set charging
 * to 1 while the pack is charging and to 0 otherwise (standby). time_to_full_min is the time
 * left to full in minutes (0 to 5999), 0xFFFF when unknown.
 * Set ble_connected to 1 while the BLE link is up.
 * Set ota_active to 1 and ota_percent to 0 to 100 while a firmware update runs.
 * fault_flags uses the frozen 32-bit BMS fault bitmap (2_AFE_Layer/bms_faults.h).
 * warning_flags uses BMS_CORE_WARN_* bits 0..5 (2_AFE_Layer/bms_core.h).
 */
typedef struct
{
    uint8_t cell_count;
    uint8_t soc_percent;
    uint8_t soh_percent;
    uint16_t pack_voltage_cv;
    uint16_t cycle_count;
    int8_t temp_max_c;
    int8_t temp_min_c;
    uint16_t imbalance_cv;
    uint8_t charging;
    uint8_t ble_connected;
    uint8_t ota_active;
    uint8_t ota_percent;
    uint16_t time_to_full_min;
    uint32_t fault_flags;
    uint8_t warning_flags;
    uint16_t flight_time_min;
    uint16_t cell_voltage_cv[PROTOCOL_MAX_CELLS];
    uint8_t sw_version_major; /**< 0 to 99; set to 1 for software version 1.1. */
    uint8_t sw_version_minor; /**< 0 to 99; set to 1 for software version 1.1. */
} protocol_load_t;

/**
 * @brief Computes the CRC-8 of a block (polynomial 0x07, start value 0).
 * @param data    Bytes to check.
 * @param length  Number of bytes.
 * @return The CRC value.
 */
uint8_t protocol_crc8(const uint8_t *data, uint8_t length);

/**
 * @brief Builds a protocol version 8 LOAD message.
 * @param load     Battery data. cell_count must be 6, 12, 14 or 18.
 * @param counter  Press counter, 0 for the first message after power-up.
 * @param out      Buffer of at least PROTOCOL_MAX_LENGTH bytes.
 * @return Message length in bytes (29 + 2 * cell_count), or 0 when cell_count is not allowed.
 */
uint8_t protocol_build_load(const protocol_load_t *load, uint8_t counter, uint8_t *out);

#endif
