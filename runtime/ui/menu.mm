// In-game overlay menu built with Dear ImGui (drawn by the Vulkan renderer; input fed from SDL events).
//
// Threads: SDL events arrive on the main thread and are queued; the menu is laid out and drawn on the
// render thread inside backend_present, after the game image, into the same drawable.
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <atomic>
#include <string>
#include <vector>

#include "imgui.h"
#include "option_rows.h"
#include "theme.h"
#include "imgui_internal.h"  // (NavCursorVisible)
#include "osk.h"
#include "imgui_impl_vulkan.h"
extern "C" bool vk_imgui_backend_init(void);  // runtime/nvn/vulkan/imgui_glue.cpp

extern "C" {
#include "../hle.h"
#include "../settings.h"
#include "../nvn/dlss.h"
#include "../nvn/fsr.h"
#include "../hle/wiimote.h"
#include "menu.h"
void input_reset(void);
void controls_bindings_draw(float scale);  // controls_ui.mm
#include "../input_bind.h"
#include "../paths.h"
#include "../mods.h"
#include "../hle/atmocheats.h"
#include "../discord.h"
}

// ------------------------------------------------------------------ state shared with the main thread
static std::atomic<bool> g_open{false};
static std::atomic<bool> g_text_busy{false};  // a text field / the on-screen keyboard has the keys (render thread: ui_text_busy)
static std::atomic<bool> g_want_fullscreen_apply{false};
static std::atomic<int> g_session_fullscreen{-1};
static bool window_fullscreen(void) {
    int fs = g_session_fullscreen.load();
    return fs < 0 ? g_settings.fullscreen : fs != 0;
}

struct QEvent {
    enum { KEY, ANALOG, MOUSE_POS, MOUSE_BUTTON, WHEEL, TEXT } kind;
    ImGuiKey key;
    bool down;
    float value, x, y;
    int button;
    char text[32];
};
static pthread_mutex_t q_lock = PTHREAD_MUTEX_INITIALIZER;
static std::vector<QEvent> q_events;
static float g_pixel_density = 1;

static void push(const QEvent &e) {
    pthread_mutex_lock(&q_lock);
    q_events.push_back(e);
    pthread_mutex_unlock(&q_lock);
}

static void set_open(bool open);
extern "C" void menu_test_open(void) {
    set_open(true);
    if (getenv("LARECOMP_MENU_TAB")) { extern int g_tab_request_ext; g_tab_request_ext = atoi(getenv("LARECOMP_MENU_TAB")); }
}

void menu_tabs_focus(bool first_tab);
static void set_open(bool open) {
    if (open == g_open.load()) return;
    g_open.store(open);
    input_reset();  // nothing held while the menu had focus leaks into the game
    bind_capture_cancel();
    if (open) {
        static bool opened;  // the controller's cursor: the first tab (Gameplay) the first time this session, later the
        menu_tabs_focus(!opened);  // selected one
        opened = true;
    }
    else { settings_save(); osk_cancel(); g_text_busy = false; }
}

static ImGuiKey key_from_scancode(SDL_Scancode sc) {
    switch (sc) {
    case SDL_SCANCODE_UP: return ImGuiKey_UpArrow;
    case SDL_SCANCODE_DOWN: return ImGuiKey_DownArrow;
    case SDL_SCANCODE_LEFT: return ImGuiKey_LeftArrow;
    case SDL_SCANCODE_RIGHT: return ImGuiKey_RightArrow;
    case SDL_SCANCODE_RETURN: return ImGuiKey_Enter;
    case SDL_SCANCODE_KP_ENTER: return ImGuiKey_KeypadEnter;
    case SDL_SCANCODE_SPACE: return ImGuiKey_Space;
    case SDL_SCANCODE_TAB: return ImGuiKey_Tab;
    case SDL_SCANCODE_BACKSPACE: return ImGuiKey_Backspace;
    case SDL_SCANCODE_DELETE: return ImGuiKey_Delete;
    case SDL_SCANCODE_HOME: return ImGuiKey_Home;
    case SDL_SCANCODE_END: return ImGuiKey_End;
    case SDL_SCANCODE_PAGEUP: return ImGuiKey_PageUp;
    case SDL_SCANCODE_PAGEDOWN: return ImGuiKey_PageDown;
    case SDL_SCANCODE_LSHIFT: return ImGuiKey_LeftShift;
    case SDL_SCANCODE_RSHIFT: return ImGuiKey_RightShift;
    case SDL_SCANCODE_LCTRL: return ImGuiKey_LeftCtrl;
    case SDL_SCANCODE_RCTRL: return ImGuiKey_RightCtrl;
    case SDL_SCANCODE_LGUI: return ImGuiKey_LeftSuper;
    case SDL_SCANCODE_RGUI: return ImGuiKey_RightSuper;
    case SDL_SCANCODE_A: return ImGuiKey_A;
    case SDL_SCANCODE_C: return ImGuiKey_C;
    case SDL_SCANCODE_V: return ImGuiKey_V;
    case SDL_SCANCODE_X: return ImGuiKey_X;
    case SDL_SCANCODE_Z: return ImGuiKey_Z;
    case SDL_SCANCODE_Q: return ImGuiKey_Q;  // previous tab
    case SDL_SCANCODE_E: return ImGuiKey_E;  // next tab
    default: return ImGuiKey_None;
    }
}

// A confirms, B goes back: the face buttons as the Face buttons setting has them (bind_face_label; by default the
// controller's own labels - bottom / right on an Xbox or PlayStation controller, right / bottom on a Switch one).
// Y isn't ImGui's GamepadFaceLeft: that's ImGui's window-switching key (NavGamepadMenu), which it reads whoever owns
// it - a press armed its menu-layer toggle, and the next keyboard key then failed an assert in NavUpdateWindowing
// (IsKeyDown(ImGuiKey_None)): Y in the menu and then a key on the keyboard ended the game. R3, which ImGui's navigation
// doesn't use, stands for it (the Mods tab reads it).
static ImGuiKey key_from_pad(SDL_JoystickID which, Uint8 b) {
    switch (bind_face_label(which, b)) {
    case BIND_A: return ImGuiKey_GamepadFaceDown;   // activate
    case BIND_B: return ImGuiKey_GamepadFaceRight;  // cancel / back
    case BIND_X: return ImGuiKey_GamepadFaceUp;
    case BIND_Y: return ImGuiKey_GamepadR3;
    default: break;
    }
    switch (b) {
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return ImGuiKey_GamepadDpadUp;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return ImGuiKey_GamepadDpadDown;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return ImGuiKey_GamepadDpadLeft;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return ImGuiKey_GamepadDpadRight;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return ImGuiKey_GamepadL1;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return ImGuiKey_GamepadR1;
    case SDL_GAMEPAD_BUTTON_START: return ImGuiKey_GamepadStart;
    case SDL_GAMEPAD_BUTTON_BACK: return ImGuiKey_GamepadBack;
    default: return ImGuiKey_None;
    }
}

// ---- software keyboard (runtime/hle/swkbd.c: the game's name entry etc.) --------------------------------------
// The game thread waits in menu_keyboard_run (re-presenting the last frame); this dialog takes the text: typed
// directly when the player last used a keyboard, an on-screen keyboard (d-pad + A, B deletes, Start / + OK) when
// they last used a controller.
static std::atomic<int> g_kbd{0};  // 1 open, 2 confirmed, 3 cancelled
static std::atomic<bool> g_last_pad{false};
static char g_kbd_text[96];
static int g_kbd_max = 8;
static bool capturing() { return g_open.load() || g_kbd.load() == 1; }
// The game gets no input while this is true (runtime/hle/input.c): menu or name entry up.
extern "C" bool menu_input_captured(void) { return capturing(); }

// The keyboard's menu keys (Controls: Menus: accept / back - Space and Left Alt by default) in ImGui's terms, here and
// on the start screen (launcher.mm): accept as Space (activates), back as Escape. A modifier as back (Left Alt) acts as
// it's let go by itself, so Alt+Tab / Alt+Enter aren't also back (and ImGui never sees it: Alt alone would move its
// cursor to a window's menu layer). True: the event is taken - emit got what it means.
bool menu_key_event(const SDL_Event *e, void (*emit)(ImGuiKey key, bool down, void *ctx), void *ctx) {
    static bool back_pending;
    if (e->type == SDL_EVENT_MOUSE_BUTTON_DOWN) back_pending = false;
    if (e->type != SDL_EVENT_KEY_DOWN && e->type != SDL_EVENT_KEY_UP) return false;
    int sc = e->key.scancode, acc = g_bind_key[BIND_MENU_ACCEPT], back = g_bind_key[BIND_MENU_BACK];
    bool down = e->type == SDL_EVENT_KEY_DOWN;
    if (down && !e->key.repeat && sc != back) back_pending = false;
    if (back > 0 && sc == back) {
        if (sc >= SDL_SCANCODE_LCTRL && sc <= SDL_SCANCODE_RGUI) {
            if (down && !e->key.repeat) back_pending = true;
            else if (!down && back_pending) back_pending = false, emit(ImGuiKey_Escape, true, ctx), emit(ImGuiKey_Escape, false, ctx);
            return true;
        }
        if (sc == SDL_SCANCODE_ESCAPE) return false;  // (Escape itself: as it is)
        emit(ImGuiKey_Escape, down, ctx);
        return true;
    }
    if (acc > 0 && sc == acc && sc != SDL_SCANCODE_SPACE) {
        emit(ImGuiKey_Space, down, ctx);
        return true;
    }
    return false;
}
static void overlay_key(ImGuiKey k, bool down, void *) {
    QEvent q = {};
    q.kind = QEvent::KEY, q.key = k, q.down = down;
    push(q);
}

