// Button prompt icons for the controller in use (the Controls tab's "Button icons"). Super Mario Bros. 35 draws its
// prompts with the Switch's buttons: images in its layouts (k_tex below - round A / B / X / Y / + / -, L / R boxes,
// the left stick, the hold-to-confirm buttons with their rings, a strip of four in the courses), as BC3, BC5 or plain
// RGBA textures. As one is uploaded, runtime/nvn/vulkan/textures.c asks glyph_match whether it's one of them (by its
// contents: the table below, from the game's own files), and glyph_redraw has it drawn again (runtime/nvn/glyph_art.c:
// the game's own button, its symbol replaced) with what the player presses for that Switch button - through their
// bindings (runtime/hle/bindings.c): an Xbox controller's button, a PlayStation controller's, a Switch controller's
// (the game's own icon unless rebound), the key or mouse button. In the game's menus (not in play) A / B / X / Y are
// the face buttons labelled so (Face buttons: Labels), and Esc is B - as input.c takes them there. A label the same
// as the game's keeps the game's own letter. Auto follows whatever was used last.
// Nothing of the game's is changed: only the images it uploads.
#include <SDL3/SDL.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../glyphs.h"
#include "../hle.h"
#include "../input_bind.h"
#include "../nvn/glyph_art.h"
#include "../paths.h"
#include "../settings.h"

