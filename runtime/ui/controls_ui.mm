// Control remapping editor (runtime/input_bind.h), shared by the in-game menu's Controls tab (menu.mm) and the start
// screen's Controls page (launcher.mm): a table of Switch inputs with the controller button and the keys bound to
// each. Select a binding, then press the new button (5 s without one cancels), or hold the new key or keys (a combo:
// E + 1) until the 5 s countdown ends; Esc cancels; a button / keys already in use swap over; right-click puts one
// back to its default. Drawn in whichever ImGui context is current.
#include <SDL3/SDL.h>
#include <stdio.h>
#include <string.h>

#include "imgui.h"
#include "theme.h"

extern "C" {
#include "../glyphs.h"
#include "../input_bind.h"
#include "../settings.h"
SDL_Gamepad *input_gamepad(void);  // runtime/hle/input.c: the controller played with
bool playpad_active(void);         // runtime/hle/playpad.c: the face buttons in a course
int playpad_effective(int f);
void playpad_log(const char *why);
}

// ---- In a course: the face buttons' diamond (user 2026-11-27: "create a diamond pattern setup representing the
// controller's button layout. the user should be able to set what they want to be run and jump"). Four buttons placed
// as on the controller, each showing that controller's mark and what it does in a course: Jump, Run, Item roulette or
// Nothing (runtime/hle/playpad.c). Selecting one (A, Enter, a click) steps it to the next; right-click steps back.
// Until one is changed they're the game's layout (the bindings, by position as on a Switch); the first change keeps the
// other three as they were. Menus aren't touched: Face buttons says what accepts and goes back there.

// a face button's mark, as the controller has it (f: SDL south / east / west / north), in a dark disc
static void face_mark(ImDrawList *dl, ImVec2 c, float r, int fam, int f) {
    dl->AddCircleFilled(c, r, IM_COL32(14, 16, 30, 255), 32);
    dl->AddCircle(c, r, theme::u32(theme::mp_line, 0.85f), 32, r * 0.09f);
    float s = r * 0.48f, t = r * 0.13f;
    if (fam == 2) {  // PlayStation: cross, circle, square, triangle in their colors
        static const ImU32 col[4] = {IM_COL32(124, 178, 232, 255), IM_COL32(255, 102, 106, 255),
                                     IM_COL32(232, 152, 208, 255), IM_COL32(64, 216, 178, 255)};
        if (f == 0) {
            dl->AddLine(ImVec2(c.x - s, c.y - s), ImVec2(c.x + s, c.y + s), col[0], t);
            dl->AddLine(ImVec2(c.x - s, c.y + s), ImVec2(c.x + s, c.y - s), col[0], t);
        } else if (f == 1) dl->AddCircle(c, s * 1.05f, col[1], 32, t);
        else if (f == 2) dl->AddRect(ImVec2(c.x - s * 0.9f, c.y - s * 0.9f), ImVec2(c.x + s * 0.9f, c.y + s * 0.9f), col[2], 0, 0, t);
        else dl->AddTriangle(ImVec2(c.x, c.y - s * 1.05f), ImVec2(c.x - s * 1.05f, c.y + s * 0.75f),
                             ImVec2(c.x + s * 1.05f, c.y + s * 0.75f), col[3], t);
        return;
    }
    // letters: Xbox A / B / X / Y bottom / right / left / top in their colors; a Switch controller's B / A / Y / X;
    // a GameCube controller's A / X / B / Y
    static const char *const letters[4][4] = {{"B", "A", "Y", "X"}, {"A", "B", "X", "Y"}, {"", "", "", ""}, {"A", "X", "B", "Y"}};
    static const ImU32 xbox[4] = {IM_COL32(110, 200, 70, 255), IM_COL32(236, 72, 64, 255), IM_COL32(70, 140, 240, 255),
                                  IM_COL32(246, 196, 40, 255)};
    static const ImU32 gc[4] = {IM_COL32(60, 200, 150, 255), IM_COL32(220, 220, 228, 255), IM_COL32(236, 72, 64, 255),
                                IM_COL32(220, 220, 228, 255)};
    const char *l = letters[fam >= 0 && fam < 4 ? fam : 1][f];
    ImU32 col = fam == 1 ? xbox[f] : fam == 3 ? gc[f] : IM_COL32(240, 240, 246, 255);
    ImFont *font = ImGui::GetFont();
    float size = r * 1.25f;
    ImVec2 ts = font->CalcTextSizeA(size, FLT_MAX, 0, l);
    dl->AddText(font, size, ImVec2(c.x - ts.x * 0.5f, c.y - ts.y * 0.5f), col, l);
}