bool menu_handle_event(const SDL_Event *e) {
    static bool back_down, start_down, ls_down, rs_down, z_down;
    if (g_open.load() && bind_capture_event(e)) return true;  // Controls tab waiting for a new binding: it takes the press
    if (e->type == SDL_EVENT_KEY_DOWN) g_last_pad = false;
    if (e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN) g_last_pad = true;
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_KEY_DOWN && !e->key.repeat) {  // Enter confirms, Esc cancels
        if (e->key.scancode == SDL_SCANCODE_RETURN || e->key.scancode == SDL_SCANCODE_KP_ENTER) { g_kbd = 2; return true; }
        if (e->key.scancode == SDL_SCANCODE_ESCAPE) { g_kbd = 3; return true; }
    }
    if (g_kbd.load() == 1 && e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN && e->gbutton.button == SDL_GAMEPAD_BUTTON_START) {
        g_kbd = 2;
        return true;
    }
    // typing (a text field, the on-screen keyboard, the name entry): keys are text, not menu shortcuts
    bool typing = g_kbd.load() == 1 || (g_open.load() && g_text_busy.load());
    if (g_open.load() && !typing && menu_key_event(e, overlay_key, NULL)) return true;  // (the menu keys as bound)
    switch (e->type) {
    case SDL_EVENT_KEY_DOWN:
        // F1 only: Esc is the game's pause menu, as in a PC shooter (runtime/hle/bindings.c; it also closes this menu,
        // below)
        if (!e->key.repeat && e->key.scancode == SDL_SCANCODE_F1) {
            if (!typing) {
                LOG("[menu] %s by key %s\n", g_open.load() ? "closed" : "opened", SDL_GetScancodeName(e->key.scancode));
                set_open(!g_open.load());  // (Esc with the menu open goes to ImGui below: it cancels a field)
            }
            return true;
        }
        if (!e->key.repeat && (e->key.scancode == SDL_SCANCODE_F11 ||
                               (e->key.scancode == SDL_SCANCODE_RETURN && (e->key.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI))) ||
                               (e->key.scancode == SDL_SCANCODE_F && (e->key.mod & SDL_KMOD_GUI) && (e->key.mod & SDL_KMOD_CTRL)))) {
            g_settings.fullscreen = !window_fullscreen();
            g_session_fullscreen = -1;
            g_want_fullscreen_apply.store(true);
            settings_save();
            return true;
        }
        /* fallthrough */
    case SDL_EVENT_KEY_UP: {
        if (!capturing()) return false;
        bool down = e->type == SDL_EVENT_KEY_DOWN;
        if (down && e->key.scancode == SDL_SCANCODE_ESCAPE) {  // Esc: back out of popups, else close
            QEvent q = {};
            q.kind = QEvent::KEY; q.key = ImGuiKey_Escape; q.down = true; push(q);
            q.down = false; push(q);
            return true;
        }
        ImGuiKey k = key_from_scancode(e->key.scancode);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        // (and the modifier: ImGui's io.KeyCtrl / KeyShift come from these, not from the keys - the Mods tab's
        // Ctrl+Up / Down, shift-selecting in a text field)
        ImGuiKey mod = k == ImGuiKey_LeftCtrl || k == ImGuiKey_RightCtrl ? ImGuiMod_Ctrl
                     : k == ImGuiKey_LeftShift || k == ImGuiKey_RightShift ? ImGuiMod_Shift : ImGuiKey_None;
        if (mod != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = mod; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_TEXT_INPUT:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::TEXT; strlcpy(q.text, e->text.text, sizeof q.text); push(q); }
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        bool down = e->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_BACK) back_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_START) start_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_LEFT_STICK) ls_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_STICK) rs_down = down;
        if (e->gbutton.button == SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER) z_down = down;
        // (Steam keeps the Guide button for its own overlay: both stick presses together are the chord players try; a
        // GameCube controller has neither those nor Back: Start + Z with the GameCube layout on)
        bool chord = (back_down && start_down) || (ls_down && rs_down) || (bind_gamecube_active() && start_down && z_down);
        if (down && !typing && (chord || e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE)) {
            LOG("[menu] %s by controller %s\n", g_open.load() ? "closed" : "opened",
                e->gbutton.button == SDL_GAMEPAD_BUTTON_GUIDE ? "Guide" : ls_down && rs_down ? "L3+R3" :
                back_down && start_down ? "Minus+Plus" : "Start+Z");
            set_open(!g_open.load());
            return true;
        }
        if (!capturing()) return false;
        ImGuiKey k = key_from_pad(e->gbutton.which, e->gbutton.button);
        if (k != ImGuiKey_None) { QEvent q = {}; q.kind = QEvent::KEY; q.key = k; q.down = down; push(q); }
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        if (!capturing()) return false;
        float v = e->gaxis.value / 32767.0f;
        QEvent q = {};
        q.kind = QEvent::ANALOG;
        switch (e->gaxis.axis) {
        case SDL_GAMEPAD_AXIS_LEFTX:
            q.key = ImGuiKey_GamepadLStickLeft; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickRight; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFTY:
            q.key = ImGuiKey_GamepadLStickUp; q.value = v < -0.3f ? -v : 0; push(q);
            q.key = ImGuiKey_GamepadLStickDown; q.value = v > 0.3f ? v : 0; push(q);
            break;
        case SDL_GAMEPAD_AXIS_LEFT_TRIGGER: q.key = ImGuiKey_GamepadL2; q.value = v; push(q); break;
        case SDL_GAMEPAD_AXIS_RIGHT_TRIGGER: q.key = ImGuiKey_GamepadR2; q.value = v; push(q); break;
        default: break;
        }
        return true;
    }
    case SDL_EVENT_MOUSE_MOTION:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::MOUSE_POS; q.x = e->motion.x * g_pixel_density; q.y = e->motion.y * g_pixel_density; push(q); }
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP:
        if (!capturing()) return false;
        {
            QEvent q = {};
            q.kind = QEvent::MOUSE_BUTTON;
            q.button = e->button.button == SDL_BUTTON_LEFT ? 0 : e->button.button == SDL_BUTTON_RIGHT ? 1 : 2;
            q.down = e->type == SDL_EVENT_MOUSE_BUTTON_DOWN;
            push(q);
        }
        return true;
    case SDL_EVENT_MOUSE_WHEEL:
        if (!capturing()) return false;
        { QEvent q = {}; q.kind = QEvent::WHEEL; q.x = e->wheel.x; q.y = e->wheel.y; push(q); }
        return true;
    default:
        return false;
    }
}

void menu_apply_window_requests(void *win) {
    SDL_Window *w = (SDL_Window *)win;
    g_pixel_density = SDL_GetWindowPixelDensity(w);
    static bool text_input;
    bool want_text = capturing();
    if (want_text != text_input) {
        if (want_text) SDL_StartTextInput(w);
        else SDL_StopTextInput(w);
        text_input = want_text;
    }
    static bool first = true;
    if (first || g_want_fullscreen_apply.exchange(false)) {
        if (first) {
            const char *mode = getenv("RECOMPLAUNCHER_MODE");
            if (mode && !strcmp(mode, "bigpicture")) g_session_fullscreen = 1;
        }
        first = false;
        SDL_SetWindowFullscreen(w, window_fullscreen());
    }
}

// ------------------------------------------------------------------ render thread
static bool g_inited;
static ImGuiContext *g_ctx;  // ours: the start screen (back to it after a reboot) has its own context
static ImFont *g_font, *g_font_big;
static ImFont *g_menu_font, *g_menu_font_big;  // the menu window (Rubik, Press Start 2P); everything else keeps g_font
static int g_tab, g_tab_request = -2;  // (-2: no request; -1 is the Prelaunch tab)
static int g_focus_tab = -99;  // put the nav cursor on this tab next frame (-100: the selected one; -99: none)
static int g_focus_frames;

// The start screen's Settings opening: the controller's cursor starts on the first tab the first time in a session,
// later on the tab that's selected
void menu_tabs_focus(bool first_tab) { g_focus_tab = first_tab ? -1 : -100, g_focus_frames = 0; }
int g_tab_request_ext = -1;

static void style_init(void) {
    ImGuiStyle &s = ImGui::GetStyle();
    ImGui::StyleColorsDark();
    s.WindowRounding = 0; s.FrameRounding = 2; s.GrabRounding = 2; s.TabRounding = 0; s.ChildRounding = 0;
    s.WindowPadding = ImVec2(28, 24); s.FramePadding = ImVec2(14, 8); s.ItemSpacing = ImVec2(14, 12);
    s.WindowBorderSize = 0; s.ScrollbarSize = 18; s.ScrollbarRounding = 2;
    theme::apply(s);
    // the menu's palette (theme.h mp_*): ImGui's own widgets - the Controls page's sliders and check boxes, buttons,
    // fields - in brick red and gold; the window, the tabs and the option rows are drawn (menu_render, tabs_body,
    // option_rows.mm)
    ImVec4 *c = s.Colors;
    c[ImGuiCol_WindowBg] = theme::mp_bg;  // (the menu's own window: drawn, menu_render)
    c[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_PopupBg] = ImVec4(0.03f, 0.04f, 0.12f, 0.98f);
    c[ImGuiCol_Text] = theme::mp_text;
    c[ImGuiCol_TextDisabled] = ImVec4(0.55f, 0.58f, 0.72f, 1);
    c[ImGuiCol_FrameBg] = c[ImGuiCol_Button] = c[ImGuiCol_Header] = theme::mp_fill;
    c[ImGuiCol_FrameBgHovered] = c[ImGuiCol_ButtonHovered] = c[ImGuiCol_HeaderHovered] = theme::mp_fill_hot;
    c[ImGuiCol_FrameBgActive] = c[ImGuiCol_ButtonActive] = c[ImGuiCol_HeaderActive] = ImVec4(0.95f, 0.30f, 0.16f, 0.95f);
    c[ImGuiCol_CheckMark] = theme::mp_bright;
    c[ImGuiCol_SliderGrab] = theme::mp_line;
    c[ImGuiCol_SliderGrabActive] = theme::mp_bright;
    c[ImGuiCol_NavCursor] = theme::mp_bright;
    c[ImGuiCol_Separator] = ImVec4(theme::mp_line.x, theme::mp_line.y, theme::mp_line.z, 0.45f);
    c[ImGuiCol_Border] = ImVec4(theme::mp_line.x, theme::mp_line.y, theme::mp_line.z, 0.55f);
    c[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0.25f);
    c[ImGuiCol_ScrollbarGrab] = ImVec4(0.50f, 0.38f, 0.08f, 0.9f);
    c[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.78f, 0.58f, 0.10f, 1);
    c[ImGuiCol_ScrollbarGrabActive] = theme::mp_line;
    c[ImGuiCol_TableHeaderBg] = theme::mp_fill;
    // (tabs_body draws the tabs' shapes under ImGui's labels)
    c[ImGuiCol_Tab] = c[ImGuiCol_TabHovered] = c[ImGuiCol_TabSelected] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabDimmed] = c[ImGuiCol_TabDimmedSelected] = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TabSelectedOverline] = c[ImGuiCol_TabDimmedSelectedOverline] = ImVec4(0, 0, 0, 0);
}


