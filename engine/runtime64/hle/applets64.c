// The library applets a game can call up (web pages, error dialogs, the eShop, the user selector). On the Switch
// each launches a system applet over the game; none of those exist here, so the calls answer at once as if the
// user had backed out (web, shop), dismissed it (error), or picked the one local user (user selector).
// Without them the game waits forever in nn::applet::CreateLibraryApplet (Smash: the manual / help pages).
#include "../rt64.h"

extern const uint8_t g_user_id[16];  // services/misc64.c

// WebPageReturnValue / OfflineHtmlPageReturnValue: {u64 exit reason; char last url[0x1000]; u64 last url size}.
// Exit reason 1: the back button.
static void web_closed(Cpu *c, const char *what) {
    uint64_t ret = c->x[0];
    LOG("[applet] %s: closed at once\n", what);
    if (ret) {
        ST64(ret, 1);
        ST8(ret + 8, 0);
        ST64(ret + 0x1008, 0);
    }
    c->x[0] = 0;
}

HLE_FUNC("_ZN2nn3web19ShowOfflineHtmlPageEPNS0_26OfflineHtmlPageReturnValueERKNS0_22ShowOfflineHtmlPageArgE", web_offline) {
    web_closed(c, "offline html page");
}
HLE_FUNC("_ZN2nn3web11ShowWebPageEPNS0_18WebPageReturnValueERKNS0_14ShowWebPageArgE", web_page) {
    web_closed(c, "web page");
}
HLE_FUNC("_ZN2nn3web16ShowYouTubeVideoEPNS0_18WebPageReturnValueERKNS0_19ShowYouTubeVideoArgE", web_youtube) {
    web_closed(c, "YouTube video");
}
HLE_FUNC("_ZN2nn3web13ShowLobbyPageEPNS0_20LobbyPageReturnValueERKNS0_16ShowLobbyPageArgE", web_lobby) {
    if (c->x[0]) ST64(c->x[0], 1);  // (exit reason first, as the others)
    LOG("[applet] lobby page: closed at once\n");
    c->x[0] = 0;
}

HLE_FUNC("_ZN2nn3err9ShowErrorENS_6ResultE", err_result) {
    LOG("[applet] error dialog: result %#x\n", (uint32_t)c->x[0]);
}
HLE_FUNC("_ZN2nn3err9ShowErrorENS0_9ErrorCodeE", err_code) {
    LOG("[applet] error dialog: error code %u-%04u\n", (uint32_t)c->x[0], (uint32_t)(c->x[0] >> 32));
}

HLE_FUNC("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdE", ec_aoc) { LOG("[applet] eShop: skipped\n"); }
HLE_FUNC("_ZN2nn2ec24ShowShopAddOnContentListENS_13ApplicationIdERKNS_7account10UserHandleE", ec_aoc2) {
    LOG("[applet] eShop: skipped\n");
}
HLE_FUNC("_ZN2nn2ec22ShowShopProductDetailsENS0_5NsUidERKNS_7account10UserHandleE", ec_details) {
    LOG("[applet] eShop: skipped\n");
}
HLE_FUNC("_ZN2nn2ec19ShowShopProductListEPKNS0_5NsUidEiPKcRKNS_7account10UserHandleE", ec_list) {
    LOG("[applet] eShop: skipped\n");
}

HLE_FUNC("_ZN2nn7friends18ShowUserDetailInfoERKNS_7account3UidERKNS1_23NetworkServiceAccountIdERKNS0_15InAppScreenNameESA_",
         friends_detail) {
    LOG("[applet] friend detail: skipped\n");
}

// ShowUserSelector(Uid *out, const UserSelectionSettings &) -> nn::Result: the one local user
HLE_FUNC("_ZN2nn7account16ShowUserSelectorEPNS0_3UidERKNS0_21UserSelectionSettingsE", account_selector) {
    if (c->x[0]) memcpy(G2H(c->x[0]), g_user_id, 16);
    c->x[0] = 0;
}
