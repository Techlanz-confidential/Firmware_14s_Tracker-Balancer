/**
 * @file  app_oad.c
 * @brief Compact Dual-Image On-Chip OAD integration using MCUboot swap trailers.
 *
 * Design notes:
 * - MCUboot (0x00000..0x05FFF) verifies SHA-256 and ECDSA-P256 before it swaps. The same check
 *   runs here when the transfer ends: a wrongly signed image is refused at once, and a new
 *   signing key (3_BLE/Security, service 0xFFB0) is stored only when an image fits it.
 * - Uses ROM DriverLib HAPI calls with stack RAM buffers to write the MCUboot
 *   test-swap trailer in the secondary slot and confirm image_ok after boot.
 *
 *   app: OAD service writes the new image to the second slot, block by block
 *        |
 *   Oad_ProfileCallback(): start, and again at the end
 *        |  pack at rest (Standby, Sleep, Storage), SOC high enough, no fault?   Oad_IsPackSafe()
 *        |  version newer than the running one?                                  Oad_IsVersionAccepted()
 *        |  SHA-256 and ECDSA P-256 signature of our key?                        KeyRotation_VerifyImage()
 *        v
 *   Oad_SetBootPending(): "try this image once" -> reset -> MCUboot checks it again and swaps the slots
 *        |
 *   the new firmware runs for a while -> OAD_ProcessBootConfirmation(): image_ok
 *        | it never gets there (crash, watchdog)
 *   MCUboot swaps back to the old firmware at the next reset
 */

#if defined(OAD_CFG) && defined(OAD_DUAL_IMAGE)

#include "3_BLE/Profiles/app_oad.h"
#include "3_BLE/bms_telemetry.h"
#include "3_BLE/Security/key_rotation.h"
#include "3_BLE/Security/key_rotation_service.h"
#include "3_BLE/Security/key_storage.h"
#include "3_BLE/Security/oad_signature_verify.h"

#include <stdint.h>
#include <stdbool.h>
#include <string.h>

#include <ti/drivers/dpl/ClockP.h>
#include <ti/drivers/dpl/HwiP.h>
#include <ti/devices/DeviceFamily.h>
/* clang-format off */
#include DeviceFamily_constructPath(driverlib/flash.h)
/* clang-format on */

#include "ti/ble/profiles/oad/oad_profile.h"
#include "ti/ble/app_util/sw_update/sw_update.h"
#include "6_SOC_Indicator/bms_soc_display.h"

extern void OADProfile_SetProgressCallback(void (*cb)(uint8_t percent));

/* Set to 1 to enforce pack state, SOC, and AFE fault checks before OAD
 * (production: on; 0u only for unconstrained OAD testing). */
#ifndef OAD_ENFORCE_BMS_SAFETY_GATE
#define OAD_ENFORCE_BMS_SAFETY_GATE (1u)
#endif

/* Set to 1 to reject same-version or older candidate images before OAD
 * (production: on; 0u only for unconstrained OAD testing). */
#ifndef OAD_ENFORCE_VERSION_GATE
#define OAD_ENFORCE_VERSION_GATE (1u)
#endif

#if OAD_ENFORCE_BMS_SAFETY_GATE
#include "2_AFE_Layer/bms_core.h"
#endif

/*============================================================================*/
/*                             FLASH LAYOUT                                   */
/*============================================================================*/

#ifndef APP_HDR_ADDR
#define APP_HDR_ADDR (0x6000u)
#endif

#define OAD_PRIMARY_BASE    ((uint32_t)(APP_HDR_ADDR))
#define OAD_SLOT_SIZE       (0x38000u)
#define OAD_SECONDARY_BASE  (OAD_PRIMARY_BASE + OAD_SLOT_SIZE)
#define OAD_FLASH_SECTOR_SZ (0x800u)

/* BOOT_MAX_ALIGN == 8 trailer offsets relative to slot base (bootutil_priv.h). */
#define OAD_TRAILER_INFO_OFF      (OAD_SLOT_SIZE - 40u)
#define OAD_TRAILER_COPY_DONE_OFF (OAD_SLOT_SIZE - 32u)
#define OAD_TRAILER_IMAGE_OK_OFF  (OAD_SLOT_SIZE - 24u)
#define OAD_TRAILER_MAGIC_OFF     (OAD_SLOT_SIZE - 16u)

#define OAD_TRAILER_SIZE_BYTES (40u)
#define OAD_SWAP_TYPE_TEST     (2u)
#define OAD_BOOT_FLAG_SET      (1u)
#define OAD_BOOT_FLAG_UNSET    (0xFFu)

#if OAD_ENFORCE_BMS_SAFETY_GATE
#define OAD_MIN_SOC_PCT   (30u)
#define OAD_CHART_STANDBY (0u)
#define OAD_CHART_SLEEP   (11u)
#define OAD_CHART_STORAGE (12u)
#endif

/* App_TaskUsageAndClock period is 1000 ms -> confirm after ~5 s of healthy runtime. */
#define OAD_CONFIRM_DELAY_TICKS (5u)

/*============================================================================*/
/*                              LOCAL STATE                                   */
/*============================================================================*/

