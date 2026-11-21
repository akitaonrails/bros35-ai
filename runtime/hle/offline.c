// Super Mario Bros. 35's online-side SDK calls, answered on the PC. Nintendo's servers for the game closed on
// 2021-03-31; these let the game start without them. Each returns what a console without the service would, or
// success where the game only needs the call to work.
#include "hle.h"
#include "net/localnex.h"
#include "net/nextendo.h"
#include "net/tls.h"

// nn::ngc::ProfanityFilter: Initialize mounts the console's word list (system data), which a PC doesn't have, and
// the SDK aborts when that fails. The game checks other players' names with it (online play only): with nothing
// to load, Initialize succeeds and the filter stays empty.
HLE_FUNC("_ZN2nn3ngc15ProfanityFilter10InitializeEPvmb", ngc_initialize) {
    LOG("[offline] ProfanityFilter::Initialize: no word list on a PC (empty filter)\n");
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn3ngc15ProfanityFilter11SetMaskModeENS1_8MaskModeE", ngc_set_mask_mode) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn3ngc15ProfanityFilter8FinalizeEv", ngc_finalize) { c->x[0] = 0; }

// nn::nifm (network connection). Online play goes through Nextendo Network (runtime/net/nextendo.h): signed in to it,
// the game has a network; signed out, none - a console without internet (the nifm service isn't there: its SDK client
// would follow a null object). Without a network the request is never accepted, and HandleNetworkRequestErrorResult,
// which on a console shows the system's connection error, returns the "not available" result for the game to handle;
// a notice says where to sign in.
#define NIFM_RESULT_NOT_AVAILABLE (110u | (3400u << 9))  // (nifm module 110: 2110-3400, "not connected")
static bool net_online(void) { return local_match_active() || custom_server_active() || (tls_available() && nextendo_signed_in()); }
HLE_FUNC("_ZN2nn4nifm10InitializeEv", nifm_initialize) {
    if (net_online()) LOG("[net] network: online through Nextendo Network\n");
    else LOG("[offline] nifm: no network for the game (not signed in to Nextendo Network)\n");
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn4nifm18IsNetworkAvailableEv", nifm_available) { c->x[0] = net_online(); }
HLE_FUNC("_ZN2nn4nifm20SubmitNetworkRequestEv", nifm_submit) {
    (void)c;
    LOG("[net] network request: %s\n", net_online() ? "accepted (Nextendo Network)" : "no network (not signed in to Nextendo Network)");
}
HLE_FUNC("_ZN2nn4nifm22IsNetworkRequestOnHoldEv", nifm_on_hold) { c->x[0] = 0; }
// (the account service's own check before it fetches the identity token: nn::account::detail::
// CheckInternetAvailability -> "internet request denied" 2124-0059 when no request of this program's is accepted)
HLE_FUNC("_ZN2nn4nifm11GetClientIdEv", nifm_client_id) { c->x[0] = 1; }
HLE_FUNC("_ZN2nn4nifm28IsAnyInternetRequestAcceptedENS0_8ClientIdE", nifm_any_accepted) { c->x[0] = net_online(); }
// (what a game calls to have the console show its connection error: the player asked for something online)
HLE_FUNC("_ZN2nn4nifm31HandleNetworkRequestErrorResultEv", nifm_handle_error) {
    bool on = net_online();
    if (!on) {
        extern void menu_notice(const char *text, double seconds);
        menu_notice(tls_available() ? "Online play: sign in to Nextendo Network in the menu (F1) > Gameplay > Online."
                                    : "Online play isn't in this build.", 8);
    }
    c->x[0] = on ? 0 : NIFM_RESULT_NOT_AVAILABLE;
}
// ProxySetting: no proxy (its first field, "enabled", false; the rest is ignored then)
HLE_FUNC("_ZN2nn4nifm22GetCurrentProxySettingEPNS0_12ProxySettingE", nifm_proxy) {
    if (!net_online()) { c->x[0] = NIFM_RESULT_NOT_AVAILABLE; return; }
    if (c->x[0]) ST8(c->x[0], 0);
    c->x[0] = 0;
}
// this PC's address on the way to Nextendo's servers (the game reports it for peer-to-peer setups)
HLE_FUNC("_ZN2nn4nifm26GetCurrentPrimaryIpAddressEP7in_addr", nifm_ip) {
    uint32_t ip = net_online() ? net_local_ipv4() : 0;
    if (c->x[0]) ST32(c->x[0], ip);
    c->x[0] = ip ? 0 : NIFM_RESULT_NOT_AVAILABLE;
}

// nn::err: the console's error screen (a system applet, which a PC doesn't have: the game would wait for it forever).
// The error goes to the log and on screen as a notice with the console's code (2xxx-yyyy), and the game carries on
// as after the player closed the screen.
static void show_error_code(const char *what, unsigned module, unsigned desc, const char *msg) {
    char t[400];
    snprintf(t, sizeof t, "Online error %04u-%04u%s%s", 2000 + module, desc, msg && *msg ? ": " : "", msg ? msg : "");
    LOG("[net] the game shows an error (%s): %s\n", what, t);
    extern void menu_notice(const char *text, double seconds);
    menu_notice(t, 10);
}
HLE_FUNC("_ZN2nn3err9ShowErrorENS_6ResultE", err_show_result) {
    uint32_t r = (uint32_t)c->x[0];
    show_error_code("result", r & 0x1FF, (r >> 9) & 0x1FFF, NULL);
}
HLE_FUNC("_ZN2nn3err9ShowErrorENS0_9ErrorCodeE", err_show_code) {  // ErrorCode {u32 category, u32 number} by value
    show_error_code("code", (unsigned)(c->x[0] & 0xFFFFFFFF) % 1000, (unsigned)(c->x[0] >> 32), NULL);
}
// ApplicationErrorArg: the game's own message (header 8 bytes, u32 number at 8, language at 0xC, text at 0x14)
HLE_FUNC("_ZN2nn3err20ShowApplicationErrorERKNS0_19ApplicationErrorArgE", err_show_app) {
    char msg[200] = "";
    uint32_t num = 0;
    if (c->x[0]) {
        num = LD32(c->x[0] + 8);
        const char *m = (const char *)(uintptr_t)(c->x[0] + 0x14);
        size_t k = 0;
        while (k + 1 < sizeof msg && m[k] && m[k] != '\n') msg[k] = m[k], k++;
        msg[k] = 0;
    }
    char t[300];
    snprintf(t, sizeof t, "Online error 2-%04u%s%s", num, msg[0] ? ": " : "", msg);
    LOG("[net] the game shows its own error: %s\n", t);
    extern void menu_notice(const char *text, double seconds);
    menu_notice(t, 10);
}

// nn::irsensor (the right Joy-Con's IR camera): the SDK maps the irs service's shared memory, which this runtime
// doesn't have, and aborts. A PC has no IR camera: every camera is "unconnected" (IrCameraStatus 2, as for a
// controller without one), the processors start and stop without effect, and their state queries return no samples.
// (The default-config and MakeRect helpers are plain code: left to the game.)
HLE_FUNC("_ZN2nn8irsensor17GetIrCameraHandleERKj", irs_get_handle) {
    uint32_t npad = LD32(c->x[0]);
    c->x[0] = npad & 0xFF;  // IrCameraHandle {player number, device type 0, reserved}
}
HLE_FUNC("_ZN2nn8irsensor10InitializeERKNS0_14IrCameraHandleE", irs_initialize) {
    static int once;
    if (!once++) LOG("[offline] irsensor: no IR camera on a PC (cameras unconnected)\n");
}
HLE_FUNC("_ZN2nn8irsensor8FinalizeERKNS0_14IrCameraHandleE", irs_finalize) { (void)c; }
HLE_FUNC("_ZN2nn8irsensor17GetIrCameraStatusERKNS0_14IrCameraHandleE", irs_status) { c->x[0] = 2; }  // Unconnected
HLE_FUNC("_ZN2nn8irsensor18StopImageProcessorERKNS0_14IrCameraHandleE", irs_stop) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn8irsensor15RunHandAnalysisERKNS0_14IrCameraHandleERKNS0_18HandAnalysisConfigE", irs_run_hand) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn8irsensor18RunMomentProcessorERKNS0_14IrCameraHandleERKNS0_21MomentProcessorConfigE", irs_run_moment) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn8irsensor22RunClusteringProcessorERKNS0_14IrCameraHandleERKNS0_25ClusteringProcessorConfigE", irs_run_cluster) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn8irsensor25RunImageTransferProcessorERKNS0_14IrCameraHandleERKNS0_28ImageTransferProcessorConfigEPvm", irs_run_image) { c->x[0] = 0; }
HLE_FUNC("_ZN2nn8irsensor25RunImageTransferProcessorERKNS0_14IrCameraHandleERKNS0_30ImageTransferProcessorExConfigEPvm", irs_run_image_ex) { c->x[0] = 0; }
// Get...States(out states, int *count, max, ...): no samples
static void irs_no_samples(Cpu *c) {
    if (c->x[1]) ST32(c->x[1], 0);
    c->x[0] = 0;
}
HLE_FUNC("_ZN2nn8irsensor24GetMomentProcessorStatesEPNS0_20MomentProcessorStateEPiiRKNS0_14IrCameraHandleE", irs_moment_states) { irs_no_samples(c); }
HLE_FUNC("_ZN2nn8irsensor28GetClusteringProcessorStatesEPNS0_24ClusteringProcessorStateEPiiRKNS0_14IrCameraHandleE", irs_cluster_states) { irs_no_samples(c); }
HLE_FUNC("_ZN2nn8irsensor25GetHandAnalysisImageStateEPNS0_22HandAnalysisImageStateEPiilRKNS0_14IrCameraHandleE", irs_hand_image) { irs_no_samples(c); }
HLE_FUNC("_ZN2nn8irsensor30GetHandAnalysisSilhouetteStateEPNS0_27HandAnalysisSilhouetteStateEPiilRKNS0_14IrCameraHandleE", irs_hand_silhouette) { irs_no_samples(c); }
// GetImageTransferProcessorState(out state, buffer, size, handle): an empty frame
HLE_FUNC("_ZN2nn8irsensor30GetImageTransferProcessorStateEPNS0_27ImageTransferProcessorStateEPvmRKNS0_14IrCameraHandleE", irs_image_state) {
    if (c->x[0]) memset((void *)(uintptr_t)c->x[0], 0, 16);
    if (c->x[1] && c->x[2]) memset((void *)(uintptr_t)c->x[1], 0, c->x[2]);
    c->x[0] = 0;
}