static void play_diamond_draw(int fam) {
    static const char *const act[PLAY_FACE_COUNT] = {"", "Jump", "Run", "Item roulette", "Nothing"};
    static const char *const where[4] = {"bottom", "right", "left", "top"};
    float fs = ImGui::GetFontSize(), h = fs * 1.9f, w = h + ImGui::CalcTextSize("Item roulette").x + fs * 1.2f,
          gx = fs * 0.5f, gy = fs * 0.35f;
    ImGui::AlignTextToFramePadding();
    ImGui::TextColored(theme::mp_text_dim, "In a course: the face buttons");
    ImGui::SameLine();
    ImGui::BeginDisabled(!playpad_active());
    if (ImGui::Button("The game's layout##play_reset")) {
        for (int f = 0; f < 4; f++) g_settings.play_face[f] = PLAY_FACE_GAME;
        settings_save();
        playpad_log("the game's layout again");
    }
    ImGui::EndDisabled();
    // (left, middle, right columns; top, middle, bottom rows: south bottom-middle, east middle-right, west
    // middle-left, north top-middle)
    static const int col[4] = {1, 2, 0, 1}, row[4] = {2, 1, 1, 0};
    ImVec2 o = ImGui::GetCursorScreenPos();
    o.x += fs * 0.5f;
    ImDrawList *dl = ImGui::GetWindowDrawList();
    int changed = -1, step = 0;
    static const int order[4] = {3, 2, 1, 0};  // (top first, then left, right, bottom: the order the d-pad reaches them)
    for (int i = 0; i < 4; i++) {
        int f = order[i];
        ImVec2 a(o.x + col[f] * (w + gx), o.y + row[f] * (h + gy));
        ImGui::SetCursorScreenPos(a);
        char id[24];
        snprintf(id, sizeof id, "##play_face%d", f);
        if (ImGui::Button(id, ImVec2(w, h))) changed = f, step = 1;
        if (ImGui::IsItemClicked(ImGuiMouseButton_Right)) changed = f, step = -1;
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("The %s button in a course. Select: the next action; right-click: the one before.", where[f]);
        float r = h * 0.36f;
        ImVec2 c(a.x + h * 0.5f, a.y + h * 0.5f);
        face_mark(dl, c, r, fam, f);
        int e = playpad_effective(f);
        const char *t = act[e > 0 && e < PLAY_FACE_COUNT ? e : PLAY_FACE_NONE];
        ImVec2 ts = ImGui::CalcTextSize(t);
        ImU32 tc = theme::u32(e == PLAY_FACE_NONE ? theme::text_dim : g_settings.play_face[f] != PLAY_FACE_GAME ?
                                  theme::accent : theme::text);
        dl->AddText(ImVec2(a.x + h * 0.98f, a.y + (h - ts.y) * 0.5f), tc, t);
    }
    ImGui::SetCursorScreenPos(ImVec2(o.x - fs * 0.5f, o.y + 3 * h + 2 * gy + fs * 0.3f));
    if (changed >= 0) {
        if (!playpad_active())  // (the first change: the others keep what they do now)
            for (int f = 0; f < 4; f++) g_settings.play_face[f] = playpad_effective(f);
        int a = g_settings.play_face[changed];
        if (a <= PLAY_FACE_GAME || a >= PLAY_FACE_COUNT) a = playpad_effective(changed);
        a += step;
        if (a >= PLAY_FACE_COUNT) a = PLAY_FACE_JUMP;
        if (a <= PLAY_FACE_GAME) a = PLAY_FACE_COUNT - 1;
        g_settings.play_face[changed] = a;
        settings_save();
        playpad_log("changed");
    }
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("What each face button does in a course - a 35-Player Battle or Course Practice: Jump, Run "
                        "(also throws fireballs), Item roulette (spends 20 coins) or Nothing. Jump and Run are the "
                        "buttons the game's own options have for them. %s Menus aren't changed: Face buttons below "
                        "says which button accepts and which goes back there.",
                        playpad_active() ? "Changed from the game's layout (gold)." :
                                           "Now the game's layout, as on a Switch controller.");
    ImGui::PopTextWrapPos();
    ImGui::Spacing();
}