/* Standard MCUboot magic for BOOT_MAX_ALIGN == 8 (little-endian bootutil_public.c). */
static const uint8_t oad_bootMagic[16] = {0x77u, 0xc2u, 0x95u, 0xf3u, 0x60u, 0xd2u, 0xefu, 0x7fu,
                                          0x35u, 0x52u, 0x50u, 0x0fu, 0x2cu, 0xb6u, 0x79u, 0x80u};

static bool oad_confirmDone = false;
static uint8_t oad_confirmTicks = 0u;
static bool oad_candidateRejected = false;

/*============================================================================*/
/*                           SAFETY & TRAILER HELPERS                         */
/*============================================================================*/

/**
 * @brief Enforce safe BMS conditions before starting or accepting an OAD image.
 *
 * When a valid AFE/model sample is active, requires stationary pack state
 * (Standby, Sleep, or Storage), >= 30% SOC, and zero active safety/AFE faults.
 * Allows OAD if the AFE is not yet producing valid pack samples (e.g. bench
 * LaunchPad testing or AFE recovery).
 */
static bool Oad_IsPackSafe(void)
{
#if OAD_ENFORCE_BMS_SAFETY_GATE
    BmsAfe_Reading reading;

    if ((BmsCore_GetReading(&reading) == false) || (reading.model.sampleValid == false))
    {
        return true;
    }

    if ((reading.storageActive == false) && (reading.model.batteryState != OAD_CHART_STANDBY) &&
        (reading.model.batteryState != OAD_CHART_SLEEP) && (reading.model.batteryState != OAD_CHART_STORAGE))
    {
        return false;
    }

    if (reading.model.socPercent < OAD_MIN_SOC_PCT)
    {
        return false;
    }

    if (((reading.activeAfeFaults & ~BMS_FAULT_AFE_LOST) != 0u) || /* a lost AFE may need the update */
        (reading.safety[1] != 0u) || (reading.safety[3] != 0u) || (reading.safety[5] != 0u))
    {
        return false;
    }
#endif

    return true;
}

/* 0x17 exposes three one-byte components. Report the running primary header
 * so two signed versions of the same application can be distinguished. */
void OAD_GetRunningVersion(uint8_t version[3])
{
    const struct image_header *header = (const struct image_header *)OAD_PRIMARY_BASE;
    if (header->ih_magic == IMAGE_MAGIC && header->ih_ver.iv_revision <= UINT8_MAX)
    {
        version[0] = header->ih_ver.iv_major;
        version[1] = header->ih_ver.iv_minor;
        version[2] = (uint8_t)header->ih_ver.iv_revision;
    }
}

/**
 * @brief Reject downgrades or identical versions against the running primary header.
 */
static bool Oad_IsVersionAccepted(const struct image_header *candidateHdr)
{
    if (candidateHdr == NULL)
    {
        return false;
    }

#if OAD_ENFORCE_VERSION_GATE
    const struct image_version *currentVer;

    currentVer = (const struct image_version *)SwUpdate_GetSWVersion(OAD_PRIMARY_BASE);
    if (currentVer == NULL)
    {
        return false;
    }

    return SwUpdate_IsVersionGreater(&candidateHdr->ih_ver, currentVer);
#else
    return true;
#endif
}

/**
 * @brief Write MCUboot's secondary test-swap trailer (swap_info=TEST, magic) to 0x75FD8.
 *
 * Erases the secondary slot's last 2 KiB sector first so pre-padded or stale
 * trailers cannot corrupt a test swap.
 */
static bool Oad_SetBootPending(void)
{
    uint32_t sectorAddr = OAD_SECONDARY_BASE + OAD_SLOT_SIZE - OAD_FLASH_SECTOR_SZ;
    uint32_t status;
    uintptr_t key;
    /* Stack buffer in SRAM (DriverLib forbids Flash source buffers). */
    uint8_t trailer[OAD_TRAILER_SIZE_BYTES];

    memset(trailer, OAD_BOOT_FLAG_UNSET, sizeof(trailer));
    trailer[0] = OAD_SWAP_TYPE_TEST; /* image 0, swap type TEST */
    memcpy(&trailer[OAD_TRAILER_SIZE_BYTES - sizeof(oad_bootMagic)], oad_bootMagic, sizeof(oad_bootMagic));

    key = HwiP_disable();
    status = FlashEraseSector(sectorAddr);
    if (status == FAPI_STATUS_SUCCESS)
    {
        status = FlashProgram(trailer, OAD_SECONDARY_BASE + OAD_TRAILER_INFO_OFF, sizeof(trailer));
    }
    HwiP_restore(key);

    return (status == FAPI_STATUS_SUCCESS);
}

/** @brief Erase the header of a refused image, so that nothing can start it. */
static void Oad_InvalidateCandidateImage(void)
{
    uintptr_t key = HwiP_disable();

    (void)FlashEraseSector(OAD_SECONDARY_BASE);
    HwiP_restore(key);
}

/**
 * @brief Application callback invoked by the TI OAD profile state machine.
 */
