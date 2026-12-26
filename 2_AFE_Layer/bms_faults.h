/**
 * @file  bms_faults.h
 * @brief The fault bitmap: one uint32_t for every fault (telemetry 0xAB, advertising [13..14], fault log).
 *
 * FROZEN with firmware 0.6.56. The app decodes these numbers: never move or reuse a bit.
 * The same map is used with buildMode 1 (voltage) and 2 (current); the bits of
 * BMS_FAULT_MASK_CURRENT just never rise with buildMode 1.
 */
#ifndef BMS_FAULTS_H
#define BMS_FAULTS_H

/* BMS faults: the pack itself. */
#define BMS_FAULT_CELL_OV     (1u << 0)  /**< Cell overvoltage                               */
#define BMS_FAULT_CELL_UV     (1u << 1)  /**< Cell undervoltage                              */
#define BMS_FAULT_OCC         (1u << 2)  /**< Charge overcurrent (buildMode 2)               */
#define BMS_FAULT_OCD         (1u << 3)  /**< Discharge overcurrent (buildMode 2)            */
#define BMS_FAULT_PACK_OV     (1u << 4)  /**< Pack overvoltage                               */
#define BMS_FAULT_PACK_UV     (1u << 5)  /**< Pack undervoltage                              */
#define BMS_FAULT_SENSOR      (1u << 6)  /**< Current sensor (buildMode 2)                   */
#define BMS_FAULT_UNDERTEMP   (1u << 7)  /**< A thermistor under the UT trip                 */
#define BMS_FAULT_AFE_HOT     (1u << 8)  /**< AFE chip overtemperature                       */
#define BMS_FAULT_NTC_LOST    (1u << 9)  /**< An enabled thermistor is open or shorted       */
/* 10, 11: reserved, always 0 (VREF and VSS up to firmware 0.6.55, never set). */
#define BMS_FAULT_OVERTEMP    (1u << 12) /**< A thermistor over the OT trip                  */
#define BMS_FAULT_OPEN_WIRE   (1u << 13) /**< Open cell wire                                 */

/* Status, not faults. */
#define BMS_FAULT_AFE_SEALED  (1u << 14) /**< The AFE is sealed                              */
#define BMS_FAULT_AFE_POR     (1u << 15) /**< The AFE was reset and is not configured yet    */

/* 16..23: reserved for future BMS faults, always 0. */

/* Peripheral faults: the electronics. 24..27 are the bits of the peripheral byte (0xAA[15]). */
#define BMS_FAULT_PERIPH_SHIFT (24u)
#define BMS_FAULT_AFE_RETRY   (1u << 24) /**< An AFE read failed and is tried again          */
#define BMS_FAULT_I2C_RESTART (1u << 25) /**< The I2C bus is being restarted                 */
#define BMS_FAULT_BLE_SEND    (1u << 26) /**< A BLE notification was refused                 */
#define BMS_FAULT_STORAGE     (1u << 27) /**< The usage counters could not be stored         */
#define BMS_FAULT_AFE_FAIL    (1u << 28) /**< AFE internal failure (its permanent failures)  */
/* 29, 30: reserved, always 0. */
#define BMS_FAULT_AFE_LOST    (1u << 31) /**< No AFE data for 10 s                           */

#define BMS_FAULT_MASK_BMS                                                                                             \
    (BMS_FAULT_CELL_OV | BMS_FAULT_CELL_UV | BMS_FAULT_OCC | BMS_FAULT_OCD | BMS_FAULT_PACK_OV | BMS_FAULT_PACK_UV |   \
     BMS_FAULT_SENSOR | BMS_FAULT_UNDERTEMP | BMS_FAULT_AFE_HOT | BMS_FAULT_NTC_LOST | BMS_FAULT_OVERTEMP |            \
     BMS_FAULT_OPEN_WIRE)
#define BMS_FAULT_MASK_STATUS     (BMS_FAULT_AFE_SEALED | BMS_FAULT_AFE_POR)
#define BMS_FAULT_MASK_PERIPHERAL (0x9F000000u)
#define BMS_FAULT_MASK_CURRENT    (BMS_FAULT_OCC | BMS_FAULT_OCD | BMS_FAULT_SENSOR)
#define BMS_FAULT_MASK_UV         (BMS_FAULT_CELL_UV | BMS_FAULT_PACK_UV)

/** Written to the fault log: every BMS fault but a lost thermistor (shown while active only). */
#define BMS_FAULT_MASK_LOG        (BMS_FAULT_MASK_BMS & ~BMS_FAULT_NTC_LOST)

/** Switch DIO23 off. The open wire only when it is found in Charge; none is acted on in Discharge. */
#define BMS_FAULT_MASK_CHARGE_CUT                                                                                      \
    (BMS_FAULT_CELL_OV | BMS_FAULT_OCC | BMS_FAULT_PACK_OV | BMS_FAULT_UNDERTEMP | BMS_FAULT_OVERTEMP |                \
     BMS_FAULT_OPEN_WIRE)

_Static_assert(BMS_FAULT_MASK_BMS == 0x000033FFu, "fault map is frozen");
_Static_assert(BMS_FAULT_MASK_LOG == 0x000031FFu, "fault map is frozen");
_Static_assert(BMS_FAULT_MASK_CHARGE_CUT == 0x00003095u, "fault map is frozen");

#endif /* BMS_FAULTS_H */