static void init(void) {
    IMGUI_CHECKVERSION();
    g_ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    io.IniFilename = NULL;
    ImFontConfig cfg;
    cfg.OversampleH = 2;
    const char *paths[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                           "C:/Windows/Fonts/segoeui.ttf", "/system/fonts/Roboto-Regular.ttf",  // (Android)
                           "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
                           "/usr/share/fonts/TTF/DejaVuSans.ttf", "/usr/share/fonts/dejavu-sans-fonts/DejaVuSans.ttf"};
    for (const char *p : paths) {
        if (FILE *f = fopen(p, "rb")) fclose(f);  // a missing file is an assertion in ImGui, not a NULL return
        else continue;
        if (!g_font) g_font = io.Fonts->AddFontFromFileTTF(p, 34, &cfg);
        if (g_font && !g_font_big) { ImFontConfig b = cfg; b.FontNo = 0; g_font_big = io.Fonts->AddFontFromFileTTF(p, 56, &b); }
    }
    // the menu window itself, as on the start screen (both shipped, OFL): Rubik SemiBold for its rows, Press Start 2P
    // (the NES's pixel letters) for its titles, at its Settings window's sizes; the FPS counter, overlays and on-screen
    // keyboard keep the fonts above
    char rows[1024], titles[1024];
    if (const char *f = getenv("LARECOMP_MENU_FONT")) strlcpy(rows, f, sizeof rows);  // (test) another weight / face
    if (getenv("LARECOMP_MENU_FONT") || rt_resource("Rubik-SemiBold.ttf", "third_party/fonts/Rubik/Rubik-SemiBold.ttf", rows, sizeof rows)) {
        g_menu_font = io.Fonts->AddFontFromFileTTF(rows, 30, &cfg);
        if (rt_resource("PressStart2P-Regular.ttf", "third_party/fonts/PressStart2P/PressStart2P-Regular.ttf", titles, sizeof titles))
            g_menu_font_big = io.Fonts->AddFontFromFileTTF(titles, 40, &cfg);
        else g_menu_font_big = io.Fonts->AddFontFromFileTTF(rows, 54, &cfg);
    }
    if (!g_font) g_font = io.Fonts->AddFontDefault();
    if (!g_font_big) g_font_big = g_font;
    if (!g_menu_font || !g_menu_font_big) g_menu_font = g_font, g_menu_font_big = g_font_big;
    style_init();
    vk_imgui_backend_init();
    g_inited = true;
}

static void drain_events(ImGuiIO &io) {
    pthread_mutex_lock(&q_lock);
    std::vector<QEvent> ev;
    ev.swap(q_events);
    pthread_mutex_unlock(&q_lock);
    for (const QEvent &q : ev) {
        switch (q.kind) {
        case QEvent::KEY: io.AddKeyEvent(q.key, q.down); break;
        case QEvent::ANALOG: io.AddKeyAnalogEvent(q.key, q.value > 0.1f, q.value); break;
        case QEvent::MOUSE_POS: io.AddMousePosEvent(q.x, q.y); break;
        case QEvent::MOUSE_BUTTON: io.AddMouseButtonEvent(q.button, q.down); break;
        case QEvent::WHEEL: io.AddMouseWheelEvent(q.x, q.y); break;
        case QEvent::TEXT: io.AddInputCharactersUTF8(q.text); break;
        }
    }
}

// Section header in the big font.
static void header(const char *t) {
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(theme::heading, "%s", t);
    ImGui::PopFont();
    ImGui::Separator();
    ImGui::Spacing();
}

static void hint(const char *t) {
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("%s", t);
    ImGui::PopTextWrapPos();
}

// A row with a label on the left and a choice of options on the right (dpad left/right cycles).
// reserve: room kept free right of the combo (a button on the same line)
static bool choice(const char *label, int *value, const char *const *names, int n, float reserve = 0) {
    ImGui::PushID(label);
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted(label);
    ImGui::SameLine(ImGui::GetContentRegionAvail().x * 0.45f);
    bool changed = false;
    ImGui::SetNextItemWidth(reserve > 0 ? -reserve : -1);
    if (ImGui::BeginCombo("##c", names[*value])) {
        for (int i = 0; i < n; i++) {
            if (ImGui::Selectable(names[i], i == *value)) { *value = i; changed = true; }
            if (i == *value) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    if (ImGui::IsItemFocused() && !ImGui::IsPopupOpen("##c")) {
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_RightArrow)) {
            *value = (*value + 1) % n; changed = true;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) {
            *value = (*value + n - 1) % n; changed = true;
        }
    }
    ImGui::PopID();
    return changed;
}

extern "C" double output_scale_dynamic_factor(void);
extern "C" void vk_shader_record_counts(int *programs, int *pipelines);  // runtime/nvn/vulkan/exec.c
extern "C" int texmods_count(void);                                      // runtime/nvn/vulkan/texmods.c
extern "C" const char *texmods_folder(void);
extern "C" int vk_hdr_status(void);  // runtime/nvn/vulkan/hdr.c: 0 no HDR display, 1 available, 2 on now
extern "C" float vk_hdr_ui_nits(void);  // (the same: HUD brightness in nits)
extern "C" void renderer_frame_times(float out[3]);  // runtime/nvn/vulkan/exec.c (Vulkan only)
extern "C" void output_scale_render_size(double *w, double *h);

