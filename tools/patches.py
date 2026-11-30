"""Hand-written replacements for single guest instructions, keyed by guest address (gen.py applies them while lifting).

Supports Super Mario Bros. 35 v1.0.2 (build ef1e5ea4171b94b0) and v1.0.0 (build 43c0f80d3d1a7bd4) with main at
0x7000000000. Each site also names the instruction word it replaces (WORDS): gen.py checks it against the game's code
and stops on a mismatch, so a wrong address or an unknown game version fails loudly.
"""


def _build_table(course_unlocked_ubfx, practice_wait_net):
    patches = {}
    words = {}

    def patch(addr, word, fn):
        patches[addr] = fn
        words[addr] = word

    # Course Practice, every course open. CourseData::IsUnlocked(world, stage) ends in `ubfx w0, w8, #1, #1` on the
    # per-course save flag byte (+0x58 + world * 4 + stage): runtime/hle/practice.c answers instead.
    patch(course_unlocked_ubfx, 0x53010500,  # ubfx w0, w8, #1, #1
          lambda gen, a: '{ extern uint64_t rt_course_open(uint64_t); c->x[0] = rt_course_open(c->x[8]); }')

    # Course Practice without the servers. Practice play manager state 1 (wait for network) starts with
    # `str x19, [sp, #-0x20]!`; runtime/hle/practice.c moves a practice game straight to state 4 (play course).
    patch(practice_wait_net, 0xF81E0FF3,  # str x19, [sp, #-0x20]!
          lambda gen, a: ('{ extern int rt_practice_offline(uint64_t); if (rt_practice_offline(c->x[0])) { c->x[0] = 0; '
                          'return; } } { uint64_t ea = c->sp - 32; ST64(ea, c->x[19]); c->sp = ea; }'))

    # Spectating (runtime/match/guest_tiles.c): identical addresses (0x7760 and 0x7f60) in both v1.0.0 and v1.0.2.
    patch(0x7000007760, 0xD10183FF,  # sub sp, sp, #0x60
          lambda gen, a: '{ extern void rt_spectate_frame(Cpu *); rt_spectate_frame(c); } c->sp -= 0x60;')
    patch(0x7000007f60, 0xD101C3FF,  # sub sp, sp, #0x70
          lambda gen, a: ('{ extern int rt_watch_choose(Cpu *); int pick = rt_watch_choose(c); '
                          'if (pick >= 0) { c->x[0] = (uint64_t)pick; return; } } c->sp -= 0x70;'))

    return patches, words


BUILD_TABLES = {
    'ef1e5ea4171b94b0': _build_table(0x700009c2f0, 0x700000f2a0),  # v1.0.2
    '43c0f80d3d1a7bd4': _build_table(0x700009bdd0, 0x700000f240),  # v1.0.0
}

PATCHES, WORDS = BUILD_TABLES['ef1e5ea4171b94b0']


def patches_for_build(build_id):
    return BUILD_TABLES.get(build_id[:16], (PATCHES, WORDS))
