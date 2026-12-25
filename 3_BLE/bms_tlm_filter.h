/**
 * @file  bms_tlm_filter.h
 * @brief Telemetry-only 5-sample per-cell median filter for BLE streaming frames (0xA1/0xA2/0xAF).
 *
 * Filters only the BLE telemetry display stream so short external charger/balancer PWM
 * pulses (e.g. 50-70 mV adjacent-lead skew) do not cause transient delta-V jumps in live
 * frames, while leaving AFE protections, fault logging, SOC estimation, and state chart
 * inputs untouched.
 *
 * Every reading goes in, also one the models refuse (a cell <= 0 or > 5500 mV: open wire).
 * Leaving those out froze the display at the last good values until the next connection.
 */
#ifndef BMS_TLM_FILTER_H
#define BMS_TLM_FILTER_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C"
{
#endif

#ifndef BMS_TLM_FILTER_CHANNELS
#define BMS_TLM_FILTER_CHANNELS (16u)
#endif
#define BMS_TLM_FILTER_DEPTH    (3u)

/** Sliding 3-cycle history across AFE VC channels for BLE telemetry display. */
typedef struct
{
    int16_t  history[BMS_TLM_FILTER_CHANNELS][BMS_TLM_FILTER_DEPTH];
    uint32_t lastCycle;
    uint16_t cellMap;
    uint8_t  count;
    uint8_t  head;
    bool     hasOutput;
    int16_t  outputMv[BMS_TLM_FILTER_CHANNELS];
} BmsTlm_CellFilter;

/**
 * @brief For an active open-wire fault: set the open cells to 0.
 *
 * Open is a cell at or under the CUV trip next to one at or over the COV trip (TRM 5.3.24): its pin is
 * floating and still draining. Any other cell keeps its reading, also when the wire is back.
 */
static inline void BmsTlm_ZeroOpenCells(int16_t ps16ChannelMv[BMS_TLM_FILTER_CHANNELS], uint16_t u16CellMap,
                                        uint16_t u16CuvTripMv, uint16_t u16CovTripMv)
{
    uint16_t u16Open = 0u;
    int8_t   s8Prev  = -1; /* the used cell below this one */
    uint8_t  u8Ch;

    for (u8Ch = 0u; u8Ch < BMS_TLM_FILTER_CHANNELS; u8Ch++)
    {
        if ((u16CellMap & (uint16_t)(1u << u8Ch)) == 0u)
        {
            continue;
        }
        if (s8Prev >= 0)
        {
            int32_t s32Below = ps16ChannelMv[s8Prev];
            int32_t s32This  = ps16ChannelMv[u8Ch];

            if ((s32Below <= (int32_t)u16CuvTripMv) && (s32This >= (int32_t)u16CovTripMv))
            {
                u16Open |= (uint16_t)(1u << (uint8_t)s8Prev);
            }
            if ((s32This <= (int32_t)u16CuvTripMv) && (s32Below >= (int32_t)u16CovTripMv))
            {
                u16Open |= (uint16_t)(1u << u8Ch);
            }
        }
        s8Prev = (int8_t)u8Ch;
    }

    for (u8Ch = 0u; u8Ch < BMS_TLM_FILTER_CHANNELS; u8Ch++)
    {
        if ((u16Open & (uint16_t)(1u << u8Ch)) != 0u)
        {
            ps16ChannelMv[u8Ch] = 0;
        }
    }
}

/**
 * @brief Reset telemetry filter history and cached output snapshot.
 */
static inline void BmsTlm_CellFilterInit(BmsTlm_CellFilter *pstFilter)
{
    if (pstFilter != NULL)
    {
        (void)memset(pstFilter, 0, sizeof(*pstFilter));
    }
}

/**
 * @brief Compute median of @p u8Count int16_t samples (1..BMS_TLM_FILTER_DEPTH).
 */
static inline int16_t BmsTlm_MedianSample(const int16_t *ps16Samples, uint8_t u8Count)
{
    int16_t as16Sorted[BMS_TLM_FILTER_DEPTH];
    uint8_t u8I;
    uint8_t u8J;

    for (u8I = 0u; u8I < u8Count; u8I++)
    {
        int16_t s16Val = ps16Samples[u8I];
        for (u8J = u8I; (u8J > 0u) && (as16Sorted[u8J - 1u] > s16Val); u8J--)
        {
            as16Sorted[u8J] = as16Sorted[u8J - 1u];
        }
        as16Sorted[u8J] = s16Val;
    }

    if ((u8Count & 1u) != 0u)
    {
        return as16Sorted[u8Count / 2u];
    }

    return (int16_t)(((int32_t)as16Sorted[(u8Count / 2u) - 1u] + (int32_t)as16Sorted[u8Count / 2u]) / 2);
}

/**
 * @brief Push one completed AFE scan into the telemetry median window if @p u32Cycle is new.
 *
 * Ignores duplicate polls where @p u32Cycle matches the previous sample or is 0 (before first scan).
 * Resets history automatically if @p u16CellMap changes or @p u32Cycle wraps/restarts.
 */
static inline void BmsTlm_CellFilterPush(BmsTlm_CellFilter *pstFilter, uint32_t u32Cycle, uint16_t u16CellMap,
                                         const int16_t ps16ChannelMv[BMS_TLM_FILTER_CHANNELS])
{
    uint8_t u8Ch;

    if ((pstFilter == NULL) || (ps16ChannelMv == NULL) || (u32Cycle == 0u) || (u16CellMap == 0u))
    {
        return;
    }

    if ((pstFilter->lastCycle != 0u) && ((u16CellMap != pstFilter->cellMap) || (u32Cycle < pstFilter->lastCycle)))
    {
        BmsTlm_CellFilterInit(pstFilter);
    }

    if (u32Cycle == pstFilter->lastCycle)
    {
        return;
    }

    pstFilter->lastCycle = u32Cycle;
    pstFilter->cellMap   = u16CellMap;

    for (u8Ch = 0u; u8Ch < BMS_TLM_FILTER_CHANNELS; u8Ch++)
    {
        if ((u16CellMap & (uint16_t)(1u << u8Ch)) != 0u)
        {
            pstFilter->history[u8Ch][pstFilter->head] = ps16ChannelMv[u8Ch];
        }
        else
        {
            pstFilter->history[u8Ch][pstFilter->head] = 0;
        }
    }

    pstFilter->head = (uint8_t)((pstFilter->head + 1u) % BMS_TLM_FILTER_DEPTH);
    if (pstFilter->count < BMS_TLM_FILTER_DEPTH)
    {
        pstFilter->count++;
    }
}

/**
 * @brief Refresh @c pstFilter->outputMv from the current sliding window.
 *
 * Called at the start of a telemetry frame set (slot 0) so 0xA1, 0xA2, and 0xAF all
 * reflect the exact same smoothed cell set for that @c setSeq.
 */
static inline void BmsTlm_CellFilterLatch(BmsTlm_CellFilter *pstFilter, uint16_t u16CellMap)
{
    uint8_t u8Ch;

    if ((pstFilter == NULL) || (pstFilter->count == 0u) || (u16CellMap != pstFilter->cellMap))
    {
        return;
    }

    for (u8Ch = 0u; u8Ch < BMS_TLM_FILTER_CHANNELS; u8Ch++)
    {
        if ((u16CellMap & (uint16_t)(1u << u8Ch)) != 0u)
        {
            pstFilter->outputMv[u8Ch] = BmsTlm_MedianSample(pstFilter->history[u8Ch], pstFilter->count);
        }
        else
        {
            pstFilter->outputMv[u8Ch] = 0;
        }
    }

    pstFilter->hasOutput = true;
}

#ifdef __cplusplus
}
#endif

#endif /* BMS_TLM_FILTER_H */