// The game's prompt icons. Super Mario Bros. 35 keeps them in each scene's footer layout (Parts.lyt/footer.lyt:
// footer_button_*), the same images in every scene, and the courses' button strip (game/mario35.lyt:
// game_guide_button00, A B X Y side by side). Each texture by the FNV-1a (64-bit) of its level 0 as uploaded (linear
// blocks / texels), its size and how it's stored, and the buttons in it: where (x, y, w, h: upright pixels), the
// shape, the Switch input it shows (BIND_*: a stick's own entry for its stick), and for a stick whether it's the press
// (1). Read from the game's layouts (2026-11-20). Left as they are: the Joy-Con-sideways icons (footer_button_joy_*:
// the game shows them for a single Joy-Con held sideways, which a PC controller never is).
typedef struct { uint64_t hash; uint8_t shape; int8_t input; int8_t extra; } GameIcon;
typedef struct { uint16_t x, y, w, h; uint8_t shape; int8_t input; int8_t extra; } IconCell;
typedef struct {
    uint64_t hash;
    uint16_t w, h;
    uint8_t codec, ncell;
    IconCell cell[4];
    const char *name;
} GameTex;
#define ONE(x0, y0, w0, h0, s, in) 1, {{x0, y0, w0, h0, s, in, 0}}
static const GameTex k_tex[] = {
    {0xeaaa6b9216a75730ull, 64, 64, GA_CODEC_BC3, ONE(0, 0, 64, 64, GA_CIRCLE, BIND_A), "footer_button_a"},
    {0xfce12d684681a126ull, 64, 64, GA_CODEC_BC3, ONE(0, 0, 64, 64, GA_CIRCLE, BIND_B), "footer_button_b"},
    {0x00dc79ed8d27b508ull, 64, 64, GA_CODEC_BC3, ONE(0, 0, 64, 64, GA_CIRCLE, BIND_X), "footer_button_x"},
    {0x60f5952cf9872143ull, 64, 64, GA_CODEC_BC3, ONE(0, 0, 64, 64, GA_CIRCLE, BIND_Y), "footer_button_y"},
    {0x83be341cbf5e0dd7ull, 64, 64, GA_CODEC_BC3, ONE(0, 0, 64, 64, GA_RECT, BIND_L), "footer_button_l"},
    {0xf0f838e95ac6893dull, 64, 64, GA_CODEC_BC3, ONE(0, 0, 64, 64, GA_RECT, BIND_R), "footer_button_r"},
    {0xe7d93334204cf5bcull, 64, 64, GA_CODEC_BC5, ONE(0, 0, 64, 64, GA_RECT, BIND_L), "footer_button_l2"},
    {0xd9d36911bd1b72dfull, 64, 64, GA_CODEC_BC5, ONE(0, 0, 64, 64, GA_RECT, BIND_R), "footer_button_r2"},
    {0x80f609671d2d658full, 64, 64, GA_CODEC_BC3, ONE(0, 0, 64, 64, GA_CIRCLE, BIND_PLUS), "footer_button_pl"},
    {0x795d1dee4b6e7e86ull, 64, 64, GA_CODEC_BC5, ONE(0, 0, 64, 64, GA_CIRCLE, BIND_PLUS), "footer_button_pl_gr"},
    {0x4a10878931eae37eull, 64, 64, GA_CODEC_BC5, ONE(0, 0, 64, 64, GA_CIRCLE, BIND_MINUS), "footer_button_mi"},
    {0x15f16e05aad62e22ull, 64, 80, GA_CODEC_BC3, ONE(0, 0, 64, 80, GA_STICK, BIND_LSTICK), "footer_button_lst"},
    {0xc73ca64f1d0746e5ull, 64, 80, GA_CODEC_BC5, ONE(0, 0, 64, 80, GA_STICK, BIND_LSTICK), "footer_button_lst_gray"},
    // the hold-to-confirm buttons (Course Practice's end: Main Menu, Repeat Course, Change Course), rings around them
    {0x67cf7e209b9a921cull, 80, 80, GA_CODEC_BC3, ONE(0, 0, 80, 80, GA_GAUGE, BIND_A), "footer_button_a_gage2"},
    {0x2156c98f68fecc0eull, 80, 80, GA_CODEC_BC5, ONE(0, 0, 80, 80, GA_GAUGE, BIND_A), "footer_button_a_gage3"},
    {0xfe4ddd8240e66a7dull, 160, 160, GA_CODEC_RGBA8, ONE(0, 0, 160, 160, GA_GAUGE, BIND_A), "footer_button_a_gage"},
    {0x55d20c1be0d967baull, 80, 80, GA_CODEC_BC3, ONE(0, 0, 80, 80, GA_GAUGE, BIND_B), "footer_button_b_gage2"},
    {0xfed912d5f277fa5aull, 80, 80, GA_CODEC_BC3, ONE(0, 0, 80, 80, GA_GAUGE, BIND_B), "footer_button_b_gage3"},
    {0x08154e4ee0980a74ull, 160, 160, GA_CODEC_RGBA8, ONE(0, 0, 160, 160, GA_GAUGE, BIND_B), "footer_button_b_gage"},
    {0x917a3d251fa629f3ull, 80, 80, GA_CODEC_BC3, ONE(0, 0, 80, 80, GA_GAUGE, BIND_X), "footer_button_x_gage2"},
    {0xaf2b34723288b552ull, 160, 160, GA_CODEC_RGBA8, ONE(0, 0, 160, 160, GA_GAUGE, BIND_X), "footer_button_x_gage"},
    // Options > Controls Setup > Buttons: its two choices drawn as pairs of buttons, their letters cut through
    // (main_option02a: Y and B, main_option02b: A and B)
    // (they show the courses' controls: on keys, the play bindings - Shift runs - not the menus' Esc: name "+play")
    {0x6a0b41c66047e78full, 248, 112, GA_CODEC_BC3, 2,
     {{2, 0, 56, 56, GA_CIRCLE, BIND_Y, 0}, {49, 56, 56, 56, GA_CIRCLE, BIND_B, 0}}, "main_option02a+play"},
    {0x78e9956dfec46242ull, 248, 112, GA_CODEC_BC3, 2,
     {{189, 0, 56, 56, GA_CIRCLE, BIND_A, 0}, {142, 56, 56, 56, GA_CIRCLE, BIND_B, 0}}, "main_option02b+play"},
    // the courses' strip: A, B, X, Y every 56 pixels (the item roulette's X)
    {0xd2f8651e6a248177ull, 216, 48, GA_CODEC_BC3, 4,
     {{0, 0, 48, 48, GA_CIRCLE, BIND_A, 0}, {56, 0, 48, 48, GA_CIRCLE, BIND_B, 0}, {112, 0, 48, 48, GA_CIRCLE, BIND_X, 0},
      {168, 0, 48, 48, GA_CIRCLE, BIND_Y, 0}},
     "game_guide_button00"},
};
#undef ONE
#define N_TEX ((int)(sizeof k_tex / sizeof *k_tex))

const char *const g_icons_names[ICONS_COUNT] = {"auto", "switch", "xbox", "playstation", "keyboard", "wii", "gamecube"};
static const char *const k_set_names[ICONS_COUNT] = {"", "Switch", "Xbox", "PlayStation", "keyboard", "Wii Remote", "GameCube"};

static int log_on(void) {  // LARECOMP_LOG_GLYPHS=1: the icons found and what they became
    static int on = -1;
    if (on < 0) on = getenv("LARECOMP_LOG_GLYPHS") ? 1 : 0;
    return on;
}

// ------------------------------------------------------------------ which set, by what was used last
static _Atomic int g_dev = -1;            // GLYPH_DEV_*, -1: nothing used yet
static _Atomic uint32_t g_gen = 1;
static _Atomic int g_set = ICONS_SWITCH;  // the set shown (Auto resolved)

void glyphs_note_device(int dev) { g_dev = dev; }
int glyphs_last_device(void) { return g_dev; }