static const char *keys_name(const int *k, int n, char *buf, size_t size) {  // "E + 1"
    size_t at = 0;
    buf[0] = 0;
    for (int i = 0; i < n && at < size; i++) at += (size_t)snprintf(buf + at, size - at, "%s%s", i ? " + " : "", bind_key_label(k[i]));
    return buf;
}

static bool same_keys(int a, int b) {  // two keyboard bindings on the same keys, in any order
    int ka[BIND_COMBO], kb[BIND_COMBO], na = bind_key_combo(a, ka), nb = bind_key_combo(b, kb);
    if (!na || na != nb) return false;
    for (int i = 0; i < na; i++) {
        bool found = false;
        for (int j = 0; j < nb; j++) found |= ka[i] == kb[j];
        if (!found) return false;
    }
    return true;
}

static void cell(int dev, int slot, int fam, int cap_dev, int cap_slot, int ms_left) {
    char lbl[160], keys[96];
    bool waiting = cap_dev == dev && cap_slot == slot;
    int secs = (ms_left + 999) / 1000;
    if (waiting && dev == BIND_DEV_PAD) snprintf(lbl, sizeof lbl, "Press a button...  %d##%d_%d", secs, dev, slot);
    else if (waiting) {  // (the keys held so far: what the countdown's end takes)
        int k[BIND_COMBO], n = bind_capture_keys(k);
        if (n) snprintf(lbl, sizeof lbl, "%s  ...  %d##%d_%d", keys_name(k, n, keys, sizeof keys), secs, dev, slot);
        else snprintf(lbl, sizeof lbl, "Hold a key or keys...  %d##%d_%d", secs, dev, slot);
    } else
        snprintf(lbl, sizeof lbl, "%s##%d_%d", dev == BIND_DEV_PAD ? bind_pad_label(g_bind_pad[slot], fam) :
                                               bind_key_combo_name(slot, keys, sizeof keys), dev, slot);
    // changed from the default: orange text; the same button / keys on two inputs (a hand-edited bros35.ini): red
    // (the keyboard's menu keys are a set of their own: Space jumping in play and accepting in menus is no clash)
    bool menu_slot = dev == BIND_DEV_KEY && slot >= BIND_PLAY_KEY_COUNT;
    int n = dev == BIND_DEV_PAD ? BIND_PAD_COUNT : menu_slot ? BIND_KEY_COUNT : BIND_PLAY_KEY_COUNT, pushed = 0;
    bool dup = false;
    // (two defaults on one button aren't a clash: the GameCube layout's L is the Switch's ZL and L, its R ZR and R)
    for (int i = menu_slot ? BIND_PLAY_KEY_COUNT : 0; i < n; i++)
        dup |= i != slot && (dev == BIND_DEV_PAD ? g_bind_pad[i] == g_bind_pad[slot] && g_bind_pad[slot] > -1 &&
                                                       !(bind_is_default_slot(dev, i) && bind_is_default_slot(dev, slot))
                                                 : same_keys(i, slot));
    if (waiting) { ImGui::PushStyleColor(ImGuiCol_Button, theme::frame_on); pushed++; }
    else if (dup) { ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.55f, 0.16f, 0.12f, 1)); pushed++; }
    if (!bind_is_default_slot(dev, slot)) { ImGui::PushStyleColor(ImGuiCol_Text, theme::heading); pushed++; }
    if (ImGui::Button(lbl, ImVec2(-FLT_MIN, 0))) {
        if (waiting) bind_capture_cancel();
        else bind_capture_begin(dev, slot);
    }
    ImGui::PopStyleColor(pushed);
    if (!waiting && ImGui::IsItemClicked(ImGuiMouseButton_Right)) {  // (one binding back to its default)
        bind_capture_cancel();
        bind_reset_slot(dev, slot);
    }
    if (!waiting && !bind_is_default_slot(dev, slot) && ImGui::IsItemHovered()) ImGui::SetTooltip("Right-click: back to the default");
    if (waiting && !ImGui::IsItemVisible()) ImGui::SetScrollHereY(0.5f);  // (a capture started by a test hook)
}

