// Software keyboard (naming the protagonist, ...). On the Switch nn::swkbd::ShowKeyboard launches the keyboard
// library applet, which isn't there; this answers at once with NX_SWKBD_TEXT=<UTF-8 text> when set, else the game's
// own initial text (its default name), else the player's name (NX_PLAYER_NAME), else "Koï": given an empty name, a game
// may ask again forever.
// (LAS's runtime/hle/swkbd.c asks through its overlay; runtime64 has none.)
#include <stddef.h>
#include "../rt64.h"

static void utf8_to_16(uint16_t *out, size_t n, const char *s) {  // (BMP; n counts the final 0)
    for (const uint8_t *p = (const uint8_t *)s; *p && n > 1; n--) {
        uint32_t ch = *p++;
        int more = ch >= 0xE0 ? 2 : ch >= 0xC0 ? 1 : 0;
        if (more) ch &= more == 2 ? 0x0F : 0x1F;
        while (more-- && *p) ch = ch << 6 | (*p++ & 0x3F);
        *out++ = (uint16_t)ch;
    }
    *out = 0;
}

static const char *player_name(void) {
    const char *name = os_player_name();
    return name ? name : "Koï";
}

// nn::swkbd::ShowKeyboard(nn::swkbd::String *out, const nn::swkbd::ShowKeyboardArg &arg) -> nn::Result
// String = {void *ptr; size_t bufSize}; the answer is UTF-16, or UTF-8 when the byte at +0x3bd is set.
// ShowKeyboardArg (as LAS probed it, same SDK generation): +0x3ac text max length, +0x3c0 / +0x3c4 initial text
// offset / length (UTF-16) in the work buffer at +0x4d0.
HLE_FUNC("_ZN2nn5swkbd12ShowKeyboardEPNS0_6StringERKNS0_15ShowKeyboardArgE", swkbd_show) {
    uint64_t out = c->x[0], arg = c->x[1];
    uint64_t ptr = LD64(out), size = LD64(out + 8);
    int max_len = (int32_t)LD32(arg + 0x3ac);
    uint32_t off = LD32(arg + 0x3c0), n = LD32(arg + 0x3c4);
    uint64_t wb = LD64(arg + 0x4d0);
    char initial[256] = "";
    size_t k = 0;
    for (uint32_t i = 0; wb && i < n && i < 64; i++) {  // UTF-16 -> UTF-8 (BMP)
        uint32_t ch = LD16(wb + off + 2 * i);
        if (!ch) break;
        if (ch < 0x80) initial[k++] = (char)ch;
        else if (ch < 0x800) { initial[k++] = (char)(0xC0 | ch >> 6); initial[k++] = (char)(0x80 | (ch & 0x3F)); }
        else { initial[k++] = (char)(0xE0 | ch >> 12); initial[k++] = (char)(0x80 | ((ch >> 6) & 0x3F)); initial[k++] = (char)(0x80 | (ch & 0x3F)); }
    }
    initial[k] = 0;
    const char *text = ENV("NX_SWKBD_TEXT");
    if (!text || !*text) text = *initial ? initial : player_name();
    LOG("[swkbd] text entry (max %d, initial \"%s\", UTF-%d): \"%s\"\n", max_len, initial, LD8(arg + 0x3bd) ? 8 : 16, text);
    if (ptr && size) {
        memset(G2H(ptr), 0, size);
        if (LD8(arg + 0x3bd)) snprintf((char *)G2H(ptr), size, "%s", text);
        else {
            size_t room = size / 2;
            if (max_len > 0 && room > (size_t)max_len + 1) room = (size_t)max_len + 1;  // the player's name may be longer than asked
            utf8_to_16((uint16_t *)G2H(ptr), room, text);
        }
    }
    c->x[0] = 0;
}