// A controller's set: its family's (bindings.c: Xbox, PlayStation); of the rest, a Switch controller keeps the
// game's own, and an unnamed one (most PC pads) is shown as an Xbox controller
static int pad_set(void) {
    extern int input_pad_family(void), input_pad_type(void);  // runtime/hle/input.c
    if (bind_gamecube_active()) return ICONS_GAMECUBE;  // (the GameCube layout: bindings.c)
    int f = input_pad_family(), t = input_pad_type();
    if (f == 1) return ICONS_XBOX;
    if (f == 2) return ICONS_PLAYSTATION;
    if (t < 0) return ICONS_SWITCH;  // (LARECOMP_PAD_TYPE=nintendo, or none)
    return t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_PRO || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_LEFT ||
           t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT || t == SDL_GAMEPAD_TYPE_NINTENDO_SWITCH_JOYCON_PAIR
               ? ICONS_SWITCH : ICONS_XBOX;
}

static int resolve_set(void) {
    int s = g_settings.button_icons;
    if (s > ICONS_AUTO && s < ICONS_COUNT) return s;
    extern int input_pad_type(void);
    int d = g_dev;
    if (d < 0) d = input_pad_type() >= 0 ? GLYPH_DEV_PAD : GLYPH_DEV_KEYS;  // (nothing pressed yet: a controller if one is there)
    return d == GLYPH_DEV_KEYS ? ICONS_KEYBOARD : d == GLYPH_DEV_WII ? ICONS_WII : pad_set();
}

int glyphs_current(void) { return g_set; }
uint32_t glyph_generation(void) { return g_gen; }

// What each Switch button is pressed with now (glyphs_frame), on a controller and with keys: its binding - but in
// the game's menus (game_in_play false: runtime/hle/input.c's menu face buttons and menu keys) A / B / X / Y are the
// controller's face buttons labelled so (bind_label_host; Face buttons: Labels), and a button a menu key means shows
// that key (Enter A, Esc B, Delete Minus, Q / E the pause screen's pages - L / R -, the arrows the d-pad: issue #32, Shift / F were
// shown for the pages); of the rest, one whose key means another button there (Space: A) shows none (the game's own).
// The game's paused messages (an item's "acquired" text: game_message_screen) count as play: their text says what
// to press in play ("Press [Y] to activate Morph Ball mode" showed the button labelled Y - a PlayStation controller's
// triangle - where morphing is the left button, square; issue #52). input.c lets the A-labelled button confirm there too.
static int16_t g_pad_now[BIND_PAD_COUNT], g_key_now[BIND_PAD_COUNT], g_mod_now[BIND_PAD_COUNT][BIND_MODS];
static _Atomic bool g_now_set;  // (before the first glyphs_frame an icon stays the game's; that frame redraws it)

