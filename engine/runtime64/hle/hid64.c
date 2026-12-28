// nn::hid's controller applet (ShowControllerSupport): on a Switch the system's "connect controllers" screen. Koï
// shows its own (front_seats). Without Koï it answers at once with the players input64.c has connected (player 1, and players 2 to 4 while their
// gamepad is there), within what the game asked for.
#include "../front.h"
#include "../rt64.h"

int input_players(void);  // (input64.c)
void am_set_focus(int state);  // (services/am64.c)

// ControllerSupportArg: {int8 playerCountMin, playerCountMax; bool enableTakeOverConnection, enableLeftJustify,
// enablePermitJoyDual, enableSingleMode, enableIdentificationColor; ...colours, explain texts}
// ControllerSupportResultInfo { int8 playerCount; char reserved[3]; uint32 selectedId; }
HLE_FUNC("_ZN2nn3hid21ShowControllerSupportEPNS0_27ControllerSupportResultInfoERKNS0_20ControllerSupportArgE",
         hid_show_controller_support) {
    int min = 1, max = 4, single = 0;
    if (c->x[1]) {
        min = (int8_t)LD8(c->x[1]);
        max = (int8_t)LD8(c->x[1] + 1);
        single = LD8(c->x[1] + 5);
    }
    if (single) max = 1;
    if (max < 1) max = 4;  // (-1: no limit)
    int have = input_players(), n = have < max ? have : max;
    LOG("[applet] controller support: players %d..%d%s, %d connected -> %d%s\n", min, max, single ? " (single mode)" : "",
        have, n, n < min ? " (fewer than asked: connect more gamepads, or NX_PLAYER2=keys)" : "");
    // The system's screen takes the focus, then gives it back: Mario Kart 8 Deluxe's multiplayer menus take no button
    // before they have seen both.
    am_set_focus(2);
    int seated = front_seats(min, max);
    if (seated == -1) os_sleep_ns(300000000);
    am_set_focus(1);
    if (seated == -2) {
        LOG("[applet] controller support: given up\n");
        c->x[0] = 202 | 3101 << 9;  // ResultControllerSupportCanceled
        return;
    }
    if (seated >= 0) n = seated > 0 ? seated : 1;  // (nobody: player 1 has the keyboard)
    if (c->x[0]) {
        ST8(c->x[0], (uint8_t)n);
        ST32(c->x[0] + 4, 0);  // selected: No1
    }
    c->x[0] = 0;
}
// The Joy-Con strap guide (Switch 2: a system screen showing how to attach the straps; Fire Emblem Fortune's Weave
// opens it from a menu). None here: closed at once. The SDK's own version reads the hold type from hid state that
// isn't modelled (a null pointer: the player's crash).
HLE_FUNC("_ZN2nn3hid24ShowControllerStrapGuideERKNS0_13StrapGuideArgE", hid_show_strap_guide) {
    LOG("[applet] controller strap guide: closed at once\n");
    c->x[0] = 0;
}