static void tab_display(void) {
    float scale = ImGui::GetFontSize() / 34;
    opt_begin("##video", scale);
    opt_section("Display");
    {   // (runtime/hle/game.c widescreen_allowed / wide_frame; the renderers' output_scale reshape)
        const char *aspects[] = {"Unlocked", "Original 16:9"};
        opt_choice("Aspect ratio", &g_settings.aspect, aspects, 2, ASPECT_UNLOCKED,
                   "Unlocked: a window wider than 16:9 - an ultrawide screen, 21:9 or 32:9 - is filled to its sides "
                   "with the game's own backgrounds instead of black bars; the course, the other players' screens and "
                   "the menus keep their 16:9 place and size in the middle. Original 16:9: the game's own framing, "
                   "with bars.");
    }
    {   // (runtime/nvn/vulkan/exec.c pause_fill)
        const char *fits[] = {"Fill the screen", "Middle 16:9"};
        opt_choice("Pause screen", &g_settings.pause, fits, 2, PAUSE_FILL,
                   "On a screen wider than 16:9, with the aspect ratio unlocked: the map and the pause menu "
                   "(inventory, log book, options). Fill the screen: stretched sideways to the screen's edges - on a "
                   "32:9 screen, twice as wide. Middle 16:9: as the game draws them, in the middle of the screen.");
    }
    bool fs = window_fullscreen();
    if (opt_toggle("Fullscreen", &fs, false, "Fills the screen. Also: F11, Alt+Enter or Cmd+Ctrl+F.")) {
        g_settings.fullscreen = fs;
        g_session_fullscreen = -1;
        g_want_fullscreen_apply.store(true);
    }
    opt_toggle("Show FPS", &g_settings.show_fps, false,
               "Shows the frame rate in the top right corner, and below it what each frame takes, in milliseconds: "
               "GAME the game's world update, RENDER the game's drawing and bros35's translation of it (the "
               "CPU), GPU the graphics card's work. The largest is what holds the frame rate back - a frame at 60 "
               "fps has 16.7 ms.");
    // (no Frame rate row: the game runs at 60, its own rate - runtime/hle/game.c game_frame_rate says why)
    // (runtime/nvn/vulkan/device.c present_mode; the swapchain is remade on a change)
    opt_toggle("V-Sync", &g_settings.vsync, true,
               "On: no tearing - the screen only ever shows whole frames.\n\nOff: each frame goes to the screen "
               "the moment it's done - a little less input lag, but tearing (a line across the image where two "
               "frames meet).");
    opt_section("HDR");
    {   // (runtime/nvn/vulkan/hdr.c; device.c makes the swapchain again on a change)
        int st = vk_hdr_status();
        char d[900];
        snprintf(d, sizeof d,
                 "High dynamic range: the bright parts of the picture - the sun on the snow, lights, explosions, beam "
                 "shots, lava - go past the brightness of white menus, up to your display's peak, while the rest of "
                 "the picture looks as it always has. Needs an HDR display with HDR turned on in the system's display "
                 "settings (Windows: Settings > System > Display > Use HDR).\n\n%s",
                 st == 2 ? "On: the game goes to your display as HDR." :
                 st == 1 ? "Your display takes HDR." :
                 "Your display isn't taking HDR right now: turn on HDR in the system's display settings (it applies "
                 "at once).");
        if (st == 0 && !g_settings.hdr) opt_disable_next();
        opt_toggle("HDR", &g_settings.hdr, false, d);
        if (!g_settings.hdr) opt_disable_next();
        opt_int("Peak brightness", &g_settings.hdr_peak, HDR_PEAK_MIN, HDR_PEAK_MAX, 50, 1000, "%d nits",
                "The brightest your display gets, in nits (cd/m2): the game's brightest highlights are made to reach "
                "it and no further, so nothing clips. The Windows HDR Calibration app, or your display's "
                "specifications, tell what it is (often 600 to 1000 for a monitor, 1000 to 2000 for a TV).");
        if (!g_settings.hdr) opt_disable_next();
        opt_int("Paper white", &g_settings.hdr_paper, HDR_PAPER_MIN, HDR_PAPER_MAX, 10, 200, "%d nits",
                "How bright white is - the menus, the HUD, a white wall in daylight: everything up to the game's own "
                "white. 200 suits most rooms; more in a bright room, less in a dark one. The highlights go above it "
                "up to the peak brightness.");
        if (!g_settings.hdr) opt_disable_next();
        {   // (issue #92; hdr.c vk_hdr_ui_nits)
            char f[40];
            snprintf(f, sizeof f, "%%d%%%% (%d nits)", (int)lroundf(vk_hdr_ui_nits()));
            opt_int("HUD brightness", &g_settings.hdr_hud, HDR_HUD_MIN, HDR_HUD_MAX, 5, 100, f,
                    "How bright the HUD is next to the world, as a part of paper white: the visor's readouts, scan "
                    "text and the helmet, and the game's menus, map and this menu with them. Lower it when the HUD "
                    "looks too bright over a darker world (in a dark room especially), raise it to make it stand out. "
                    "The world keeps its brightness; at 100% the HUD is as bright as paper white.");
        }
        if (!g_settings.hdr) opt_disable_next();
        opt_int("Wide color", &g_settings.hdr_wide, 0, HDR_WIDE_MAX, 5, 0, "%d%%",
                "Makes the world's colors richer - lava, energy, plants, water, Phazon, the sky - out into the wider "
                "color range HDR displays have, past what an ordinary (SDR) screen can show (up to BT.2020 at 100%: "
                "your display shows as much of it as it can). The game has no colors of its own past the ordinary "
                "range: these are made from its colors, so Off keeps the game's look. The more colorful something "
                "is, the more it changes; grays stay gray, nothing gets brighter or darker, and the HUD, visors and "
                "menus keep their colors.",
                "Off");
    }

    opt_section("Rendering");
    // display order -> RES_* (the ini / enum order predates the menu order)
    // (Match display in the middle: left from it 75% / 50% / 25%, right Dynamic then the fixed heights; user
    // 2026-10-11 in LAS Recomp. MPR's own image is 1600 x 900, so LAS's "1x-4x" of 1080p became heights: 4K asked
    // for by the user 2026-10-23; 8K = 4K supersampled on a 4K screen)
    enum { RES_MATCH_AT = 3, NRES = 5 + N_RES_LINES };
    static const char *res[NRES] = {"25%", "50%", "75%", "Match display", "Dynamic"};
    static const int res_mode[5] = {RES_Q25, RES_Q50, RES_Q75, RES_MATCH, RES_DYNAMIC};
    for (int i = 0; i < N_RES_LINES; i++) res[5 + i] = g_res_names[i];
    {
        int ri = RES_MATCH_AT;
        for (int i = 0; i < 5; i++) if (res_mode[i] == g_settings.res_mode) ri = i;
        for (int i = 0; i < N_RES_LINES; i++)
            if (g_settings.res_mode == RES_FIXED && g_settings.res_lines == g_res_lines[i]) ri = 5 + i;
        double rw, rh;
        output_scale_render_size(&rw, &rh);
        char d[600];
        int n = snprintf(d, sizeof d, "How sharp the 3D image is. Match display: your screen's own resolution (a 4K "
                                      "screen renders 4K). Dynamic: as sharp as your GPU keeps at full speed. 900p: the "
                                      "Switch's own. 1080p-8K: that many lines, whatever the window - more than the "
                                      "screen has is scaled down (supersampling, smoother edges). 75%% / 50%% / 25%%: a "
                                      "share of the display, for slower machines.\n\nRendering at %.0f x %.0f.", rw, rh);
        if (g_settings.res_mode == RES_DYNAMIC)
            snprintf(d + n, sizeof d - n, " Dynamic: %.0f%% of the display right now.", output_scale_dynamic_factor() * 100);
        if (opt_choice("Internal resolution", &ri, res, NRES, RES_MATCH_AT, d, false)) {
            if (ri < 5) g_settings.res_mode = res_mode[ri];
            else g_settings.res_mode = RES_FIXED, g_settings.res_lines = g_res_lines[ri - 5];
        }
    }
    // NVIDIA DLSS (runtime/nvn/dlss.h): offered when bros35_ngx.dll is next to the executable (Windows) or it was
    // built in (Linux); it takes over from the upscaler and anti-aliasing below, which stay for when it can't run
    bool dl_on = false;
    if (dlss_compiled()) {
        bool avail = dlss_available();
        char d[900];
        snprintf(d, sizeof d,
                 "NVIDIA's AI upscaling and anti-aliasing, on GeForce RTX graphics cards. It builds each frame from "
                 "several rendered ones, so a lower internal resolution still looks sharp, and edges are smooth. "
                 "While it's on it replaces the upscaler and anti-aliasing below. At Match display it only "
                 "anti-aliases (DLAA).\n\nTurning and walking stay sharp; things that move on their own (enemies, "
                 "shots) can leave faint trails.\n\nDLSS: %s", dlss_status());
        if (!avail && !g_settings.dlss) opt_disable_next();
        opt_toggle("NVIDIA DLSS", &g_settings.dlss, false, d);
        dl_on = g_settings.dlss && avail;
    }
    // AMD FSR 1 next to bilinear, and FSR 3 / FSR 4 where AMD's runtime runs them on this GPU (runtime/nvn/fsr.h): those
    // take over from the anti-aliasing below too, and work at Match display (anti-aliasing only, like DLAA)
    bool fsr_t = false;  // (FSR 3 / 4 takes the frames)
    {
        const char *ups[4];
        int upv[4], nu = 0;
        bool f3 = fsr_available(3), f4 = fsr_available(4);
        ups[nu] = "Bilinear", upv[nu++] = UPSCALE_BILINEAR;
        ups[nu] = "AMD FSR 1", upv[nu++] = UPSCALE_FSR1;
        if (f3) ups[nu] = "AMD FSR 3", upv[nu++] = UPSCALE_FSR3;
        if (f4) ups[nu] = "AMD FSR 4", upv[nu++] = UPSCALE_FSR4;
        int eff = g_settings.upscaler;  // (what runs: FSR 4 -> FSR 3 -> FSR 1 where one isn't there, as exec.c tu_kind)
        if (eff == UPSCALE_FSR4 && !f4) eff = UPSCALE_FSR3;
        if (eff == UPSCALE_FSR3 && !f3) eff = UPSCALE_FSR1;
        int ui = 1;
        for (int i = 0; i < nu; i++) if (upv[i] == eff) ui = i;
        fsr_t = !dl_on && (eff == UPSCALE_FSR3 || eff == UPSCALE_FSR4);
        char udm[1800];
        size_t n = (size_t)snprintf(udm, sizeof udm,
                 "How the image is scaled up to the window when it renders at a lower resolution. AMD FSR 1: "
                 "edge-aware upscaling and sharpening, sharper. Bilinear: plain and soft.");
        if (f3 && n < sizeof udm)
            n += (size_t)snprintf(udm + n, sizeof udm - n,
                 "\n\nAMD FSR 3: builds each frame from several rendered ones, so a lower internal resolution still "
                 "looks sharp and edges are smooth. It replaces the anti-aliasing below, and at Match display it only "
                 "anti-aliases. Runs on any graphics card.");
        if (f4 && n < sizeof udm)
            n += (size_t)snprintf(udm + n, sizeof udm - n,
                 "\n\nAMD FSR 4: the same with AMD's AI model - sharper and steadier, for a little more GPU time. On "
                 "AMD Radeon graphics.");
        if ((f3 || f4) && n < sizeof udm)
            n += (size_t)snprintf(udm + n, sizeof udm - n,
                 "\n\nTurning and walking stay sharp; things that move on their own (enemies, shots) can leave faint "
                 "trails. Menus and movies use FSR 1.");
#ifdef _WIN32
        if (n < sizeof udm) n += (size_t)snprintf(udm + n, sizeof udm - n, "\n\nAMD FSR 3 / 4: %s.", fsr_status());
#endif
        if (dl_on) {
            if (n < sizeof udm) snprintf(udm + n, sizeof udm - n, "\n\nNot used while NVIDIA DLSS is on.");
            opt_disable_next();
        } else if (g_settings.res_mode == RES_MATCH && !f3 && !f4) {  // (renders at the window's size: nothing to scale up)
            if (n < sizeof udm)
                snprintf(udm + n, sizeof udm - n, "\n\nNot used at Match display: the game already renders at your display's resolution.");
            opt_disable_next();
        } else if (g_settings.res_mode == RES_MATCH && n < sizeof udm) {
            snprintf(udm + n, sizeof udm - n, "\n\nAt Match display only FSR 3 / 4 do something: they anti-alias.");
        }
        if (opt_choice("Upscaler", &ui, ups, nu, 1, udm)) g_settings.upscaler = upv[ui];
    }
    if (dl_on || fsr_t) opt_disable_next();
    {   // (SMAA or nothing: a check box)
        bool aa = g_settings.antialias == AA_SMAA;
        char ad[400];
        snprintf(ad, sizeof ad, "Smooths jagged edges of the game image before it is scaled to the window. SMAA finds the edges "
                 "and blends only along them, so textures stay sharp. Most useful at a lower internal resolution.%s",
                 dl_on ? "\n\nNot used while NVIDIA DLSS is on." : fsr_t ? "\n\nNot used while AMD FSR 3 / 4 is on: it anti-aliases." : "");
        if (opt_toggle("Anti-aliasing (SMAA)", &aa, false, ad))
            g_settings.antialias = aa ? AA_SMAA : AA_OFF;
    }
    {
        static const char *const af[] = {"Game's own", "2x", "4x", "8x", "16x"};
        static const int levels[] = {0, 2, 4, 8, 16};
        int ai = 4;
        for (int i = 0; i < 5; i++) if (levels[i] == g_settings.aniso) ai = i;
        if (opt_choice("Texture filtering", &ai, af, 5, 4,
                       "Anisotropic filtering: floors, walls and paths seen at a shallow angle stay sharp into the "
                       "distance instead of blurring. 16x is the sharpest and costs next to nothing on a recent GPU. "
                       "Game's own: the Switch's filtering.", false))
            g_settings.aniso = levels[ai];
    }
    {   // (runtime/nvn/vulkan/exec.c: the shader record, vk_preload_start; the start screen waits for it on PLAY)
        int progs, pipes;
        vk_shader_record_counts(&progs, &pipes);
        char d[900];
        snprintf(d, sizeof d,
                 "Builds the game's shaders while the start screen is up: everything you've already seen, and the "
                 "shaders of the rest of the game that come with bros35 (their code read from your own game "
                 "files). Without it, a shader is built the first time it's needed in a session, and whatever uses it "
                 "is missing for a moment - the pop-in and hitch as you walk into a room.\n\nThe first start takes a "
                 "while longer (a minute or more on a Steam Deck; B plays at once, the rest loads while you play), "
                 "later ones a few seconds; it uses more memory, the frame rate stays the same. From the next start "
                 "screen on.\n\nRecorded so far (on or off): %d shader programs, %d pipelines.",
                 progs, pipes);
        opt_toggle("Pre-load shaders", &g_settings.preload_shaders, false, d);
    }
    // (Metroid Prime's HUD position, Crosshair and Steam Deck presets are gone: user 2026-11-27)
    opt_end();
}