void glyphs_frame(void) {  // what the icons depend on: the set, the bindings, menu or play; changed -> redraw
    extern bool game_in_play(void), game_message_screen(void);  // runtime/hle/game.c
    extern int input_menu_key(int sc);  // runtime/hle/input.c
    static uint64_t sig;
    int set = resolve_set();
    bool menu = !game_in_play() && !game_message_screen();
    static int menu_for[BIND_PAD_COUNT];  // the first menu key meaning each button (Enter before Space: their scancodes)
    static bool menu_for_set;
    if (!menu_for_set) {
        menu_for_set = true;
        for (int sc = SDL_SCANCODE_COUNT - 1; sc > 0; sc--)
            if (input_menu_key(sc) >= 0 && input_menu_key(sc) < BIND_PAD_COUNT) menu_for[input_menu_key(sc)] = sc;
    }
    // A and B: the keyboard's Menus: accept / back bindings (Space / Left Alt by default), as they are now
    for (int i = 0; i < 2; i++) {
        int k = g_bind_key[i ? BIND_MENU_BACK : BIND_MENU_ACCEPT];
        if (k > 0 && k < SDL_SCANCODE_COUNT) menu_for[i ? BIND_B : BIND_A] = k;
    }
    int16_t pad_now[BIND_PAD_COUNT], key_now[BIND_PAD_COUNT], mod_now[BIND_PAD_COUNT][BIND_MODS] = {{0}};
    extern int playpad_host_for(int sw);  // runtime/hle/playpad.c
    for (int i = 0; i < BIND_PAD_COUNT; i++) {
        pad_now[i] = menu && (g_settings.face_buttons == FACE_LABELS || bind_gamecube_active()) && i <= BIND_Y
                         ? (int16_t)bind_label_host(i) : g_bind_pad[i];
        // in play, the Controls page's diamond (the face buttons' Jump / Run / Item): the face button doing what this
        // one does - or, none of them doing it, a binding that isn't a face button (none: "?")
        int ph = !menu && !bind_gamecube_active() ? playpad_host_for(i) : -2;
        if (ph >= 0) pad_now[i] = (int16_t)ph;
        else if (ph == -1 && g_bind_pad[i] >= 0 && g_bind_pad[i] <= SDL_GAMEPAD_BUTTON_NORTH) pad_now[i] = -1;
        int k = g_bind_key[i];
        if (menu && menu_for[i]) k = menu_for[i];
        else if (menu && input_menu_key(k) >= 0) k = 0;  // (none: the game's own icon)
        else memcpy(mod_now[i], g_bind_key_mod[i], sizeof mod_now[i]);  // (a combo: E + 1)
        key_now[i] = (int16_t)k;
    }
    uint64_t h = 0xcbf29ce484222325ull;
#define MIX(v) (h = (h ^ (uint64_t)(v)) * 0x100000001b3ull)
    MIX(set);
    for (int i = 0; i < BIND_PAD_COUNT; i++) MIX(pad_now[i]), MIX(key_now[i]), MIX(mod_now[i][0]), MIX(mod_now[i][1]);
    for (int i = BIND_PAD_COUNT; i < BIND_KEY_COUNT; i++) MIX(g_bind_key[i]), MIX(g_bind_key_mod[i][0]), MIX(g_bind_key_mod[i][1]);
#undef MIX
    static int logged = -1;  // (the play log says which set is shown, as it changes: bug reports)
    if (set != logged) {
        LOG("[glyphs] button icons: %s (setting %s, last used %s)\n", k_set_names[set],
            g_icons_names[g_settings.button_icons >= 0 && g_settings.button_icons < ICONS_COUNT ? g_settings.button_icons : 0],
            g_dev == GLYPH_DEV_KEYS ? "keys" : g_dev == GLYPH_DEV_WII ? "Wii Remote" : g_dev == GLYPH_DEV_PAD ? "controller" : "nothing");
        logged = set;
    }
    if (h != sig) {
        if (sig && log_on()) LOG("[glyphs] button icons: %s%s\n", k_set_names[set], menu ? " (menus)" : "");
        sig = h;
        g_set = set;
        memcpy(g_pad_now, pad_now, sizeof pad_now);
        memcpy(g_key_now, key_now, sizeof key_now);
        memcpy(g_mod_now, mod_now, sizeof mod_now);
        g_now_set = true;
        g_gen++;
    }
}

// ------------------------------------------------------------------ what to draw
static void text(GaSpec *s, const char *t) { s->sym = GS_TEXT; snprintf(s->text, sizeof s->text, "%s", t); }

