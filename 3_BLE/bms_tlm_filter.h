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
#define BMS_TLM_FILTER_DEPTH (3u)

/** Sliding 3-cycle history across AFE VC channels for BLE telemetry display. */
typedef struct
{
    int16_t history[BMS_TLM_FILTER_CHANNELS][BMS_TLM_FILTER_DEPTH];
    uint32_t lastCycle;
    uint16_t cellMap;
    uint8_t count;
    uint8_t head;
    bool hasOutput;
    int16_t outputMv[BMS_TLM_FILTER_CHANNELS];
} BmsTlm_CellFilter;

/**
 * @brief For an active open-wire fault: set the open cells to 0.
 *
 * Open is a cell at or under the CUV trip next to one at or over the COV trip (TRM 5.3.24): its pin is
 * floating and still draining. Any other cell keeps its reading, also when the wire is back.
 */
static inline void BmsTlm_ZeroOpenCells(int16_t channelMv[BMS_TLM_FILTER_CHANNELS], uint16_t cellMapValue,
                                        uint16_t cuvTripMv, uint16_t covTripMv)
{
    uint16_t open = 0u;
    int8_t prev = -1; /* the used cell below this one */
    uint8_t ch;

    for (ch = 0u; ch < BMS_TLM_FILTER_CHANNELS; ch++)
    {
        if ((cellMapValue & (uint16_t)(1u << ch)) == 0u)
        {
            continue;
        }
        if (prev >= 0)
        {
            int32_t below = channelMv[prev];
            int32_t this = channelMv[ch];

            if ((below <= (int32_t)cuvTripMv) && (this >= (int32_t)covTripMv))
            {
                open |= (uint16_t)(1u << (uint8_t)prev);
            }
            if ((this <= (int32_t)cuvTripMv) && (below >= (int32_t)covTripMv))
            {
                open |= (uint16_t)(1u << ch);
            }
        }
        prev = (int8_t)ch;
    }

    for (ch = 0u; ch < BMS_TLM_FILTER_CHANNELS; ch++)
    {
        if ((open & (uint16_t)(1u << ch)) != 0u)
        {
            channelMv[ch] = 0;
        }
    }
}

/**
 * @brief Reset telemetry filter history and cached output snapshot.
 */
static inline void BmsTlm_CellFilterInit(BmsTlm_CellFilter *filter)
{
    if (filter != NULL)
    {
        (void)memset(filter, 0, sizeof(*filter));
    }
}

/**
 * @brief Compute median of @p countValue int16_t samples (1..BMS_TLM_FILTER_DEPTH).
 */
static inline int16_t BmsTlm_MedianSample(const int16_t *samples, uint8_t countValue)
{
    int16_t sorted[BMS_TLM_FILTER_DEPTH];
    uint8_t i;
    uint8_t j;

    for (i = 0u; i < countValue; i++)
    {
        int16_t val = samples[i];
        for (j = i; (j > 0u) && (sorted[j - 1u] > val); j--)
        {
            sorted[j] = sorted[j - 1u];
        }
        sorted[j] = val;
    }

    if ((countValue & 1u) != 0u)
    {
        return sorted[countValue / 2u];
    }

    return (int16_t)(((int32_t)sorted[(countValue / 2u) - 1u] + (int32_t)sorted[countValue / 2u]) / 2);
}

/**
 * @brief Push one completed AFE scan into the telemetry median window if @p cycle is new.
 *
 * Ignores duplicate polls where @p cycle matches the previous sample or is 0 (before first scan).
 * Resets history automatically if @p cellMapValue changes or @p cycle wraps/restarts.
 */
static inline void BmsTlm_CellFilterPush(BmsTlm_CellFilter *filter, uint32_t cycle, uint16_t cellMapValue,
                                         const int16_t channelMv[BMS_TLM_FILTER_CHANNELS])
{
    uint8_t ch;

    if ((filter == NULL) || (channelMv == NULL) || (cycle == 0u) || (cellMapValue == 0u))
    {
        return;
    }

    if ((filter->lastCycle != 0u) && ((cellMapValue != filter->cellMap) || (cycle < filter->lastCycle)))
    {
        BmsTlm_CellFilterInit(filter);
    }

    if (cycle == filter->lastCycle)
    {
        return;
    }

    filter->lastCycle = cycle;
    filter->cellMap = cellMapValue;

    for (ch = 0u; ch < BMS_TLM_FILTER_CHANNELS; ch++)
    {
        if ((cellMapValue & (uint16_t)(1u << ch)) != 0u)
        {
            filter->history[ch][filter->head] = channelMv[ch];
        }
        else
        {
            filter->history[ch][filter->head] = 0;
        }
    }

    filter->head = (uint8_t)((filter->head + 1u) % BMS_TLM_FILTER_DEPTH);
    if (filter->count < BMS_TLM_FILTER_DEPTH)
    {
        filter->count++;
    }
}

/**
 * @brief Refresh @c filter->outputMv from the current sliding window.
 *
 * Called at the start of a telemetry frame set (slot 0) so 0xA1, 0xA2, and 0xAF all
 * reflect the exact same smoothed cell set for that @c setSeq.
 */
static inline void BmsTlm_CellFilterLatch(BmsTlm_CellFilter *filter, uint16_t cellMapValue)
{
    uint8_t ch;

    if ((filter == NULL) || (filter->count == 0u) || (cellMapValue != filter->cellMap))
    {
        return;
    }

    for (ch = 0u; ch < BMS_TLM_FILTER_CHANNELS; ch++)
    {
        if ((cellMapValue & (uint16_t)(1u << ch)) != 0u)
        {
            filter->outputMv[ch] = BmsTlm_MedianSample(filter->history[ch], filter->count);
        }
        else
        {
            filter->outputMv[ch] = 0;
        }
    }

    filter->hasOutput = true;
}

#ifdef __cplusplus
}
#endif

#endif /* BMS_TLM_FILTER_H */