static OADProfile_AppCommand_e Oad_ProfileCallback(OADProfile_App_Msg_e msg, void *pData)
{
    switch (msg)
    {
        case OAD_PROFILE_MSG_NEW_IMG_IDENTIFY:
            oad_candidateRejected = false;
            if (Oad_IsPackSafe() && Oad_IsVersionAccepted((const struct image_header *)pData))
            {
                return OAD_PROFILE_PROCEED;
            }
            return OAD_PROFILE_CANCEL;

        case OAD_PROFILE_MSG_START_DOWNLOAD:
            oad_candidateRejected = false;
            if (Oad_IsPackSafe())
            {
                BmsSocDisplay_SetOtaState(true, 0u);
                return OAD_PROFILE_PROCEED;
            }
            BmsSocDisplay_FlushOta(false, 0u);
            return OAD_PROFILE_CANCEL;

        case OAD_PROFILE_MSG_FINISH_DOWNLOAD:
            if (oad_candidateRejected)
            {
                BmsSocDisplay_FlushOta(false, 0u);
                return OAD_PROFILE_CANCEL;
            }
            if (KeyRotation_VerifyImage(OAD_SECONDARY_BASE) != OAD_SIG_OK)
            {
                oad_candidateRejected = true;
                Oad_InvalidateCandidateImage();
                BmsSocDisplay_FlushOta(false, 0u);
                return OAD_PROFILE_CANCEL;
            }
            BmsSocDisplay_FlushOta(true, 100u); /* show 100% while preparing MCUboot swap */
            BmsTelemetry_SaveBeforeReset(); /* the board restarts into the new image */
            if (Oad_SetBootPending())
            {
                return OAD_PROFILE_PROCEED;
            }
            BmsSocDisplay_FlushOta(false, 0u);
            return OAD_PROFILE_CANCEL;

        case OAD_PROFILE_MSG_RESET_REQ:
            if (BmsSocDisplay_IsOtaTxActive())
            {
                ClockP_usleep(15000u); /* let final 100% frame finish at 115200 8N1 (~5 ms) */
            }
            return OAD_PROFILE_PROCEED;

        case OAD_PROFILE_MSG_CANCEL_DOWNLOAD:
        case OAD_PROFILE_MSG_DOWNLOAD_FAILED:
        case OAD_PROFILE_MSG_TIMEOUT:
            BmsSocDisplay_FlushOta(false, 0u);
            return OAD_PROFILE_PROCEED;

        case OAD_PROFILE_MSG_REVOKE_IMG_HDR:
        default:
            return OAD_PROFILE_PROCEED;
    }
}

/*============================================================================*/
/*                              PUBLIC API                                    */
/*============================================================================*/

static void Oad_OnProgress(uint8_t percent)
{
    BmsSocDisplay_SetOtaState(true, percent);
}

bStatus_t OAD_Start(void)
{
    /* The signing key: rotated ones come from flash, a blank board gets the factory default. */
    KeyStore_Init();
    if (KeyStore_HasValidKey() == false)
    {
        (void)KeyStore_ProvisionDefaultKey();
    }
    (void)OadSigVerify_Init();
    KeyRotation_SetPolicyCheck(Oad_IsPackSafe);
    (void)KeyRotation_AddService();
    OADProfile_SetProgressCallback(Oad_OnProgress);

    return OADProfile_start(&Oad_ProfileCallback);
}

void OAD_ProcessBootConfirmation(void)
{
    const uint8_t *magic;
    uint8_t copyDone;
    uint8_t imageOk;
    /* Stack buffer in SRAM (DriverLib forbids Flash source buffers). */
    uint8_t flag[8];
    uint32_t status;
    uintptr_t key;

    if (oad_confirmDone)
    {
        return;
    }

    magic = (const uint8_t *)(OAD_PRIMARY_BASE + OAD_TRAILER_MAGIC_OFF);
    copyDone = *(const volatile uint8_t *)(OAD_PRIMARY_BASE + OAD_TRAILER_COPY_DONE_OFF);
    imageOk = *(const volatile uint8_t *)(OAD_PRIMARY_BASE + OAD_TRAILER_IMAGE_OK_OFF);

    if ((memcmp(magic, oad_bootMagic, sizeof(oad_bootMagic)) != 0) || (copyDone != OAD_BOOT_FLAG_SET) ||
        (imageOk == OAD_BOOT_FLAG_SET))
    {
        /* Not a freshly test-swapped image (or already confirmed). */
        oad_confirmDone = true;
        return;
    }

    if (oad_confirmTicks < OAD_CONFIRM_DELAY_TICKS)
    {
        oad_confirmTicks++;
        return;
    }

    memset(flag, OAD_BOOT_FLAG_UNSET, sizeof(flag));
    flag[0] = OAD_BOOT_FLAG_SET;

    key = HwiP_disable();
    status = FlashProgram(flag, OAD_PRIMARY_BASE + OAD_TRAILER_IMAGE_OK_OFF, sizeof(flag));
    HwiP_restore(key);

    if (status == FAPI_STATUS_SUCCESS)
    {
        oad_confirmDone = true;
    }
}

#endif /* OAD_CFG && OAD_DUAL_IMAGE */