// a controller button (an SDL_GamepadButton or a trigger) in a set's own marks
static void pad_symbol(GaSpec *s, int host, int set) {
    if (set == ICONS_GAMECUBE) switch (host) {  // (SDL's positions on a GameCube controller: bindings.c; its L / R
                                                 // as triggers or their clicks alike; Switch 2's ZL, Home, Capture, C)
    case SDL_GAMEPAD_BUTTON_SOUTH: text(s, "A"); return;
    case SDL_GAMEPAD_BUTTON_EAST: text(s, "X"); return;
    case SDL_GAMEPAD_BUTTON_WEST: text(s, "B"); return;
    case SDL_GAMEPAD_BUTTON_NORTH: text(s, "Y"); return;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: text(s, "Z"); return;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: text(s, "ZL"); return;
    case SDL_GAMEPAD_BUTTON_START: text(s, "Start"); return;
    case SDL_GAMEPAD_BUTTON_MISC3: case PADB_LTRIGGER: text(s, "L"); return;
    case SDL_GAMEPAD_BUTTON_MISC4: case PADB_RTRIGGER: text(s, "R"); return;
    case SDL_GAMEPAD_BUTTON_MISC2: text(s, "C"); return;
    case SDL_GAMEPAD_BUTTON_MISC1: text(s, "Cap"); return;
    case SDL_GAMEPAD_BUTTON_GUIDE: text(s, "Home"); return;
    default: break;  // (the d-pad: as any controller's)
    }
    switch (host) {
    case SDL_GAMEPAD_BUTTON_SOUTH: if (set == ICONS_PLAYSTATION) s->sym = GS_CROSS; else text(s, set == ICONS_XBOX ? "A" : "B"); return;
    case SDL_GAMEPAD_BUTTON_EAST: if (set == ICONS_PLAYSTATION) s->sym = GS_RING; else text(s, set == ICONS_XBOX ? "B" : "A"); return;
    case SDL_GAMEPAD_BUTTON_WEST: if (set == ICONS_PLAYSTATION) s->sym = GS_SQUARE; else text(s, set == ICONS_XBOX ? "X" : "Y"); return;
    case SDL_GAMEPAD_BUTTON_NORTH: if (set == ICONS_PLAYSTATION) s->sym = GS_TRIANGLE; else text(s, set == ICONS_XBOX ? "Y" : "X"); return;
    case SDL_GAMEPAD_BUTTON_BACK: if (set == ICONS_SWITCH) text(s, "-"); else s->sym = set == ICONS_XBOX ? GS_VIEW : GS_SHARE; return;
    case SDL_GAMEPAD_BUTTON_START: if (set == ICONS_SWITCH) text(s, "+"); else s->sym = GS_MENU; return;
    case SDL_GAMEPAD_BUTTON_GUIDE: text(s, set == ICONS_PLAYSTATION ? "PS" : "Home"); return;
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: text(s, set == ICONS_PLAYSTATION ? "L3" : "LS"); return;
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: text(s, set == ICONS_PLAYSTATION ? "R3" : "RS"); return;
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: text(s, set == ICONS_PLAYSTATION ? "L1" : set == ICONS_XBOX ? "LB" : "L"); return;
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: text(s, set == ICONS_PLAYSTATION ? "R1" : set == ICONS_XBOX ? "RB" : "R"); return;
    case PADB_LTRIGGER: text(s, set == ICONS_PLAYSTATION ? "L2" : set == ICONS_XBOX ? "LT" : "ZL"); return;
    case PADB_RTRIGGER: text(s, set == ICONS_PLAYSTATION ? "R2" : set == ICONS_XBOX ? "RT" : "ZR"); return;
    case SDL_GAMEPAD_BUTTON_DPAD_UP: s->sym = GS_DPAD, s->dir = GD_UP; return;
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: s->sym = GS_DPAD, s->dir = GD_DOWN; return;
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: s->sym = GS_DPAD, s->dir = GD_LEFT; return;
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: s->sym = GS_DPAD, s->dir = GD_RIGHT; return;
    case SDL_GAMEPAD_BUTTON_MISC1: text(s, set == ICONS_PLAYSTATION ? "Mic" : set == ICONS_XBOX ? "Shr" : "Cap"); return;
    case SDL_GAMEPAD_BUTTON_TOUCHPAD: text(s, "Pad"); return;
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1: text(s, "P1"); return;
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE1: text(s, "P3"); return;
    case SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2: text(s, "P2"); return;
    case SDL_GAMEPAD_BUTTON_LEFT_PADDLE2: text(s, "P4"); return;
    default: text(s, "?"); return;
    }
}

// a key's label as short as a key's top has room for
static void key_label(char *out, size_t n, int sc) {
    static const struct { int sc; const char *t; } names[] = {
        {SDL_SCANCODE_RETURN, "Enter"}, {SDL_SCANCODE_SPACE, "Space"}, {SDL_SCANCODE_ESCAPE, "Esc"},
        {SDL_SCANCODE_TAB, "Tab"}, {SDL_SCANCODE_BACKSPACE, "Bksp"}, {SDL_SCANCODE_LSHIFT, "Shift"},
        {SDL_SCANCODE_RSHIFT, "Shift"}, {SDL_SCANCODE_LCTRL, "Ctrl"}, {SDL_SCANCODE_RCTRL, "Ctrl"},
        {SDL_SCANCODE_LALT, "Alt"}, {SDL_SCANCODE_RALT, "Alt"}, {SDL_SCANCODE_LGUI, "Win"}, {SDL_SCANCODE_RGUI, "Win"},
        {SDL_SCANCODE_CAPSLOCK, "Caps"}, {SDL_SCANCODE_DELETE, "Del"}, {SDL_SCANCODE_INSERT, "Ins"},
        {SDL_SCANCODE_HOME, "Home"}, {SDL_SCANCODE_END, "End"}, {SDL_SCANCODE_PAGEUP, "PgUp"},
        {SDL_SCANCODE_PAGEDOWN, "PgDn"}, {SDL_SCANCODE_KP_ENTER, "Ent"}, {SDL_SCANCODE_GRAVE, "`"},
        {SDL_SCANCODE_PRINTSCREEN, "PrtSc"}, {SDL_SCANCODE_SCROLLLOCK, "ScrLk"}, {SDL_SCANCODE_PAUSE, "Pause"},
        {SDL_SCANCODE_NUMLOCKCLEAR, "Num"}, {SDL_SCANCODE_MENU, "Menu"},
    };
    for (size_t i = 0; i < sizeof names / sizeof *names; i++)
        if (names[i].sc == sc) { snprintf(out, n, "%s", names[i].t); return; }
    const char *nm = SDL_GetScancodeName((SDL_Scancode)sc);
    if (!nm || !*nm) { snprintf(out, n, "?"); return; }
    if (!strncmp(nm, "Keypad ", 7)) { snprintf(out, n, "KP%s", nm + 7); return; }  // "Keypad 1" -> "KP1"
    snprintf(out, n, "%s", nm);
}