// Gameplay: the player's name, online play and Discord, live
static void tab_gameplay(void) {
    opt_begin("##gameplay", ImGui::GetFontSize() / 34);
    opt_section("Player");
    {
        extern bool menu_in_game(void);
        char d[400];
        snprintf(d, sizeof d, "Your name in the game: on your profile card in the main menu, and what other players see. "
                              "Up to %d characters.%s", PLAYER_NAME_MAX,
                 menu_in_game() ? "\n\nThe game reads it as it starts: a change shows the next time you start it." : "");
        static char buf[sizeof g_settings.player_name];
        if (!opt_text_editing("Player name")) snprintf(buf, sizeof buf, "%s", g_settings.player_name);
        if (opt_text("Player name", buf, sizeof buf, "Player", d)) {
            settings_fix_player_name(buf, sizeof buf);
            snprintf(g_settings.player_name, sizeof g_settings.player_name, "%s", buf);
            settings_save();
            LOG("[settings] player name changed\n");
        }
    }
    // (Enemies - Normal, Party, All Goombas... - was here: gone with its feature, user 2026-11-27)
    opt_section("Online");
    {   // the bros35 server 35-Player Battle plays on (bros35-server, docs/server.md; runtime/net/online.h). (Nextendo
        // Network's sign-in and Bot matches were here until 2026-11-27: gone - user, "we have our own server")
        static const char *const about =
            "The server your 35-Player Battles are played on. It matches the players waiting there and fills the "
            "empty places with its bots.\n\n"
            "Any bros35 server works: enter its address, as host or host:port (port 42400 if left out).\n\n"
            "Blank: every battle is against 34 bots on this computer, no internet needed.\n\n"
            "Counts from the next battle.";
        static char srv[sizeof g_settings.online_server];
        if (!opt_text_editing("bros35 server")) snprintf(srv, sizeof srv, "%s", g_settings.online_server);
        if (opt_text("bros35 server", srv, sizeof srv, "blank: bots on this computer", about)) {
            char *p = srv;
            while (*p == ' ') p++;
            snprintf(g_settings.online_server, sizeof g_settings.online_server, "%s", p);
            for (char *q = g_settings.online_server; *q; q++)
                if ((unsigned char)*q <= ' ') { *q = 0; break; }
            settings_save();
            LOG("[settings] bros35 server %s\n", !g_settings.online_server[0] ? "cleared: bot matches on this computer"
                                                 : !strcmp(g_settings.online_server, ONLINE_SERVER_DEFAULT) ? "set to the default"
                                                                                                            : "set");
        }
        char d[300];
        snprintf(d, sizeof d, "Puts the bros35 server back to the default one: %s.", ONLINE_SERVER_DEFAULT);
        if (!strcmp(g_settings.online_server, ONLINE_SERVER_DEFAULT)) opt_disable_next();  // (already)
        if (opt_button("Reset server", d)) {
            snprintf(g_settings.online_server, sizeof g_settings.online_server, "%s", ONLINE_SERVER_DEFAULT);
            settings_save();
            LOG("[settings] bros35 server reset to the default\n");
        }
        // (runtime/net/localnex.c local_match_decide; back 2026-11-27 for the bros35 server: user)
        static const char *const bot_names[] = {"Auto", "Always", "Never", "Players only"};
        bool none = !g_settings.online_server[0];
        if (none) opt_disable_next();
        if (opt_choice("Bot matches", &g_settings.bot_matches, bot_names, 4, BOTS_AUTO,
                       "Where your 35-Player Battles are played.\n\n"
                       "AUTO\nAs a battle starts, the server above is asked whether anyone is waiting. Someone is: "
                       "you join them there. Nobody is, or no answer: you play 34 bots on this computer, at once.\n\n"
                       "ALWAYS\nEvery battle is against 34 bots on this computer. Starts at once, no internet "
                       "needed.\n\n"
                       "NEVER\nEvery battle is on the server. You wait in its lobby (Wait for players), then its "
                       "bots fill the empty places.\n\n"
                       "PLAYERS ONLY\nAs on Nintendo's servers: every battle is on the server, against real players "
                       "only - no bots. After your wait, the battle starts with everyone in the lobby; the empty "
                       "places are out at GO. Alone, you wait until someone joins. A battle with anyone on Players "
                       "only has no bots, for everyone in it.\n\n"
                       "These work with whichever bros35 server is entered above.", false))
            settings_save();
        {   // the player's wait for others in the server's lobby (sent in the game's login: server/nex.c login_wait)
            static const int waits[] = {5, 10, 20, 30, 45, 60, 90};
            static const char *const names[] = {"5 seconds", "10 seconds", "20 seconds", "30 seconds", "45 seconds",
                                                "1 minute", "1.5 minutes"};
            enum { NW = 7, DEFAULT_AT = 5 };
            int wi = DEFAULT_AT;
            for (int i = 0; i < NW; i++)
                if (g_settings.match_wait >= waits[i]) wi = i;  // (a value from bros35.ini between two: the lower)
            if (none || g_settings.bot_matches == BOTS_ALWAYS) opt_disable_next();
            if (opt_choice("Wait for players", &wi, names, NW, DEFAULT_AT,
                           "How long you wait in the server's lobby for other players. Then its bots fill the empty "
                           "places and the battle starts.\n\n"
                           "Players who join meanwhile play with you. With different waits in one lobby, the "
                           "shortest one counts.\n\n"
                           "Only for battles on the server: bots on this computer start at once.", false)) {
                g_settings.match_wait = waits[wi];
                settings_save();
            }
        }
    }
    // (Metroid Prime's Camera, Gyro aiming, Skip any cutscene and Suit colors are gone: user 2026-11-27)
#ifndef __ANDROID__
    opt_section("Discord");
    {   // runtime/discord.c (issue #96)
        char d[700];
        snprintf(d, sizeof d, "Your Discord profile shows that you're playing Super Mario Bros 35, and what: a "
                              "35-Player Battle (players still in, your KOs), Course Practice and its course, or "
                              "the menus - and for how long, as games with Discord support do.\n\n"
                              "Needs the Discord app running on this computer: bros35 tells it, and nothing "
                              "else. Turning this off clears it at once.\n\n%s", discord_status_text());
        if (opt_toggle("Discord status", &g_settings.discord, true, d)) settings_save();
        // bros35's Discord server (user 2026-11-27): opens the invite in the browser
        if (opt_button("Join the Discord", "Chat, news and other players: bros35's Discord server, Super Mario Bros 35 "
                                           "Recomp. Opens the invite in your browser.\n\nReport bugs and ask for "
                                           "features on GitHub's Issues tab, not on Discord.")) {
            if (!SDL_OpenURL(BROS35_DISCORD_INVITE)) LOG("[menu] the Discord invite didn't open: %s\n", SDL_GetError());
        }
    }
#endif
    opt_end();
}

extern "C" const char *rumble_output_name(void);  // runtime/hle/rumble.c
extern "C" int audio_output_channels(int *device_ch);  // runtime/services/audio.c

static const char *channels_name(int ch) {
    switch (ch) {
    case 1: return "mono";
    case 2: return "stereo";
    case 3: return "2.1";
    case 4: return "quad";
    case 5: return "4.1";
    case 6: return "5.1";
    case 7: return "6.1";
    case 8: return "7.1";
    }
    return "unknown";
}

static void tab_audio(void) {
    opt_begin("##audio", ImGui::GetFontSize() / 34);
    opt_section("Sound");
    float pct = roundf(g_settings.volume * 100);
    if (opt_slider("Volume", &pct, 0, 200, 5, 100, "%g%%",
                   "The game's volume. 100% is the game's own level; above it, louder."))
        g_settings.volume = pct / 100.0f;
    {   // (runtime/services/audio.c out_channels / speaker_layout)
        const char *outs[SPEAKERS_COUNT] = {"Auto", "Stereo", "5.1 surround", "7.1 surround"};
        int dev, out = audio_output_channels(&dev);  // (0 on the start screen: the game's sound isn't open yet)
        char now[200] = "", desc[1000];
        if (out && dev && dev != out)
            snprintf(now, sizeof now, "\n\nPlaying now: %s, mixed to your %s output.", channels_name(out), channels_name(dev));
        else if (out)
            snprintf(now, sizeof now, "\n\nPlaying now: %s.", channels_name(out));
        snprintf(desc, sizeof desc,
                 "The game mixes its sound in 5.1 surround - front, center, rear and subwoofer - as a Switch does for a "
                 "TV or receiver with surround sound. Auto: as your sound output is set up (on Windows: Sound "
                 "settings, the output's speaker setup) - stereo on headphones and most TVs and monitors. Stereo: the "
                 "center and rear folded into the two sides. 5.1 surround: the game's six channels as they are. 7.1 "
                 "surround: the same on eight speakers, each rear channel shared by the side and back speakers (the "
                 "game has no 7.1 mix of its own).%s", now);
        opt_choice("Speakers", &g_settings.speakers, outs, SPEAKERS_COUNT, SPEAKERS_AUTO, desc);
    }
    opt_toggle("Room reverb", &g_settings.reverb, true,
               "The game's echo in caves, ruins and big rooms.");
    // (LAS Recomp's "Movie audio" - Link's Awakening's opening and ending - isn't shown; bros35.ini movie_audio
    // still mutes Metroid Prime's movies, the game over one among them)
    opt_section("Controller");
    opt_toggle("Rumble", &g_settings.rumble, true, "The game's rumble on the controller (missiles, damage...).");
    float rs = roundf(g_settings.rumble_strength * 100);
    if (!g_settings.rumble) opt_disable_next();
    if (opt_slider("Rumble strength", &rs, 0, RUMBLE_STRENGTH_MAX * 100, 10, 100, "%g%%",
                   "How strongly the controller rumbles. 100% is the game's own strength (on a controller with two "
                   "motors - Xbox, DualShock - the game's gentle rumbles are boosted to be felt); up to 200%."))
        g_settings.rumble_strength = rs / 100.0f;
    const char *now = rumble_output_name();
    char hd[900];
    snprintf(hd, sizeof hd,
             "The game's own rumble, as a Switch plays it - two tones at the frequencies the game asks for, from soft "
             "taps to heavy thuds - on a controller that can play it: a Nintendo Switch Pro Controller or a single "
             "Joy-Con, or a DualSense connected by USB (its haptics, as PS5 games use them). Others - Xbox, "
             "DualShock 4, a DualSense on Bluetooth, Joy-Con pairs, Steam Input - rumble with their two motors either "
             "way. Off: two-motor rumble on every controller.\n\nYour controller now: %s.",
             now ? now : "none connected");
    if (!g_settings.rumble) opt_disable_next();
    opt_toggle("HD rumble", &g_settings.hd_rumble, true, hd);
    opt_end();
}