extern "C" void controls_bindings_draw(float scale) {
    (void)scale;
    int fam = bind_label_family();
    static const char *const fam_name[] = {"Nintendo", "Xbox", "PlayStation", "GameCube"};
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    SDL_Gamepad *in_use = input_gamepad();  // (runtime/hle/input.c: the one last pressed, with several connected)
    const char *pad_name = in_use ? SDL_GetGamepadName(in_use) : ids && n > 0 ? SDL_GetGamepadNameForID(ids[0]) : NULL;
    char line[200];
    if (n > 0) snprintf(line, sizeof line, "Controller: %s  (%s button names)", pad_name ? pad_name : "connected", fam_name[fam % 4]);
    else snprintf(line, sizeof line, "No controller connected  (%s button names shown)", fam_name[fam % 4]);
    SDL_free(ids);
    ImGui::TextUnformatted(line);
    play_diamond_draw(fam);
    {   // face buttons: three buttons, the current one lit (bind_set_face_buttons swaps the bindings below to or from Xbox)
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Face buttons");
        static const char *const lay[FACE_COUNT] = {"Labels: A confirms in menus", "Nintendo: A on the right",
                                                    "Xbox: A on the bottom"};
        for (int i = 0; i < FACE_COUNT; i++) {
            ImGui::SameLine();
            bool cur = g_settings.face_buttons == i;
            if (cur) ImGui::PushStyleColor(ImGuiCol_Button, theme::frame_on);
            if (ImGui::Button(lay[i]) && !cur) {
                bind_capture_cancel();
                bind_set_face_buttons(i);
                settings_save();
            }
            if (cur) ImGui::PopStyleColor();
        }
    }
    // (Metroid Prime's GameCube layout - its Classic controls on a GameCube controller - is gone: user 2026-11-27)
    {   // button icons: the game's prompts drawn as this controller's (runtime/hle/glyphs.c)
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted("Button icons");
        static const char *const set[ICONS_COUNT] = {"Auto", "Switch", "Xbox", "PlayStation", "Keyboard & mouse", "Wii Remote",
                                                     "GameCube"};
        for (int i = 0; i < ICONS_COUNT; i++) {
            if (i == ICONS_WII) continue;  // (no Wii Remote: Metroid Prime's Pointer controls, gone 2026-11-27)
            ImGui::SameLine();
            bool cur = g_settings.button_icons == i;
            if (cur) ImGui::PushStyleColor(ImGuiCol_Button, theme::frame_on);
            char lbl[64];
            snprintf(lbl, sizeof lbl, "%s##icons%d", set[i], i);
            if (ImGui::Button(lbl) && !cur) {
                g_settings.button_icons = i;
                settings_save();
            }
            if (cur) ImGui::PopStyleColor();
        }
    }
    ImGui::PushTextWrapPos(0);
    if (g_settings.button_icons == ICONS_AUTO) {
        static const char *const now[ICONS_COUNT] = {"", "Switch", "Xbox", "PlayStation", "keyboard & mouse", "Wii Remote",
                                                     "GameCube"};
        ImGui::TextDisabled("Button icons: the game's prompts show the buttons of whatever you used last (now: %s), "
                            "as you've bound them.", now[glyphs_current() % ICONS_COUNT]);
    } else {
        ImGui::TextDisabled("Button icons: the game's prompts show these buttons, as you've bound them.");
    }
    ImGui::TextDisabled("Face buttons (menus): Labels (the default) - the button marked A (Cross) confirms and B "
                        "(Circle) goes back, on any controller. Nintendo - by position, as on a Switch: the right button "
                        "is A, the bottom one B. Xbox - A is the bottom button. In a course the face buttons do what "
                        "the diamond above shows.");
    ImGui::TextDisabled("Select a binding, then press the new button. For the keyboard, hold the new key, or up to three "
                        "together (a combo, such as Shift + 1), until the 5-second "
                        "countdown ends; if you let go first, the last keys you held together count. Esc cancels. A "
                        "button or keys already in use swap with the old ones. Right-click a binding to put it back to "
                        "its default.");
    ImGui::PopTextWrapPos();

    int cd, cs, ms;
    bind_capture_active(&cd, &cs, &ms);
    // a finished capture: say what happened, keep bros35.ini current
    static int seen_serial = -1;
    static char msg[400];
    int rdev, rslot, rother, serial;
    int kind = bind_last_result(&rdev, &rslot, &rother, &serial);
    if (seen_serial < 0) seen_serial = serial;
    if (serial != seen_serial) {
        seen_serial = serial;
        char now[96] = "", other[96] = "";
        if (rslot >= 0) {
            if (rdev == BIND_DEV_PAD) snprintf(now, sizeof now, "%s", bind_pad_label(g_bind_pad[rslot], fam));
            else bind_key_combo_name(rslot, now, sizeof now);
        }
        if (rother >= 0) {
            if (rdev == BIND_DEV_PAD) snprintf(other, sizeof other, "%s", bind_pad_label(g_bind_pad[rother], fam));
            else bind_key_combo_name(rother, other, sizeof other);
        }
        if (kind == 5) snprintf(msg, sizeof msg, "%s bindings reset to the defaults.", rdev == BIND_DEV_PAD ? "Controller" : "Keyboard");
        else if (kind == 1) snprintf(msg, sizeof msg, "%s is now %s.", bind_input_name(rslot), now);
        else if (kind == 2)
            snprintf(msg, sizeof msg, "%s is now %s; %s moved to %s (swapped).", bind_input_name(rslot), now,
                     bind_input_name(rother), other);
        else if (kind == 3) snprintf(msg, sizeof msg, "Cancelled: %s unchanged.", bind_input_name(rslot));
        else if (kind == 4) snprintf(msg, sizeof msg, "Nothing pressed: %s unchanged.", bind_input_name(rslot));
        if ((kind == 1 || kind == 2) && rdev == BIND_DEV_KEY) {  // a combo's first keys bound by themselves too
            int k[BIND_COMBO], nk = bind_key_combo(rslot, k);
            for (int j = 0; j + 1 < nk; j++)
                for (int i = 0; i < BIND_PLAY_KEY_COUNT; i++) {  // (the menu keys don't act in play)
                    int o[BIND_COMBO];
                    if (i == rslot || bind_key_combo(i, o) != 1 || o[0] != k[j]) continue;
                    size_t at = strlen(msg);
                    snprintf(msg + at, sizeof msg - at, " Note: %s by itself is still %s%s%s%s, so that's pressed too as %s starts.",
                             bind_key_label(k[j]), bind_input_name(i), *bind_input_action(i) ? " (" : "",
                             bind_input_action(i), *bind_input_action(i) ? ")" : "", now);
                }
        }
        if (kind == 1 || kind == 2 || kind == 5) settings_save();
    }
    if (msg[0]) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(theme::accent, "%s", msg);
        ImGui::PopTextWrapPos();
    }

    // (no "In the game" column: its actions were Metroid Prime's - shoot, morph, visors; nor Metroid's four beam
    // bindings: user 2026-11-27)
    if (ImGui::BeginTable("##binds", 3, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_PadOuterX)) {
        ImGui::TableSetupColumn("Switch", ImGuiTableColumnFlags_WidthStretch, 1.0f);
        ImGui::TableSetupColumn("Controller", ImGuiTableColumnFlags_WidthStretch, 1.1f);
        ImGui::TableSetupColumn("Keyboard / mouse", ImGuiTableColumnFlags_WidthStretch, 1.1f);
        ImGui::TableHeadersRow();
        // in the order a player thinks of them: face buttons, shoulders, Plus / Minus, d-pad, sticks
        static const int order[] = {BIND_A, BIND_B, BIND_X, BIND_Y, BIND_L, BIND_R, BIND_ZL, BIND_ZR, BIND_PLUS,
                                    BIND_MINUS, BIND_UP, BIND_DOWN, BIND_LEFT, BIND_RIGHT, BIND_LSTICK, BIND_RSTICK,
                                    BIND_LS_UP, BIND_LS_DOWN, BIND_LS_LEFT, BIND_LS_RIGHT, BIND_RS_UP, BIND_RS_DOWN,
                                    BIND_RS_LEFT, BIND_RS_RIGHT, BIND_MENU_ACCEPT, BIND_MENU_BACK};
        for (int slot : order) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::AlignTextToFramePadding();
            ImGui::TextUnformatted(bind_input_name(slot));
            ImGui::TableNextColumn();
            if (slot < BIND_PAD_COUNT) cell(BIND_DEV_PAD, slot, fam, cd, cs, ms);
            else ImGui::TextDisabled(slot < BIND_RS_UP ? "Left stick" : slot < BIND_MENU_ACCEPT ? "Right stick" :
                                     slot == BIND_MENU_ACCEPT ? "The button labeled A" : "The button labeled B");
            ImGui::TableNextColumn();
            cell(BIND_DEV_KEY, slot, fam, cd, cs, ms);
        }
        ImGui::EndTable();
    }
    ImGui::Spacing();
    ImGui::BeginDisabled(bind_is_default(BIND_DEV_PAD));
    if (ImGui::Button("Reset controller to defaults")) { bind_capture_cancel(); bind_reset(BIND_DEV_PAD); }
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::BeginDisabled(bind_is_default(BIND_DEV_KEY));
    if (ImGui::Button("Reset keyboard to defaults")) { bind_capture_cancel(); bind_reset(BIND_DEV_KEY); }
    ImGui::EndDisabled();
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("Bindings apply to the game in play only, except Menus: accept / back - the keys that confirm "
                        "and go back in every menu (%s and %s now; Enter and Esc work there too). On a controller, menus "
                        "go by the buttons labeled A and B (as Face buttons places them). The in-game menu always opens "
                        "with F1, or both of the controller's sticks pressed in, Back + Start held together, or its Home / "
                        "Guide button - so this page can't be locked out. The game's button icons follow the bindings. "
                        "In a course the face buttons follow the diamond above, not the A / B / X / Y rows here (those "
                        "still count for other buttons bound to them).",
                        bind_key_label(g_bind_key[BIND_MENU_ACCEPT]), bind_key_label(g_bind_key[BIND_MENU_BACK]));
    ImGui::PopTextWrapPos();
}