// a key in a combo's label: at most `max` characters
static void short_label(char *out, size_t n, int key, int max) {
    static const struct { int k; const char *t; } names[] = {
        {BIND_MOUSE_LEFT, "LMB"}, {BIND_MOUSE_RIGHT, "RMB"}, {BIND_MOUSE_MIDDLE, "MMB"}, {BIND_MOUSE_X1, "M4"},
        {BIND_MOUSE_X2, "M5"}, {BIND_WHEEL_UP, "WhU"}, {BIND_WHEEL_DOWN, "WhD"}, {SDL_SCANCODE_UP, "^"},
        {SDL_SCANCODE_DOWN, "v"}, {SDL_SCANCODE_LEFT, "<"}, {SDL_SCANCODE_RIGHT, ">"}, {SDL_SCANCODE_LSHIFT, "Sh"},
        {SDL_SCANCODE_RSHIFT, "Sh"}, {SDL_SCANCODE_LCTRL, "Ctl"}, {SDL_SCANCODE_RCTRL, "Ctl"}, {SDL_SCANCODE_SPACE, "Spc"},
        {SDL_SCANCODE_RETURN, "Ent"},
    };
    char l[16] = "?";
    bool named = false;
    for (size_t i = 0; i < sizeof names / sizeof *names && !named; i++)
        if (names[i].k == key) snprintf(l, sizeof l, "%s", names[i].t), named = true;
    if (!named && key > 0 && key < SDL_SCANCODE_COUNT) key_label(l, sizeof l, key);
    snprintf(out, n, "%.*s", max, l);
}

// a combo (the keys held, then `key`) on one key's top: "E+1", "Sh+F" - the held keys cut to one character if the
// whole is too long ("C+S+1")
static void combo_label(char *out, size_t n, int key, const int16_t *mods) {
    for (int pass = 0; pass < 2; pass++) {
        size_t at = 0;
        char l[16];
        for (int m = 0; m < BIND_MODS; m++)
            if (mods[m]) short_label(l, sizeof l, mods[m], pass ? 1 : 3), at += (size_t)snprintf(out + at, at < n ? n - at : 0, "%s+", l);
        short_label(l, sizeof l, key, 3);
        at += (size_t)snprintf(out + at, at < n ? n - at : 0, "%s", l);
        if (at < n) return;
    }
}

// a key or mouse button (a keyboard binding value), with the keys held with it (mods: a combo, or NULL): false if
// none is bound
static bool key_symbol(GaSpec *s, int key, const int16_t *mods) {
    if (key > 0 && mods && mods[0]) {
        s->sym = GS_KEY;
        combo_label(s->text, sizeof s->text, key, mods);
        return true;
    }
    switch (key) {
    case 0: return false;
    case BIND_MOUSE_LEFT: s->sym = GS_MOUSE, s->dir = GM_LEFT; return true;
    case BIND_MOUSE_RIGHT: s->sym = GS_MOUSE, s->dir = GM_RIGHT; return true;
    case BIND_MOUSE_MIDDLE: s->sym = GS_MOUSE, s->dir = GM_MIDDLE; return true;
    case BIND_WHEEL_UP: s->sym = GS_MOUSE, s->dir = GM_WHEEL_UP; return true;
    case BIND_WHEEL_DOWN: s->sym = GS_MOUSE, s->dir = GM_WHEEL_DOWN; return true;
    case BIND_MOUSE_X1: s->sym = GS_KEY, snprintf(s->text, sizeof s->text, "M4"); return true;
    case BIND_MOUSE_X2: s->sym = GS_KEY, snprintf(s->text, sizeof s->text, "M5"); return true;
    case SDL_SCANCODE_UP: s->sym = GS_ARROW_KEY, s->dir = GD_UP; return true;
    case SDL_SCANCODE_DOWN: s->sym = GS_ARROW_KEY, s->dir = GD_DOWN; return true;
    case SDL_SCANCODE_LEFT: s->sym = GS_ARROW_KEY, s->dir = GD_LEFT; return true;
    case SDL_SCANCODE_RIGHT: s->sym = GS_ARROW_KEY, s->dir = GD_RIGHT; return true;
    default:
        if (key < 0 || key >= SDL_SCANCODE_COUNT) return false;
        s->sym = GS_KEY;
        key_label(s->text, sizeof s->text, key);
        return true;
    }
}