// Quit: back to the start screen (the game reboots to it - bros35's own since 2026-10-23; e12a7f6 had a
// "Restart Game" here while it was still LAS Recomp's) or out to the desktop. Each asks first (progress since the
// last save is lost); B / Esc or Cancel backs out.
extern "C" void rt_request_reboot(int kind);  // runtime/main.c (RT_REBOOT_TITLE = 2: the start screen)
static void tab_quit(float scale, bool in_game) {
    static int ask;  // 0: the two choices; 1: start screen?; 2: desktop?
    if (ask && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
        ask = 0;
    const char *lost = in_game ? "\n\nProgress since your last save is lost." : "";
    char d1[200], d2[200];
    snprintf(d1, sizeof d1, "Leaves the game for the bros35 start screen (PLAY starts it again).%s", lost);
    snprintf(d2, sizeof d2, "Closes bros35.%s", lost);
    opt_begin("##quit", scale);
    opt_section("Quit");
    if (!ask) {
        if (!in_game) opt_disable_next();  // (already on it)
        if (opt_action("Quit to Start Screen", "", in_game ? d1 : "You're on the start screen.")) ask = 1;
        if (opt_action("Quit to Desktop", "", d2)) ask = 2;
    } else {
        if (opt_action(ask == 1 ? "Yes, quit to Start Screen" : "Yes, quit to Desktop", "", ask == 1 ? d1 : d2)) {
            settings_save();
            if (ask == 1) {
                rt_request_reboot(2);
                set_open(false);
            } else {
                SDL_Event q = {};
                q.type = SDL_EVENT_QUIT;
                SDL_PushEvent(&q);
            }
            ask = 0;
        }
        if (opt_action("Cancel", "", "Stays where you are.")) ask = 0;
    }
    opt_end();
}

// The controller's sticks: each one's dead zone (runtime/hle/input.c dead_zone), with a picture of where the stick is
// - full tilt the ring, the dead zone the shaded middle, the dot lit once it's past it.
extern "C" bool input_raw_sticks(float out[4]);
static void sticks_section(void) {
    float k = ImGui::GetFontSize() / 34;
    float raw[4];
    bool have = input_raw_sticks(raw);
    static const char *const names[2] = {"Left stick dead zone", "Right stick dead zone"};
    ImDrawList *dl = ImGui::GetWindowDrawList();
    for (int i = 0; i < 2; i++) {
        if (i) ImGui::SameLine(0, 48 * k);
        ImGui::BeginGroup();
        float r = 52 * k, dz = g_settings.deadzone[i];
        ImVec2 o = ImGui::GetCursorScreenPos(), c(o.x + r, o.y + r);
        dl->AddCircleFilled(c, r, IM_COL32(8, 12, 20, 255));
        dl->AddCircle(c, r, theme::u32(theme::text_dim), 0, 1.5f * k);
        if (dz > 0) dl->AddCircleFilled(c, fmaxf(r * dz, 2 * k), IM_COL32(70, 84, 108, 255));
        float m = 0;
        if (have) {
            float x = raw[2 * i], y = raw[2 * i + 1];
            m = sqrtf(x * x + y * y);
            float s = m > 1 ? 1 / m : 1;  // (a square stick's corners: drawn on the ring)
            dl->AddCircleFilled(ImVec2(c.x + x * s * r, c.y - y * s * r), 5 * k,
                                m > dz ? theme::u32(theme::accent) : theme::u32(theme::text_dim));
        }
        ImGui::Dummy(ImVec2(2 * r, 2 * r));
        ImGui::SameLine(0, 16 * k);
        ImGui::BeginGroup();
        ImGui::TextUnformatted(names[i]);
        float pct = roundf(dz * 100);
        char id[16];
        snprintf(id, sizeof id, "##dz%d", i);
        ImGui::SetNextItemWidth(220 * k);
        if (ImGui::SliderFloat(id, &pct, 0, DEADZONE_MAX * 100, "%.0f%%")) g_settings.deadzone[i] = roundf(pct) / 100;
        if (ImGui::IsItemDeactivatedAfterEdit()) settings_save();
        if (have) ImGui::TextColored(theme::text_dim, "Stick at %.0f%%", fminf(m, 1) * 100);
        else ImGui::TextColored(theme::text_dim, "No controller");
        ImGui::EndGroup();
        ImGui::EndGroup();
    }
    hint("A stick inside its dead zone counts as let go: one that rests a little off its middle - most do - no longer "
         "moves Mario or the menus' cursor. Past it the stick counts up from zero, so full tilt is still full. 5% to "
         "start with; raise it if the dot stays lit with the stick let go, lower it if small moves are lost.");
}

static void tab_about(void) {
    header("System language");
    {
        // what the game is told the console's language is: its text follows this (runtime/settings.c)
        char autol[64];
        snprintf(autol, sizeof autol, "Auto (%s)", settings_language_name());
        const char *names[N_LANGUAGES];
        names[0] = autol;
        for (int i = 1; i < N_LANGUAGES; i++) names[i] = g_language_names[i];
        if (choice("Language", &g_settings.language, names, N_LANGUAGES)) settings_save();
    }
    hint("The game's text language, as its own system setting. Applies when the game restarts: Quit -> Quit to "
         "Start Screen, then Play.");
    // (Metroid Prime's Mouse aim, Flick stick, Legacy sticks, Swap map sticks, Left stick straight ahead and Wii Remote
    // are gone: user 2026-11-27)
    ImGui::Spacing();
    header("Controller sticks");
    sticks_section();
    ImGui::Spacing();
    header("Controls");
    controls_bindings_draw(ImGui::GetFontSize() / 34);
    ImGui::Spacing();
    header("Menu");
    ImGui::TextUnformatted("Open / close this menu:  F1, both sticks pressed in, Back + Start (Start + Z on a GameCube "
                           "controller), or the controller's Home button");
    {   // (the keyboard's menu keys as bound: Controls, Menus: accept / back)
        const char *acc = bind_key_label(g_bind_key[BIND_MENU_ACCEPT]), *back = bind_key_label(g_bind_key[BIND_MENU_BACK]);
        ImGui::Text("Switch tabs:  L / R  (Q / E)        Accept:  A  (%s)        Back:  B  (%s)", acc, back);
        ImGui::Text("In the game's menus:  %s confirms, %s goes back, Q / E switch pages, Delete is -", acc, back);
    }
    ImGui::TextUnformatted("The mouse:  point at an item in this menu and click it");
    ImGui::TextUnformatted("Fullscreen:  F11 / Alt+Enter");
}

// Reboot (runtime/main.c): the game is gone - menu and name dialog close; the ImGui context stays.
RT_ON_RESET(menu_reset) {
    set_open(false);
    g_kbd = 0;
    osk_cancel();
    pthread_mutex_lock(&q_lock);
    q_events.clear();
    pthread_mutex_unlock(&q_lock);
}

static void keyboard_draw(ImGuiIO &io, float scale) {
    ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 120));
    float w = fminf(io.DisplaySize.x * 0.9f, 1100 * scale);
    ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0), ImGuiCond_Always);
    ImGui::Begin("##kbd", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                    ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PushFont(g_font_big);
    ImGui::TextColored(theme::heading, "Enter your name");
    ImGui::PopFont();
    static bool was_open, was_pad;
    bool pad = g_last_pad.load(), appearing = !was_open || pad != was_pad;  // (switching device: focus the new one)
    was_open = true, was_pad = pad;
    if (!pad) {  // keyboard: type straight into the field
        if (appearing) ImGui::SetKeyboardFocusHere();
        ImGui::SetNextItemWidth(-1);
        ImGui::PushFont(g_font_big);
        ImGui::InputText("##name", g_kbd_text, (size_t)(g_kbd_max * 4 + 1 < (int)sizeof g_kbd_text ? g_kbd_max * 4 + 1 : sizeof g_kbd_text),
                         ImGuiInputTextFlags_CallbackCharFilter,
                         [](ImGuiInputTextCallbackData *d) -> int { return d->EventChar < 0x20 ? 1 : 0; });
        ImGui::PopFont();
        if ((int)strlen(g_kbd_text) > g_kbd_max) g_kbd_text[g_kbd_max] = 0;
        ImGui::TextDisabled("Enter  confirm      Esc  cancel      (%d / %d)", (int)strlen(g_kbd_text), g_kbd_max);
    } else {  // controller: on-screen keyboard (osk.mm, shared with our menus' text fields)
        int r = osk_keys(g_kbd_text, sizeof g_kbd_text, g_kbd_max, appearing, scale, g_font_big);
        if (r) g_kbd = r > 0 ? 2 : 3;  // (Start / + confirms in menu_handle_event too)
    }
    ImGui::End();
    if (g_kbd.load() != 1) was_open = false;
}

