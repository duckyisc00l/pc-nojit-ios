/* XInput (xinput1_4 / xinput1_3 / xinput9_1_0): controller state comes from the read function the host registers
 * (x2_win64_set_gamepad_source); with none registered, or no controller in the slot, it reports not connected.
 * Games may get these functions through the import table or through LoadLibrary/GetProcAddress. */
#include "win64.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ERROR_SUCCESS 0u
#define ERROR_BAD_ARGUMENTS 160u
#define ERROR_DEVICE_NOT_CONNECTED 1167u

static int (*g_source)(uint32_t index, x2_gamepad *out);
static x2_gamepad g_last[4];
static uint32_t g_packet[4];
/* Buttons/triggers injected by scripts: merged with the host controller source, to walk a fixed sequence with nobody operating. */
static volatile uint16_t g_script_buttons;
static volatile uint8_t g_script_lt, g_script_rt;

void x2_win64_set_gamepad_source(int (*source)(uint32_t index, x2_gamepad *out)) { g_source = source; }

void x2_win64_script_pad(uint16_t set, uint16_t clear, int left_trigger, int right_trigger)
{
    g_script_buttons = (uint16_t)((g_script_buttons | set) & ~clear);
    if (left_trigger >= 0) g_script_lt = (uint8_t)left_trigger;
    if (right_trigger >= 0) g_script_rt = (uint8_t)right_trigger;
}

static int read_pad(uint32_t index, x2_gamepad *pad)
{
    memset(pad, 0, sizeof *pad);
    int present = index < 4 && g_source && g_source(index, pad);
    if (index == 0) {
        if (g_script_buttons || g_script_lt || g_script_rt) present = 1;
        pad->buttons |= g_script_buttons;
        if (g_script_lt > pad->left_trigger) pad->left_trigger = g_script_lt;
        if (g_script_rt > pad->right_trigger) pad->right_trigger = g_script_rt;
    }
    return present;
}

static void trace_first(const char *what)
{
    static int seen;
    const char *trace = getenv("X2_INPUT_TRACE");
    if (!seen && trace && trace[0] == '1') { seen = 1; fprintf(stderr, "x2 xinput: first %s\n", what); }
}

/* XInputGetState(index, XINPUT_STATE *): dwPacketNumber@0, XINPUT_GAMEPAD@4
 * (wButtons, bLeftTrigger, bRightTrigger, sThumbLX/LY/RX/RY). The packet number increments when the state changes. */
static void h_XInputGetState(CPU *c)
{
    trace_first("XInputGetState");
    uint32_t index = (uint32_t)c->rcx;
    x2_gamepad pad;
    if (index >= 4 || !c->rdx) { x2_hle_return(c, ERROR_BAD_ARGUMENTS); return; }
    if (!read_pad(index, &pad)) { x2_hle_return(c, ERROR_DEVICE_NOT_CONNECTED); return; }
    if (memcmp(&pad, &g_last[index], sizeof pad)) {
        g_last[index] = pad; g_packet[index]++;
        const char *trace = getenv("X2_INPUT_TRACE");
        if (trace && trace[0] == '1' && g_packet[index] <= 4)
            fprintf(stderr, "x2 xinput: pad %u packet %u buttons=0x%04x ly=%d\n", index, g_packet[index], pad.buttons, pad.thumb_ly);
    }
    uint8_t state[16];
    memcpy(state, &g_packet[index], 4);
    memcpy(state + 4, &pad.buttons, 2);
    state[6] = pad.left_trigger; state[7] = pad.right_trigger;
    memcpy(state + 8, &pad.thumb_lx, 2); memcpy(state + 10, &pad.thumb_ly, 2);
    memcpy(state + 12, &pad.thumb_rx, 2); memcpy(state + 14, &pad.thumb_ry, 2);
    memcpy((void *)(uintptr_t)c->rdx, state, sizeof state);
    x2_hle_return(c, ERROR_SUCCESS);
}

/* XInputSetState(index, XINPUT_VIBRATION *): vibration is not wired to the host yet; returns success when connected */
static void h_XInputSetState(CPU *c)
{
    trace_first("XInputSetState");
    uint32_t index = (uint32_t)c->rcx;
    x2_gamepad pad;
    if (index >= 4 || !c->rdx) { x2_hle_return(c, ERROR_BAD_ARGUMENTS); return; }
    x2_hle_return(c, read_pad(index, &pad) ? ERROR_SUCCESS : ERROR_DEVICE_NOT_CONNECTED);
}

/* XInputGetCapabilities(index, flags, XINPUT_CAPABILITIES *): a standard gamepad, 20 bytes */
static void h_XInputGetCapabilities(CPU *c)
{
    uint32_t index = (uint32_t)c->rcx;
    x2_gamepad pad;
    if (index >= 4 || !c->r8) { x2_hle_return(c, ERROR_BAD_ARGUMENTS); return; }
    if (!read_pad(index, &pad)) { x2_hle_return(c, ERROR_DEVICE_NOT_CONNECTED); return; }
    uint8_t caps[20] = { 1, 1 };                                   /* XINPUT_DEVTYPE_GAMEPAD, SUBTYPE_GAMEPAD */
    uint16_t buttons = 0xF3FF; memcpy(caps + 4, &buttons, 2);      /* supported buttons */
    caps[6] = caps[7] = 0xFF;
    int16_t full = -64; memcpy(caps + 8, &full, 2); memcpy(caps + 10, &full, 2);
    memcpy(caps + 12, &full, 2); memcpy(caps + 14, &full, 2);
    memcpy((void *)(uintptr_t)c->r8, caps, sizeof caps);
    x2_hle_return(c, ERROR_SUCCESS);
}

static void h_XInputEnable(CPU *c) { (void)c; x2_hle_return(c, 0); }

#define XINPUT_DLL(dll) \
    { dll, "XInputGetState", h_XInputGetState }, { dll, "XInputSetState", h_XInputSetState }, \
    { dll, "XInputGetCapabilities", h_XInputGetCapabilities }, { dll, "XInputEnable", h_XInputEnable }
/* xinput1_3 is imported by ordinal in some builds: 2 = GetState, 3 = SetState. */
#define XINPUT_ORD(dll) \
    { dll, "#2", h_XInputGetState }, { dll, "#3", h_XInputSetState }
const x2_hle_entry x2_win64_hle_xinput[] = {
    XINPUT_DLL("xinput1_4.dll"), XINPUT_DLL("xinput1_3.dll"), XINPUT_DLL("xinput9_1_0.dll"),
    XINPUT_ORD("xinput1_3.dll"),
    { 0, 0, 0 },
};
