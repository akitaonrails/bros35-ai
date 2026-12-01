// In play: what the controller's four face buttons do (the Controls page's diamond: user 2026-11-27, "the user should
// be able to set what they want to be run and jump ... X runs and square jumps"). The menus keep their own (Face
// buttons: Labels - A / Cross accepts, B / Circle goes back): this is play only.
//
// The game's controls for a course: 0x7000053a00, called through a pointer each frame a course takes input (the
// player's, in a 35-Player Battle and in Course Practice), turns the buttons held into the course's input - jump,
// dash, the item roulette (X), the directions. Its jump and dash buttons aren't fixed: it asks for the buttons in its
// object's +0x48 (jump) and +0x4c (dash), which it filled from the game's own options (its save; Switch B and Y by
// default) - so here Jump and Run mean whichever buttons the game has for them. The game's buttons are the Switch's
// (A 1, B 2, X 4, Y 8: 1 << BIND_*). It being called is also how the runtime knows a course is in play
// (game.c game_in_play: runtime/hle/input.c's menu face buttons, glyphs.c's icons).
#include <stdatomic.h>

#include "../hle.h"
#include "../input_bind.h"
#include "../settings.h"

#define PLAY_INPUT_102  0x7000053a00ull  // v1.0.2 CourseControls
#define PLAY_INPUT_100  0x7000053510ull  // v1.0.0 CourseControls
#define PLAY_INPUT_WORD 0xa9be4ff4u      // stp x20, x19, [sp, #-0x20]!
#define OPTIONS_GOT_102 0xe00330u
#define OPTIONS_GOT_100 0xdff320u
#define FACE_SWITCH ((1u << BIND_A) | (1u << BIND_B) | (1u << BIND_X) | (1u << BIND_Y))

static GuestFn g_play_input;
static uint32_t g_options_got = OPTIONS_GOT_102;
static bool g_options_done;
static _Atomic uint64_t g_play_frame;                  // the frame a course last read its controls (0: not yet)
static _Atomic uint32_t g_jump = 1u << BIND_B, g_run = 1u << BIND_Y;  // the game's jump / dash buttons

static uint32_t game_buttons(uint32_t m, uint32_t fallback) {  // (only the face buttons are expected)
    return m && !(m & ~FACE_SWITCH) ? m : fallback;
}

static void rt_play_input(Cpu *c) {
    uint64_t o = c->x[0];
    // (the same checks it makes before reading anything: no controller object yet, nothing read)
    bool reads = o >= GUEST_LO && o < GUEST_HI && LD64(o + 0x20) && LD64(o + 0x28) && LD64(o + 0x18);
    uint32_t j = reads ? LD32(o + 0x48) : 0, r = reads ? LD32(o + 0x4c) : 0;
    g_play_input(c);
    if (!reads) return;
    extern uint64_t vk_frame_counter(void);
    uint64_t f = vk_frame_counter();
    atomic_store(&g_play_frame, f ? f : 1);
    uint32_t jb = game_buttons(j, 1u << BIND_B), rb = game_buttons(r, 1u << BIND_Y);
    static uint32_t said_j = ~0u, said_r = ~0u;  // (once, and as the game's options change them)
    if (j != said_j || r != said_r) {
        said_j = j, said_r = r;
        LOG("[input] the game's buttons for a course: jump %#x, dash %#x%s\n", j, r,
            jb != j || rb != r ? " (not face buttons: B and Y taken)" : "");
    }
    atomic_store(&g_jump, jb);
    atomic_store(&g_run, rb);
}

void playpad_hooks_init(void) {  // (each boot: game.c game_hooks_init)
    static bool hooked;
    uint64_t addr = PLAY_INPUT_102;
    g_options_got = OPTIONS_GOT_102;
    g_play_input = (LD32(addr) == PLAY_INPUT_WORD) ? dispatch_lookup(addr) : NULL;
    if (!g_play_input) {
        addr = PLAY_INPUT_100;
        g_options_got = OPTIONS_GOT_100;
        g_play_input = (LD32(addr) == PLAY_INPUT_WORD) ? dispatch_lookup(addr) : NULL;
    }
    if (!g_play_input) { LOG("[input] the course's controls aren't in this game code\n"); return; }
    if (!hooked) hle_override(addr, rt_play_input, "course controls"), hooked = true;
}

RT_ON_RESET(playpad_reset) {
    g_options_done = false;
    atomic_store(&g_play_frame, 0);
}

uint64_t playpad_frame_seen(void) { return atomic_load(&g_play_frame); }