// Game thread (runtime/hle/swkbd.c): show the dialog, re-present the last frame until it's answered.
// Returns 1 confirmed (out = text, UTF-8), 0 cancelled.
extern "C" int menu_keyboard_run(const char *initial, int max_len, char *out, int cap) {
    extern void backend_represent(void);
    snprintf(g_kbd_text, sizeof g_kbd_text, "%s", initial ? initial : "");
    g_kbd_max = max_len > 0 && max_len < (int)sizeof g_kbd_text / 4 ? max_len : 8;
    input_reset();
    g_kbd = 1;
    // (test) LARECOMP_KBD_AUTO=<text>: answer at once
    if (getenv("LARECOMP_KBD_AUTO")) { snprintf(g_kbd_text, sizeof g_kbd_text, "%s", getenv("LARECOMP_KBD_AUTO")); g_kbd = 2; }
    while (g_kbd.load() == 1 && !g_rt_unwind) {  // ~60 Hz (a reboot cancels)
        uint64_t t0 = SDL_GetTicks();
        backend_represent();
        uint64_t dt = SDL_GetTicks() - t0;
        if (dt < 16) SDL_Delay((uint32_t)(16 - dt));
    }
    bool ok = g_kbd.load() == 2 && g_kbd_text[0];
    if (ok) snprintf(out, cap, "%s", g_kbd_text);
    g_kbd = 0;
    input_reset();
    return ok;
}

// The tab bar and its pages, into the current window: the in-game menu, and the start screen's Settings (in_game
// false: nothing of the game is loaded yet - the tabs that need it are grayed out; prelaunch: the start screen's own
// first tab, game files and fonts, drawn by launcher.mm).
static bool g_tabs_in_game;  // (the tabs drawn now: the in-game menu, not the start screen's Settings)
bool menu_in_game(void) { return g_tabs_in_game; }
static void tabs_body(float scale, bool in_game, void (*prelaunch)(float)) {
    g_tabs_in_game = in_game;
    // (id: the page; -1 = Prelaunch)
    struct Tab { const char *name; int id; bool on; };
    Tab tabs[11];
    int ntabs = 0;
    if (prelaunch) tabs[ntabs++] = {"Prelaunch", -1, true};
    // (ids stay: test hooks. 2 was Mods and 5 Cheats - Metroid Prime's, gone: user 2026-11-27; 3, 4 and 7 were LAS
    // Recomp's)
    static const char *names[] = {"Video", "Audio", "", "", "", "", "Gameplay", "", "Controls", "Quit"};
    static const int order[] = {6, 0, 1, 8, 9};  // Gameplay, Video, Audio, Controls, Quit
    // (Quit: in game only - the start screen has its own QUIT)
    for (int i : order)
        if (in_game || i != 9) tabs[ntabs++] = {names[i], i, true};
    int cur = 0;  // g_tab / g_tab_request hold ids
    for (int i = 0; i < ntabs; i++) if (tabs[i].id == g_tab) cur = i;
    if (!tabs[cur].on) cur = 0;
    // L/R (or Q/E) switch tabs, skipping grayed-out ones (not while typing: Q / E are letters then, and the on-screen
    // keyboard has the controller)
    if (g_tab_request_ext >= 0) { g_tab_request = g_tab_request_ext; g_tab_request_ext = -1; }
    bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();
    static int focused_tab = -99;  // the tab the controller's cursor is on (from the frame before; -99: none)
    if (!any_popup && !typing) {
        int step = ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false) ? 1
                 : ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false) ? -1 : 0;
        if (step) {
            int i = cur;
            do i = (i + step + ntabs) % ntabs; while (!tabs[i].on);
            g_tab_request = tabs[i].id;
            // the cursor on the tab bar goes along (left behind, A on it switched straight back; user 2026-10-11)
            if (focused_tab != -99) g_focus_tab = tabs[i].id, g_focus_frames = 0;
        }
    }
    // Down with the cursor on the tab bar: the page's first row (option rows; other pages keep ImGui's own pick)
    bool down_from_tab = focused_tab != -99 && ImGui::GetCurrentContext()->NavCursorVisible && !any_popup &&
                         (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                          ImGui::IsKeyPressed(ImGuiKey_DownArrow));
    opt_focus_first(down_from_tab);
    // the tabs as the menu's buttons (style_init leaves ImGui's own tab shapes clear): rounded boxes drawn
    // under the labels - a second draw channel for the labels, the shapes put in the first as each tab is laid out
    ImDrawList *tdl = ImGui::GetWindowDrawList();
    ImDrawListSplitter tsplit;
    tsplit.Split(tdl, 2);
    tsplit.SetCurrentChannel(tdl, 1);
    float tab_bottom = 0;
    if (ImGui::BeginTabBar("##tabs", ImGuiTabBarFlags_NoTabListScrollingButtons)) {
        for (int k = 0; k < ntabs; k++) {
            const Tab &t = tabs[k];
            ImGuiTabItemFlags f = g_tab_request == t.id && t.on ? ImGuiTabItemFlags_SetSelected : 0;
            char lbl[64];
            snprintf(lbl, sizeof lbl, prelaunch ? " %s " : "  %s  ", t.name);  // (ten tabs: tighter, so none is cut short)
            ImGui::BeginDisabled(!t.on);  // (out of the game: Save Editor, Warp, Cheats)
            // focus (controller / keyboard): the tab lights up a little with a cyan bar along its bottom, instead of
            // ImGui's outline (it sits 4 px outside the tab and the tab bar's clipping could cut its top off on macOS)
            // (focused_tab: from the frame before - colors go in before the tab is drawn)
            bool lit = focused_tab == t.id && ImGui::GetCurrentContext()->NavCursorVisible;
            ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
            if (lit) {  // (ImGui's own tab clear: the shape drawn below shows it lit)
                ImGui::PushStyleColor(ImGuiCol_Tab, ImVec4(0, 0, 0, 0));
                ImGui::PushStyleColor(ImGuiCol_TabHovered, ImVec4(0, 0, 0, 0));
            }
            if (g_focus_tab == -1 && !prelaunch) g_focus_tab = order[0];  // (no Prelaunch in game: the first tab)
            bool focus_here = g_focus_tab == t.id || (g_focus_tab == -100 && t.id == g_tab);
            bool open = ImGui::BeginTabItem(lbl, NULL, f);
            ImGui::PopStyleColor(lit ? 3 : 1);
            if (focus_here) {  // the controller's cursor starts on this tab (SetKeyboardFocusHere skips tabs: no tab stop)
                ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                ImGui::SetNavCursorVisible(true);
                // a few frames: the page's child window appearing makes ImGui pick its first widget once it's laid out
                if (++g_focus_frames >= 4) g_focus_tab = -99, g_focus_frames = 0;
                else g_focus_tab = t.id;
            }
            {   // its shape: dim orange-brown; the open page's lit, with a glowing outline; the cursor's (controller /
                // keyboard focus) or the mouse's a little lit
                ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
                a.x += 2 * scale, b.x -= 2 * scale, b.y -= 3 * scale;
                bool hot = lit || ImGui::IsItemHovered();
                float rad = (b.y - a.y) * 0.32f;
                ImVec4 fill = open ? theme::mp_fill_hot : hot ? ImVec4(0.66f, 0.13f, 0.09f, 0.90f) : theme::mp_fill;
                if (!t.on) fill.w *= 0.45f;
                tsplit.SetCurrentChannel(tdl, 0);
                theme::box_fill(tdl, a, b, rad, theme::u32(fill));
                if (open || lit) theme::box_glow(tdl, a, b, rad, theme::mp_bright, 2.0f * scale, scale, open ? 1 : 0.6f);
                else theme::box_line(tdl, a, b, rad, theme::u32(theme::mp_line, t.on ? 0.6f : 0.25f), 1.2f * scale);
                tsplit.SetCurrentChannel(tdl, 1);
                if (b.y > tab_bottom) tab_bottom = b.y;
            }
            if (ImGui::IsItemFocused()) focused_tab = t.id;
            else if (focused_tab == t.id) focused_tab = -99;
            ImGui::EndDisabled();
            if (open) {
                g_tab = t.id;
                ImGui::Spacing();
                ImGui::BeginChild("##page", ImVec2(0, 0), ImGuiChildFlags_None,  // (the rest of the window: no hint line)
                                  ImGuiWindowFlags_NavFlattened);
                // Down from the tab bar, pages that aren't option rows (Prelaunch, Controls): their first control
                // (option-row pages: opt_focus_first)
                if (down_from_tab && (t.id == -1 || t.id == 8)) {
                    opt_focus_first(false);
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                // Down from the tab bar, pages that aren't option rows (Prelaunch, Controls): their first control
                // (option-row pages: opt_focus_first)
                if (down_from_tab && (t.id == -1 || t.id == 8)) {
                    opt_focus_first(false);
                    ImGui::SetKeyboardFocusHere();
                    ImGui::SetNavCursorVisible(true);
                }
                switch (t.id) {
                case -1: prelaunch(scale); break;
                case 0: tab_display(); break;
                case 1: tab_audio(); break;
                case 6: tab_gameplay(); break;
                case 8: tab_about(); break;
                case 9: tab_quit(scale, in_game); break;
                }
                if (t.id == -1 || t.id == 8) {
                    // pages of ImGui's own controls (Prelaunch, Controls): Down with nowhere further down to go - text
                    // after the last control, as Prelaunch's About - scrolls the page instead (a controller couldn't
                    // reach it; user 2026-11-13). The move is ImGui's a frame later: unmoved two frames on, scroll.
                    static ImGuiID down_from;
                    static int down_wait;
                    bool down = ImGui::GetCurrentContext()->NavCursorVisible && !any_popup &&
                                ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                                (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickDown) ||
                                 ImGui::IsKeyPressed(ImGuiKey_DownArrow));
                    if (down) down_from = ImGui::GetFocusID(), down_wait = 2;
                    else if (down_wait > 0 && --down_wait == 0 && ImGui::GetFocusID() == down_from &&
                             ImGui::GetScrollY() < ImGui::GetScrollMaxY())
                        ImGui::SetScrollY(fminf(ImGui::GetScrollY() + ImGui::GetWindowHeight() * 0.3f, ImGui::GetScrollMaxY()));
                }
                static const char *scroll_test = getenv("LARECOMP_MENU_SCROLL");  // test hook: page scroll, 0..1
                if (scroll_test) ImGui::SetScrollY(ImGui::GetScrollMaxY() * (float)atof(scroll_test));
                ImGui::EndChild();
                ImGui::EndTabItem();
            }
        }
        g_tab_request = -2;
        opt_focus_first(false);  // (a page without option rows: nothing took it)
        ImGui::EndTabBar();
    }
    tsplit.Merge(tdl);
    if (tab_bottom > 0) {  // (a line under the tabs, across the window, as the pause screens' frames)
        float x0 = ImGui::GetWindowPos().x + ImGui::GetStyle().WindowPadding.x * 0.5f;
        float x1 = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x * 0.5f;
        tdl->AddLine(ImVec2(x0, tab_bottom + 2 * scale), ImVec2(x1, tab_bottom + 2 * scale), theme::u32(theme::mp_line, 0.7f),
                     1.5f * scale);
    }
}

