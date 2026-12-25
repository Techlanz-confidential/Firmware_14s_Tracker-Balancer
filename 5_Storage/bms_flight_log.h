/**
 * @file  bms_flight_log.h
 * @brief Flight History — 10-record NVOCMP ring buffer (format V1, BLE task only).
 *
 * Uses NVINTF_SYSID_APP itemID 0x0007 (subID 0 = 12 B header, subID 1..10 = 32 B
 * records). RAM holds only the 12 B header and last cycle count for dedup (no ring
 * mirror). When BMS_FLIGHT_LOG_DUMMY == 1 and NVM is empty, 10 synthetic records
 * are seeded once so BLE read-out (0x21 / 0xB7) can be tested before the real
 * flight-summary algorithm calls BmsFlightLog_Capture().
 */
#ifndef BMS_FLIGHT_LOG_H
#define BMS_FLIGHT_LOG_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C"
{
#endif

#ifndef BMS_FLIGHT_LOG_DUMMY
#define BMS_FLIGHT_LOG_DUMMY (0) /**< Disabled: 0 (was 1 to seed 10 dummy records once when NVM is empty). */
#endif

#define BMS_FLIGHT_LOG_DEPTH   (10u)   /**< Ring buffer capacity (records).              */
#define BMS_FLIGHT_LOG_ITEMID  (0x07u) /**< NVINTF_SYSID_APP itemID (unused by fault log). */
#define BMS_FLIGHT_LOG_MAGIC   (0xF1u)
#define BMS_FLIGHT_LOG_VERSION (0x02u)

/** Per-flight summary record — 32 bytes, naturally aligned, little-endian. */
typedef struct
{
    uint32_t seq;           /**< [0..3]   Monotonic flight seq 1.. (never resets).  */
    uint32_t epochTime;     /**< [4..7]   Unix epoch seconds (UTC).                 */
    uint32_t energyCwh;     /**< [8..11]  Energy output, centi-Wh (Wh * 100).       */
    uint16_t cycleCount;    /**< [12..13] MATLAB whole charge cycle count at flight.*/
    uint16_t flightTimeMin; /**< [14..15] Flight duration, minutes.                 */
    uint16_t avgPowerDw;    /**< [16..17] Average power, deci-W (W * 10).           */
    int16_t  avgCurrentDa;  /**< [18..19] Average current, deci-A (A * 10).         */
    int16_t  peakCurrentDa; /**< [20..21] Peak current, deci-A (A * 10).            */
    uint16_t lowestCellMv;  /**< [22..23] Lowest cell voltage, mV.                  */
    int16_t  maxTempDc;     /**< [24..25] Max temperature, deci-degC (degC * 10).   */
    uint8_t  sohPct;        /**< [26]     State of health, %.                       */
    uint8_t  dodPct;        /**< [27]     Depth of discharge used, %.               */
    uint8_t  numFaults;     /**< [28]     Fault count during this flight.           */
    uint8_t  reserved;      /**< [29]     Reserved (0).                             */
    uint16_t crc;           /**< [30..31] CRC-16/CCITT-FALSE of bytes [0..29].      */
} BmsFlightLog_Record;

/** Snapshot produced by the flight-summary algorithm at end of a flight. */
typedef struct
{
    uint32_t energyCwh;
    uint16_t flightTimeMin;
    uint16_t avgPowerDw;
    int16_t  avgCurrentDa;
    int16_t  peakCurrentDa;
    uint16_t lowestCellMv;
    int16_t  maxTempDc;
    uint8_t  sohPct;
    uint8_t  dodPct;
    uint8_t  numFaults;
} BmsFlightLog_Snapshot;

/** @brief Load header from NVOCMP (seeding 10 dummy records once if empty and enabled). */
void BmsFlightLog_Init(void);

/**
 * @brief Append one flight summary (deduplicated against the newest stored cycleCount).
 *
 * @param[in] u16CycleCount  Battery cycle count for this flight.
 * @param[in] u32EpochS      Unix epoch seconds (0 if unsynchronized).
 * @param[in] pstSnap        Flight summary snapshot.
 * @return true when stored in NVOCMP; false on NULL, duplicate cycleCount, or NV error.
 */
bool BmsFlightLog_Capture(uint16_t u16CycleCount, uint32_t u32EpochS, const BmsFlightLog_Snapshot *pstSnap);

/** @brief Read record by age (0 = newest .. count-1 = oldest). False if missing/corrupt. */
bool BmsFlightLog_Read(uint8_t u8Age, BmsFlightLog_Record *pstOut);

/** @brief Number of valid stored records (0..BMS_FLIGHT_LOG_DEPTH). */
uint8_t BmsFlightLog_Count(void);

/** @brief Newest assigned flight sequence (0 if empty). */
uint32_t BmsFlightLog_LastSeq(void);

#ifdef __cplusplus
}
#endif

#endif /* BMS_FLIGHT_LOG_H */