// Before a course has read them: the game's options themselves - its save data's manager [main 0xe00330], +0x38 its
// options, whose +0x8 holds the jump (+0x1c) and dash (+0x20) buttons the course's controls copy (0x7000053940)
static void options_read(void) {
    if (g_options_done || atomic_load(&g_play_frame)) return;
    uint64_t m = LD64(MAIN_BASE + g_options_got), o = 0, p = 0, q = 0;
#define OK(x) ((x) >= GUEST_LO && (x) < GUEST_HI && !((x) & 7))
    if (OK(m)) o = LD64(m);
    if (OK(o)) p = LD64(o + 0x38);
    if (OK(p)) q = LD64(p + 0x8);
    if (!OK(q)) return;
#undef OK
    uint32_t j = LD32(q + 0x1c), r = LD32(q + 0x20);
    if (!j || !r) return;  // (not loaded yet)
    g_options_done = true;
    atomic_store(&g_jump, game_buttons(j, 1u << BIND_B));
    atomic_store(&g_run, game_buttons(r, 1u << BIND_Y));
    LOG("[input] the game's options: jump %#x, dash %#x\n", j, r);
}

// The Switch buttons an action presses (1 << BIND_*), as the game has them now
uint32_t playpad_action_buttons(int action) {
    options_read();
    switch (action) {
    case PLAY_FACE_JUMP: return atomic_load(&g_jump);
    case PLAY_FACE_RUN: return atomic_load(&g_run);
    case PLAY_FACE_ITEM: return 1u << BIND_X;
    default: return 0;
    }
}

// The diamond is in use: any face button set (all "as the game", the default: the bindings, by position)
bool playpad_active(void) {
    for (int f = 0; f < 4; f++)
        if (g_settings.play_face[f] != PLAY_FACE_GAME) return true;
    return false;
}

// What face button f (SDL south / east / west / north: 0-3) does in play now - for the diamond to show: its setting,
// or, as the game (its bindings), the action of the Switch buttons bound to it
int playpad_effective(int f) {
    if (f < 0 || f > 3) return PLAY_FACE_NONE;
    int a = g_settings.play_face[f];
    if (a > PLAY_FACE_GAME && a < PLAY_FACE_COUNT) return a;
    uint32_t sw = 0;
    for (int i = 0; i < BIND_PAD_COUNT; i++)
        if (g_bind_pad[i] == f) sw |= 1u << i;
    if (sw & playpad_action_buttons(PLAY_FACE_JUMP)) return PLAY_FACE_JUMP;
    if (sw & playpad_action_buttons(PLAY_FACE_RUN)) return PLAY_FACE_RUN;
    if (sw & (1u << BIND_X)) return PLAY_FACE_ITEM;
    return PLAY_FACE_NONE;
}

// Face button f pressed in play: the Switch buttons it presses (-1: not the diamond's - its bindings)
int64_t playpad_face_buttons(int f) {
    if (f < 0 || f > 3 || !playpad_active()) return -1;
    return playpad_action_buttons(playpad_effective(f));
}

// The face button that presses Switch button sw in play (glyphs.c: the game's icons), -1: none of them, -2: not
// the diamond's (the bindings)
int playpad_host_for(int sw) {
    if (!playpad_active() || sw < BIND_A || sw > BIND_Y) return -2;
    static const int order[4] = {0, 2, 1, 3};  // (two on one action: the bottom one, then the left one: thumb first)
    for (int i = 0; i < 4; i++)
        if (playpad_action_buttons(playpad_effective(order[i])) >> sw & 1) return order[i];
    return -1;
}

// Log the diamond as it changes (and at the start, when it isn't the game's)
void playpad_log(const char *why) {
    static const char *const name[PLAY_FACE_COUNT] = {"as the game", "Jump", "Run", "Item roulette", "Nothing"};
    if (!playpad_active()) { LOG("[settings] play buttons: as the game (the bindings)%s%s\n", why ? " - " : "", why ? why : ""); return; }
    int e[4];
    for (int f = 0; f < 4; f++) e[f] = playpad_effective(f);
    LOG("[settings] play buttons: bottom %s, right %s, left %s, top %s%s%s\n", name[e[0]], name[e[1]], name[e[2]],
        name[e[3]], why ? " - " : "", why ? why : "");
}

// Each frame (runtime/hle/input.c): the log says when a course starts and stops taking input (where the player is,
// for bug reports), and the diamond at the start when it's set
void playpad_frame(void) {
    extern bool game_in_play(void);
    static int was = -1, lines;
    bool now = game_in_play();
    if (was < 0 && playpad_active()) playpad_log("at the start");
    if (now != was && (was >= 0 || now)) {
        if (lines < 400) LOG("[state] %s%s\n", now ? "in a course (it reads its controls)" : "out of a course",
                             ++lines == 400 ? " (no more of these)" : "");
    }
    was = now;
}
