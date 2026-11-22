"""Hand-written replacements for single guest instructions, keyed by guest address (gen.py applies them while lifting).

Super Mario Bros. 35 v1.0.2 (main at 0x7000000000, stripped: the names below are descriptive, not symbols). Each site
also names the instruction word it replaces (WORDS): gen.py checks it against the game's code and stops on a mismatch,
so a wrong address or another game version fails loudly instead of patching the wrong instruction.
"""

PATCHES = {}
WORDS = {}


def patch(addr, word, fn):
    PATCHES[addr] = fn
    WORDS[addr] = word


# Course Practice, every course open. The save's CourseData keeps a flag byte per course (+0x58 + world * 4 + stage):
# bit 0 "reached in a 35-Player Battle", bit 1 "open in Course Practice" (the course select sets it, with an unlock
# animation, for courses reached in a battle; 1-1 always has it). Battles need Nintendo's servers, closed in 2021, so
# no course past 1-1 could ever open. CourseData::IsUnlocked(world, stage) (0x700009c2e0; its one caller is the
# course select's setup, 0x7000056b2c) ends in `ubfx w0, w8, #1, #1` on that byte: runtime/hle/practice.c answers
# instead. The save itself is left as it is.
patch(0x700009c2f0, 0x53010500,  # ubfx w0, w8, #1, #1
      lambda gen, a: '{ extern uint64_t rt_course_open(uint64_t); c->x[0] = rt_course_open(c->x[8]); }')

# Course Practice without the servers. The practice play manager (Start(mode 3) at 0x70000100d0, called only by
# CSceneGamePractice; state handlers at 0x7000d883e8) runs 0 load the course, 1 wait for the network (0x700000f2a0),
# 2 log in to the game server (0x700000f320), 3 its error path, 4 play the course, 5-6 finish. With no network, state
# 1 ends the game with result 4 (communication error) and the game goes back to the main menu. State 1's first
# instruction, `str x19, [sp, #-0x20]!`, first asks runtime/hle/practice.c, which moves a practice game straight to
# state 4: the course plays without the network check and the login.
patch(0x700000f2a0, 0xF81E0FF3,  # str x19, [sp, #-0x20]!
      lambda gen, a: ('{ extern int rt_practice_offline(uint64_t); if (rt_practice_offline(c->x[0])) { c->x[0] = 0; '
                      'return; } } { uint64_t ea = c->sp - 32; ST64(ea, c->x[19]); c->sp = ea; }'))

# Enemy rules. A course area's loader (0x70000a7e70: x19 = the area, its name at +0x68) reads <name>.xml_, the
# area's objects (0x70000a82d0: one 48-byte record each, its kind first), then <name>.dat. Right after the objects,
# the instruction the call returns to, `ldrb w8, [sp]`, first lets runtime/hle/enemies.c change the kinds of the
# course's enemies by its rules.
# Spectating (runtime/net/bots.c "spectating"). The match manager's spectating step (0x7000007760, every frame of a
# match; manager in x0) first lets the runtime see which courses move and leave a watched one that stands still; the
# pick of whom to watch (0x7000007f60: a player still in, at random) first asks for one whose course moves (>= 0:
# that slot, returned as the function's answer). Both replace the function's first instruction, `sub sp, sp, #n`.
patch(0x7000007760, 0xD10183FF,  # sub sp, sp, #0x60
      lambda gen, a: '{ extern void rt_spectate_frame(Cpu *); rt_spectate_frame(c); } c->sp -= 0x60;')
patch(0x7000007f60, 0xD101C3FF,  # sub sp, sp, #0x70
      lambda gen, a: ('{ extern int rt_watch_choose(Cpu *); int pick = rt_watch_choose(c); '
                      'if (pick >= 0) { c->x[0] = (uint64_t)pick; return; } } c->sp -= 0x70;'))

patch(0x70000a7fc4, 0x394003E8,  # ldrb w8, [sp]
      lambda gen, a: ('{ extern void rt_course_area_loaded(uint64_t); rt_course_area_loaded(c->x[19]); } '
                      'c->x[8] = LD8(c->sp);'))