void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float)) {
    ImFont *f0 = g_font, *f1 = g_font_big;
    g_font = font, g_font_big = font_big;
    ImGuiStyle saved = ImGui::GetStyle();  // the menu's look (the start screen has its own style)
    style_init();
    ImGui::GetStyle().ScaleAllSizes(scale);
    tabs_body(scale, in_game, prelaunch);
    ImGui::GetStyle() = saved;
    g_font = f0, g_font_big = f1;
}

// The settings window's look and header, here and on the start screen (launcher.mm): a deep blue panel with a dot
// grid, rounded corners, a glowing gold frame and a fainter one inside it; the title in the middle between two lines,
// and a close X in the corner. Drawn into the current window (its background
// left clear); true when the X was clicked.
bool menu_window_header(float scale, ImFont *title_font) {
    ImDrawList *dl = ImGui::GetWindowDrawList();
    {
        ImVec2 a = ImGui::GetWindowPos(), b(a.x + ImGui::GetWindowWidth(), a.y + ImGui::GetWindowHeight());
        float r = 26 * scale, in = 9 * scale;
        theme::box_fill(dl, a, b, r, theme::u32(theme::mp_bg));
        theme::dot_grid(dl, ImVec2(a.x + in, a.y + in), ImVec2(b.x - in, b.y - in), 26 * scale, theme::u32(theme::mp_line, 0.07f));
        theme::box_glow(dl, a, b, r, theme::mp_line, 3.0f * scale, scale, 1.4f);
        theme::box_line(dl, ImVec2(a.x + in, a.y + in), ImVec2(b.x - in, b.y - in), r - in * 0.6f,
                        theme::u32(theme::mp_line, 0.35f), 1.2f * scale);
    }
    ImGui::PushFont(title_font);
    {
        const char *title = "SETTINGS";
        float tw = ImGui::CalcTextSize(title).x, ww = ImGui::GetWindowWidth();
        ImGui::SetCursorPosX((ww - tw) * 0.5f);
        ImGui::TextColored(theme::mp_bright, "%s", title);
        ImVec2 ta = ImGui::GetItemRectMin(), tb = ImGui::GetItemRectMax();
        float y = (ta.y + tb.y) * 0.5f, gap = 26 * scale, wx = ImGui::GetWindowPos().x, edge = 96 * scale;
        ImU32 lc = theme::u32(theme::mp_line, 0.8f);
        dl->AddLine(ImVec2(wx + edge, y), ImVec2(ta.x - gap, y), lc, 2 * scale);  // (with a bracket at the title)
        dl->AddLine(ImVec2(ta.x - gap, y - 9 * scale), ImVec2(ta.x - gap, y + 9 * scale), lc, 2 * scale);
        dl->AddLine(ImVec2(tb.x + gap, y), ImVec2(wx + ww - edge, y), lc, 2 * scale);
        dl->AddLine(ImVec2(tb.x + gap, y - 9 * scale), ImVec2(tb.x + gap, y + 9 * scale), lc, 2 * scale);
    }
    ImGui::PopFont();
    float bx = 44 * scale;
    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
    bool close = ImGui::InvisibleButton("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    ImU32 col = hot ? theme::u32(theme::mp_bright) : theme::u32(theme::mp_line);
    float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * scale * 1.5f;
    if (hot) theme::box_fill(dl, p, ImVec2(p.x + bx, p.y + bx), bx * 0.25f, theme::u32(theme::mp_fill_hot));
    dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
    dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
    return close;
}

// A notice at the top of the screen for a few seconds (any thread): e.g. "sign in to play online"
static pthread_mutex_t g_notice_lock = PTHREAD_MUTEX_INITIALIZER;
static char g_notice[240];
static double g_notice_until;
extern "C" void menu_notice(const char *text, double seconds) {
    pthread_mutex_lock(&g_notice_lock);
    snprintf(g_notice, sizeof g_notice, "%s", text);
    g_notice_until = SDL_GetTicks() / 1000.0 + seconds;
    pthread_mutex_unlock(&g_notice_lock);
    LOG("[menu] notice: %s\n", text);
}

void menu_render(void *cmd, uint32_t target_w, uint32_t target_h) {
    const double tw = target_w, th = target_h;
    bool open = g_open.load();
    bool kbd = g_kbd.load() == 1;
    char notice[240] = "";
    pthread_mutex_lock(&g_notice_lock);
    if (SDL_GetTicks() / 1000.0 < g_notice_until) snprintf(notice, sizeof notice, "%s", g_notice);
    pthread_mutex_unlock(&g_notice_lock);
    if (!open && !kbd && !g_settings.show_fps && !notice[0]) {
        if (g_inited) { pthread_mutex_lock(&q_lock); q_events.clear(); pthread_mutex_unlock(&q_lock); }
        return;
    }
    if (!g_inited) init();
    ImGui::SetCurrentContext(g_ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)tw, (float)th);
    io.DisplayFramebufferScale = ImVec2(1, 1);
    static double last;
    double now = SDL_GetTicks() / 1000.0;
    io.DeltaTime = last > 0 && now > last ? (float)(now - last) : 1.0f / 60;
    last = now;
    drain_events(io);
    // fonts are built at 34/56 px for a ~1080 px tall output; scale to the window
    float scale = (float)(th / 1080.0);
    if (scale < 0.45f) scale = 0.45f;
    io.FontGlobalScale = scale;

    // spacing/rounding follow the output size too (style tuned for 1080 p)
    static ImGuiStyle base;
    static float style_scale = -1;
    if (style_scale < 0) base = ImGui::GetStyle();
    if (fabsf(style_scale - scale) > 0.01f) {
        ImGui::GetStyle() = base;
        ImGui::GetStyle().ScaleAllSizes(scale);
        style_scale = scale;
    }
    ImGui_ImplVulkan_NewFrame();
    ImGui::NewFrame();

    if (g_settings.show_fps) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x - 16 * scale, 16 * scale), 0, ImVec2(1, 0));
        ImGui::SetNextWindowBgAlpha(0.5f);
        ImGui::Begin("##fps", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::Text("%.0f fps", io.Framerate);
#ifndef __APPLE__
        float ms[3];  // (game update / render thread / GPU per frame: runtime/nvn/vulkan/exec.c vk_pace_frame)
        renderer_frame_times(ms);
        if (ms[1] >= 0) {
            ImGui::SetWindowFontScale(0.6f);
            ImGui::TextDisabled("game %.1f  render %.1f", ms[0], ms[1]);
            if (ms[2] >= 0) ImGui::TextDisabled("GPU %.1f ms", ms[2]);
            ImGui::SetWindowFontScale(1.0f);
        }
#endif
        ImGui::End();
    }
    if (notice[0] && !open) {
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, 40 * scale), 0, ImVec2(0.5f, 0));
        ImGui::SetNextWindowBgAlpha(0.85f);
        ImGui::Begin("##notice", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing);
        ImGui::TextUnformatted(notice);
        ImGui::End();
    }

    if (open) {
        // dim the game behind the menu
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), io.DisplaySize, IM_COL32(0, 0, 0, 110));
        float w = fminf(io.DisplaySize.x * 0.9f, 1500 * scale), h = io.DisplaySize.y - 2 * 18 * scale;  // (all the height: a slim margin)
        ImGui::SetNextWindowPos(ImVec2(io.DisplaySize.x * 0.5f, io.DisplaySize.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSize(ImVec2(w, h), ImGuiCond_Always);
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));  // (drawn below: the panel has rounded corners)
        ImGui::Begin("##menu", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
        ImGui::PopStyleColor();
        ImFont *keep_big = g_font_big;  // (the window in the menu's font; header() uses g_font_big)
        g_font_big = g_menu_font_big;
        ImGui::PushFont(g_menu_font);
        // (B / Esc close it too. "Title screen" - rt_request_reboot(RT_REBOOT_TITLE) - is to find a new home; user
        // 2026-10-11.)
        if (menu_window_header(scale, g_font_big)) set_open(false);

        bool any_popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId), typing = ui_text_busy();  // (before the
        tabs_body(scale, true, NULL);                                                                          //  pages run)
        // B with nothing focused-deeper closes the menu (not the Esc / B that ends typing: typing is from the frame
        // before, so it's still true the frame a field lets go)
        if (!any_popup && !typing && !ui_text_busy() && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
            (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
            set_open(false);
        ImGui::PopFont();
        g_font_big = keep_big;
        ImGui::End();
        osk_draw(g_font_big, scale);  // (a text field activated with the controller)
    }

    if (kbd) keyboard_draw(io, scale);
    ImGui::Render();
    g_text_busy = open && ui_text_busy();
    ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)cmd);  // inside the window image's rendering
}
