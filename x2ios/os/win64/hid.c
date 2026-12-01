/* HID and SetupAPI device enumeration: without an input backend there are no devices in the HID interface class.
 * When an input backend provides controllers, list them here and implement report parsing for HidD_* / HidP_*. */
#include "win64.h"

#include <string.h>

#define DEVINFO_HANDLE 0x7100ull

/* HidD_GetHidGuid(GUID *): GUID_DEVINTERFACE_HID {4D1E55B2-F16F-11CF-88CB-001111000030} */
static void h_HidD_GetHidGuid(CPU *c)
{
    static const uint8_t guid[16] = { 0xB2, 0x55, 0x1E, 0x4D, 0x6F, 0xF1, 0xCF, 0x11,
                                      0x88, 0xCB, 0x00, 0x11, 0x11, 0x00, 0x00, 0x30 };
    if (c->rcx) memcpy((void *)(uintptr_t)c->rcx, guid, 16);
    x2_hle_return(c, 0);
}

/* SetupDiGetClassDevsW(guid, enumerator, hwnd, flags): returns an empty device information set */
static void h_SetupDiGetClassDevsW(CPU *c) { x2_hle_return(c, DEVINFO_HANDLE); }

/* SetupDiEnumDeviceInterfaces(set, devinfo, guid, index, data): the set is empty */
static void h_SetupDiEnumDeviceInterfaces(CPU *c)
{
    x2_win64_set_last_error(c->rcx == DEVINFO_HANDLE ? 259u : 6u);   /* ERROR_NO_MORE_ITEMS / INVALID_HANDLE */
    x2_hle_return(c, 0);
}

static void h_SetupDiDestroyDeviceInfoList(CPU *c) { x2_hle_return(c, c->rcx == DEVINFO_HANDLE); }

const x2_hle_entry x2_win64_hle_hid[] = {
    { "hid.dll", "HidD_GetHidGuid", h_HidD_GetHidGuid },
    { "setupapi.dll", "SetupDiGetClassDevsW", h_SetupDiGetClassDevsW },
    { "setupapi.dll", "SetupDiEnumDeviceInterfaces", h_SetupDiEnumDeviceInterfaces },
    { "setupapi.dll", "SetupDiDestroyDeviceInfoList", h_SetupDiDestroyDeviceInfoList },
    { 0, 0, 0 },
};