// four keys standing in for a stick or the d-pad (labels: one or two chars; the arrow keys "^" "v" "<" ">", drawn as
// arrows): up, left, down, right
// (a combo's key: the first held key's first character before it, "E1" for E + 1)
static void keys4_of(GaSpec *s, const int k[4], const int16_t *const mods[4]) {
    s->sym = GS_KEYS4;
    for (int i = 0; i < 4; i++) {
        char l[16];
        if (k[i] > 0 && mods[i] && mods[i][0]) {
            char m[4];
            short_label(m, sizeof m, mods[i][0], 1);
            short_label(l + 1, sizeof l - 1, k[i], 1);
            l[0] = m[0];
        } else if (k[i] == SDL_SCANCODE_UP || k[i] == SDL_SCANCODE_DOWN || k[i] == SDL_SCANCODE_LEFT || k[i] == SDL_SCANCODE_RIGHT)
            snprintf(l, sizeof l, "%s", k[i] == SDL_SCANCODE_UP ? "^" : k[i] == SDL_SCANCODE_DOWN ? "v" : k[i] == SDL_SCANCODE_LEFT ? "<" : ">");
        else if (k[i] > 0 && k[i] < SDL_SCANCODE_COUNT) key_label(l, sizeof l, k[i]);
        else snprintf(l, sizeof l, " ");
        snprintf(s->keys[i], sizeof s->keys[i], "%.2s", l);
    }
}
static void keys4(GaSpec *s, int up, int left, int down, int right) {  // (a stick's four bindings)
    const int k[4] = {g_bind_key[up], g_bind_key[left], g_bind_key[down], g_bind_key[right]};
    const int16_t *const m[4] = {g_bind_key_mod[up], g_bind_key_mod[left], g_bind_key_mod[down], g_bind_key_mod[right]};
    keys4_of(s, k, m);
}

// The icon's own label in the Switch set, to tell whether a Switch controller's icon would change at all
static const char *const k_switch_label[BIND_PAD_COUNT] = {"A", "B", "X", "Y", "LS", "RS", "L", "R", "ZL", "ZR", "+", "-"};

// What icon `ic` becomes in `set`; false: the game's own stays
static bool icon_spec(const GameIcon *ic, int set, GaSpec *s) {
    memset(s, 0, sizeof *s);
    // the sticks are the sticks on every controller; with keys, the four keys that stand in for one (the right
    // stick's, the arrows by default, rather than the mouse: its prompts are in menus - the map -, where the mouse
    // is let go)
    if (ic->shape == GA_STICK) {
        if (set != ICONS_KEYBOARD) return false;
        if (ic->extra == 1) return key_symbol(s, g_key_now[ic->input], g_mod_now[ic->input]);  // (pressing it in)
        if (ic->input == BIND_LSTICK) keys4(s, BIND_LS_UP, BIND_LS_LEFT, BIND_LS_DOWN, BIND_LS_RIGHT);
        else keys4(s, BIND_RS_UP, BIND_RS_LEFT, BIND_RS_DOWN, BIND_RS_RIGHT);
        return true;
    }
    if (ic->shape == GA_DOTS && ic->extra < 0) {  // the d-pad as a whole: its four keys, or a d-pad
        if (set == ICONS_SWITCH) return false;
        if (set == ICONS_KEYBOARD) {
            const int k[4] = {g_key_now[BIND_UP], g_key_now[BIND_LEFT], g_key_now[BIND_DOWN], g_key_now[BIND_RIGHT]};
            const int16_t *const m[4] = {g_mod_now[BIND_UP], g_mod_now[BIND_LEFT], g_mod_now[BIND_DOWN], g_mod_now[BIND_RIGHT]};
            keys4_of(s, k, m);
            return true;
        }
        s->sym = GS_DPAD, s->dir = -1;  // (no arm lit)
        return true;
    }
    if (set == ICONS_KEYBOARD) return key_symbol(s, g_key_now[ic->input], g_mod_now[ic->input]);
    if (set == ICONS_WII) {  // (input.c wiimote_buttons: + = X, 2 = Plus, 1 = Minus, C = Y, Z = ZL; A, B and the
                             // d-pad are themselves; L, R and ZR have nothing)
        if (ic->shape == GA_DOTS) { s->sym = GS_DPAD, s->dir = ic->extra; return true; }  // (the remote's cross)
        const char *w = ic->input == BIND_X ? "+" : ic->input == BIND_Y ? "C" : ic->input == BIND_ZL ? "Z" :
                        ic->input == BIND_A ? "A" : ic->input == BIND_B ? "B" : ic->input == BIND_PLUS ? "2" :
                        ic->input == BIND_MINUS ? "1" : NULL;
        if (!w || !strcmp(w, k_switch_label[ic->input])) return false;
        text(s, w);
        return true;
    }
    int host = g_pad_now[ic->input];
    if (ic->shape == GA_DOTS) {  // the d-pad as a Joy-Con's four buttons, the one meant lit
        int dir = host == SDL_GAMEPAD_BUTTON_DPAD_UP ? GD_UP : host == SDL_GAMEPAD_BUTTON_DPAD_DOWN ? GD_DOWN :
                  host == SDL_GAMEPAD_BUTTON_DPAD_LEFT ? GD_LEFT : host == SDL_GAMEPAD_BUTTON_DPAD_RIGHT ? GD_RIGHT : -1;
        if (set == ICONS_SWITCH && dir >= 0) {  // (rebound to another direction: that one lit)
            if (dir == ic->extra) return false;
            s->sym = GS_DOT, s->dir = dir;
            return true;
        }
        pad_symbol(s, host, set);  // (an Xbox / PlayStation d-pad, or the button it's bound to)
        return true;
    }
    pad_symbol(s, host, set);
    // (the same label as the game's - an Xbox controller's A / B / X / Y in menus: the game's own letter stays)
    if (s->sym == GS_TEXT && !strcmp(s->text, k_switch_label[ic->input])) return false;
    return true;
}