// The inline keyboard (an applet drawing into a picture of the game's: GRID Autosport names the driver with it): it
// accepts at once the text it is given, then closes.
#define INLINE(len_name, args, fn) HLE_FUNC("_ZN2nn5swkbd14InlineKeyboard" len_name args, fn)
static struct { uint64_t ready, changed, decided, finished, text; bool started; int step; } ikb;
static void ikb_call(Cpu *c, uint64_t cb, uint64_t arg) {
    if (!cb) return;
    uint64_t lr = c->x[30];
    c->x[0] = arg;
    guest_call(c, cb);
    c->x[30] = lr;
}
INLINE("10Initialize", "EPv", ikb_init) { ikb.started = true; ikb.step = 0; if (!ikb.text) ikb.text = H2G(hle_alloc(0x400)); c->x[0] = 0; }
INLINE("8Finalize", "Ev", ikb_final) { memset(&ikb, 0, offsetof(__typeof__(ikb), text)); ikb.step = 0; c->x[0] = 0; }
INLINE("29SetFinishedInitializeCallback", "EPFvvE", ikb_ready) { ikb.ready = c->x[1]; }
INLINE("24SetChangedStringCallback", "EPFvPKNS0_16ChangedStringArgEE", ikb_changed) { ikb.changed = c->x[1]; }
INLINE("23SetDecidedEnterCallback", "EPFvPKNS0_15DecidedEnterArgEE", ikb_decided) { ikb.decided = c->x[1]; }
INLINE("27SetFinishedKeyboardCallback", "EPFvvE", ikb_finished) { ikb.finished = c->x[1]; }
INLINE("12SetInputText", "ERKNS0_9InputTextE", ikb_text) { memcpy(G2H(ikb.text), G2H(c->x[1]), 0x3f0); }  // (UTF-16, length at +0x3ec)
INLINE("12SetCursorPos", "Ei", ikb_cursor) { (void)c; }
INLINE("11SetUtf8Mode", "Eb", ikb_utf8) { (void)c; }
INLINE("22SetMovedCursorCallback", "EPFvPKNS0_14MovedCursorArgEE", ikb_moved) { (void)c; }
INLINE("24SetDecidedCancelCallback", "EPFvvE", ikb_cancel) { (void)c; }
INLINE("12GetMaxHeight", "Ev", ikb_height) { c->x[0] = 0; }
INLINE("6Appear", "ERKNS0_9AppearArgE", ikb_appear) { LOG("[swkbd] inline keyboard: the given text accepted\n"); ikb.step = 150; }
INLINE("9Disappear", "Ev", ikb_disappear) { (void)c; }
INLINE("25GetImageMemoryRequirement", "EPmS2_", ikb_image_size) { ST64(c->x[1], 0x400000); ST64(c->x[2], 0x1000); }
INLINE("8GetImage", "EPvm", ikb_image) { c->x[0] = 0; }
INLINE("4Calc", "Ev", ikb_calc) {  // -> its state: 2 appears, 3 shown, 4 disappears, 1 ready
    if (ikb.started) { ikb.started = false; ikb_call(c, ikb.ready, 0); }
    int step = ikb.step;
    if (step) ikb.step--;
    if (step == 100) {
        if (!LD16(ikb.text)) {  // (nothing given: a name of ours, or NX_SWKBD_TEXT's; told as typed - text, length at +0x3f8)
            const char *t = ENV("NX_SWKBD_TEXT");
            uint32_t n = 0;
            ikb_call(c, ikb.changed, ikb.text);
            uint16_t *out = (uint16_t *)G2H(ikb.text);
            utf8_to_16(out, 17, t && *t ? t : player_name());
            while (out[n]) n++;
            ST32(ikb.text + 0x3ec, n);
            ST32(ikb.text + 0x3f8, n);
            ikb_call(c, ikb.changed, ikb.text);
        }
    } else if (step == 60) {
        ikb_call(c, ikb.decided, ikb.text);
    } else if (step == 1) {
        ikb_call(c, ikb.finished, 0);
    }
    c->x[0] = step > 140 ? 2 : step > 60 ? 3 : step > 1 ? 4 : 1;
}
HLE_FUNC("_ZNK2nn5swkbd14InlineKeyboard13GetWindowSizeEPiS2_", ikb_window) { ST32(c->x[1], 1280); ST32(c->x[2], 720); }
