// Course Practice, the game's offline mode: Super Mario Bros. 35's other modes (35-Player Battle, Special Battle,
// Coin Ranking) play against other players on Nintendo's servers, closed on 2021-03-31.
#include "hle.h"

// CourseData::IsUnlocked (tools/patches.py): whether the course select shows a course as open. The game opens a
// course once it was reached in a 35-Player Battle (bit 1 of its save flag byte, `flags`); with no battles to play,
// every course is open. The save's own flags stay as they are.
uint64_t rt_course_open(uint64_t flags) {
    static int logged;
    if (!logged++)
        LOG("[practice] every course is open in Course Practice (the game opens them in 35-Player Battle, which "
            "needs servers that closed in 2021)\n");
    (void)flags;
    return 1;
}

// The practice play manager's network state (tools/patches.py): before each course the game waits for the network
// and logs in to its server, and without them it ends the game with a communication error. A practice game (mode 3,
// the only mode this manager runs) goes straight to playing the course: state 4, step 0, its timer reset.
int rt_practice_offline(uint64_t manager) {
    if (LD32(manager + 0x80) != 3) return 0;
    extern bool g_match_online;  // (runtime/net/localnex.c: no other players here - the Enemies setting applies)
    g_match_online = false;
    ST32(manager + 0x84, 4);
    ST32(manager + 0x88, 0);
    ST32(manager + 0xb0, 0);
    LOG("[practice] course start: playing offline (the game's network check and server login skipped)\n");
    return 1;
}