// ------------------------------------------------------------------ the textures
static uint64_t fnv(const uint8_t *p, uint64_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint64_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// The sizes the game's prompt icons come in (runtime/nvn/vulkan/textures.c fills these at once, not on its fill
// threads: the check reads them right away)
bool glyph_candidate(uint32_t w, uint32_t h) {
    for (int i = 0; i < N_TEX; i++)
        if (k_tex[i].w == w && k_tex[i].h == h) return true;
    return false;
}

int glyph_match(uint32_t w, uint32_t h, uint32_t format, uint32_t levels, const uint8_t *lin, uint64_t size) {
    (void)levels;
    if (!glyph_candidate(w, h)) return -1;
    uint64_t f = fnv(lin, size);
    for (int i = 0; i < N_TEX; i++)
        if (k_tex[i].hash == f && k_tex[i].w == w && k_tex[i].h == h) {
            static bool told;
            if (!told || log_on()) LOG("[glyphs] the game's button icon %s found%s\n", k_tex[i].name,
                                       told ? "" : " (its prompts follow the controller in use)");
            told = true;
            return i;
        }
    if (log_on()) LOG("[glyphs] a %u x %u image (format %#x) that isn't a known button icon: %016llx\n", w, h, format,
                      (unsigned long long)f);
    return -1;
}

static const uint8_t *font(void) {  // Rubik SemiBold (the menus' font, shipped with bros35)
    static uint8_t *data;
    static bool tried;
    if (tried) return data;
    tried = true;
    char path[1024];
    if (!rt_resource("Rubik-SemiBold.ttf", "third_party/fonts/Rubik/Rubik-SemiBold.ttf", path, sizeof path)) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = malloc(n > 0 ? (size_t)n : 1);
    if (n <= 0 || fread(data, 1, (size_t)n, f) != (size_t)n) free(data), data = NULL;
    fclose(f);
    if (!data) LOG("[glyphs] can't read %s: button icons drawn without labels\n", path);
    return data;
}

bool glyph_redraw(int id, uint8_t *lin, uint32_t w, uint32_t h) {
    if (id < 0 || id >= N_TEX || !g_now_set) return false;
    const GameTex *t = &k_tex[id];
    if (w != t->w || h != t->h) return false;
    int set = g_set;
    bool any = false;
    for (int i = 0; i < t->ncell; i++) {
        const IconCell *c = &t->cell[i];
        GameIcon ic = {t->hash, c->shape, c->input, c->extra};
        GaSpec s;
        if (set == ICONS_KEYBOARD && strstr(t->name, "+play")) {  // (the play binding, whatever the menus' key)
            memset(&s, 0, sizeof s);
            if (!key_symbol(&s, g_bind_key[c->input], g_bind_key_mod[c->input])) continue;
        } else if (!icon_spec(&ic, set, &s)) continue;
        bool done = glyph_art_render_rect(lin, (int)w, (int)h, t->codec, false, c->x, c->y, c->w, c->h, c->shape, c->extra,
                                          &s, font());
        any |= done;
        if (log_on()) LOG("[glyphs] %s (%s) %s for %s: symbol %d %s\n", t->name, bind_input_name(c->input),
                          done ? "drawn" : "left", k_set_names[set], s.sym, s.sym == GS_TEXT || s.sym == GS_KEY ? s.text : "");
    }
    return any;
}
