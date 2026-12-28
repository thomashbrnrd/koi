// More of nn::hid at the library level, for the calls Smash makes beyond what input64.c covers: Joy-Con assignment
// and LED, controller colours, the GameCube rumble, the "seven" six-axis sensor. The SDK's own versions talk to
// the hid service and its shared memory, which aren't modelled; some of them abort when that isn't there.
#include "../rt64.h"

static void ok(Cpu *c) { c->x[0] = 0; }

HLE_FUNC("_ZN2nn3hid14InitializeNpadEv", hid_init_npad) { ok(c); }
// The styles the game takes (input64.c reports one of them: Super Mario Party takes single Joy-Cons only, 0x18) and
// its Joy-Con hold type (0 vertical, 1 horizontal), as the game set them: GetNpadJoyHoldType gives it back.
uint32_t g_hid_supported_styles;  // (0: not set - FullKey)
uint32_t g_hid_hold_type;  // (input64.c: a horizontal single Joy-Con's buttons and stick)
HLE_FUNC("_ZN2nn3hid24SetSupportedNpadStyleSetENS_4util10BitFlagSetILi32ENS0_12NpadStyleTagEEE", hid_set_styles) {
    g_hid_supported_styles = (uint32_t)c->x[0];
    LOG("[input] the game takes npad styles %#x\n", g_hid_supported_styles);
    ok(c);
}
HLE_FUNC("_ZN2nn3hid22SetSupportedNpadIdTypeEPKjm", hid_set_ids) { ok(c); }
HLE_FUNC("_ZN2nn3hid18SetNpadJoyHoldTypeENS0_15NpadJoyHoldTypeE", hid_set_hold) { g_hid_hold_type = (uint32_t)c->x[0]; ok(c); }
HLE_FUNC("_ZN2nn3hid18GetNpadJoyHoldTypeEv", hid_get_hold) { c->x[0] = g_hid_hold_type; }
HLE_FUNC("_ZN2nn3hid20GetNpadJoyAssignmentERKj", hid_get_assignment) { c->x[0] = 0; }  // dual
HLE_FUNC("_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKjNS0_17NpadJoyDeviceTypeE", hid_single2) { ok(c); }
HLE_FUNC("_ZN2nn3hid30SetNpadJoyAssignmentModeSingleERKj", hid_single) { ok(c); }
HLE_FUNC("_ZN2nn3hid28SetNpadJoyAssignmentModeDualERKj", hid_dual) { ok(c); }
HLE_FUNC("_ZN2nn3hid23MergeSingleJoyAsDualJoyERKjS2_", hid_merge) { ok(c); }
HLE_FUNC("_ZN2nn3hid18SwapNpadAssignmentERKjS2_", hid_swap) { ok(c); }
HLE_FUNC("_ZN2nn3hid14DisconnectNpadERKj", hid_disconnect) { ok(c); }
HLE_FUNC("_ZN2nn3hid21StartLrAssignmentModeEv", hid_lr_start) { ok(c); }
HLE_FUNC("_ZN2nn3hid20StopLrAssignmentModeEv", hid_lr_stop) { ok(c); }

// GetPlayerLedPattern(const NpadIdType &) -> LED bits: player n lights LED n
HLE_FUNC("_ZN2nn3hid19GetPlayerLedPatternERKj", hid_led) {
    uint32_t id = LD32(c->x[0]);
    c->x[0] = id < 4 ? 1u << id : id < 8 ? (1u << (id - 4)) | 8u : 0;
}

// NpadControllerColor {Unorm8x4 main, sub}: a Pro Controller's dark body, light grips. -> nn::Result
static void put_color(uint64_t p) {
    if (!p) return;
    ST32(p, 0xFF2D2D2Du);
    ST32(p + 4, 0xFFE6E6E6u);
}
HLE_FUNC("_ZN2nn3hid22GetNpadControllerColorEPNS0_19NpadControllerColorERKj", hid_color) {
    put_color(c->x[0]);
    ok(c);
}
HLE_FUNC("_ZN2nn3hid22GetNpadControllerColorEPNS0_19NpadControllerColorES2_RKj", hid_color2) {  // (left, right Joy-Con)
    put_color(c->x[0]);
    put_color(c->x[1]);
    ok(c);
}

// ---- rumble: accepted, inert
HLE_FUNC("_ZN2nn3hid22GetVibrationDeviceInfoEPNS0_19VibrationDeviceInfoERKNS0_21VibrationDeviceHandleE", hid_vib_info) {
    uint64_t info = c->x[0];
    uint32_t h = c->x[1] ? LD32(c->x[1]) : 0;
    if (info) { ST32(info, 1); ST32(info + 4, (h >> 16) & 0xFF); }  // linear resonant actuator; left / right
    ok(c);
}
HLE_FUNC("_ZN2nn3hid25SendVibrationGcErmCommandERKNS0_21VibrationDeviceHandleERKNS0_21VibrationGcErmCommandE", hid_gc_erm) { ok(c); }
HLE_FUNC("_ZN2nn3hid23GetActualVibrationValueEPNS0_14VibrationValueERKNS0_21VibrationDeviceHandleE", hid_vib_value) {
    if (c->x[0]) memset(G2H(c->x[0]), 0, 16);
    ok(c);
}
HLE_FUNC("_ZN2nn3hid30GetActualVibrationGcErmCommandEPNS0_21VibrationGcErmCommandERKNS0_21VibrationDeviceHandleE",
         hid_gc_erm_get) {
    if (c->x[0]) ST32(c->x[0], 0);  // stop
    ok(c);
}

// ---- the console-motion ("seven six-axis") sensor: none
HLE_FUNC("_ZN2nn3hid28InitializeSevenSixAxisSensorEPvm", hid_seven_init) { ok(c); }
HLE_FUNC("_ZN2nn3hid23StartSevenSixAxisSensorEv", hid_seven_start) { ok(c); }
HLE_FUNC("_ZN2nn3hid22StopSevenSixAxisSensorEv", hid_seven_stop) { ok(c); }
HLE_FUNC("_ZN2nn3hid27GetSevenSixAxisSensorStatesEPNS0_23SevenSixAxisSensorStateEi", hid_seven_states) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn3hid26IsSevenSixAxisSensorAtRestEv", hid_seven_rest) { c->x[0] = 1; }
