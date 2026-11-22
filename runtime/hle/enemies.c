// Enemies (Gameplay tab "Enemies"; test: LARECOMP_ENEMY_RULES): which enemies the courses place. Normal: their own.
// All <one kind>: every enemy of every course is that one. Party: every enemy is one picked at random from all kinds -
// the same pick for a course each time (so a course loaded for two tiles of one match, or a run recorded on it and
// replayed later, has the same enemies). In Course Practice and bot matches on this computer only: a battle against
// other players (a bros35 server, Nextendo Network) keeps the courses' own enemies - their games replay each other's
// courses from the players' input alone and couldn't follow (g_match_online, runtime/net/localnex.c).
//
// How courses hold enemies: each area of a course (smb1/stages/stage_1-1/stage_1-1_a, .../bonus_a) is read from its
// XML: every <object> becomes a 48-byte record, its kind first (u32 +0), then trigger_pos (+0x10, +0x14) and
// trigger_size (+0x18, +0x1c), the box Mario reaches to bring it in, and create_pos (+0x20, +0x24), where it appears.
// The kind comes from its name through the game's own table at main+0xd91d10 ({name, kind} pairs: "goomba" 3,
// "hammer_bros_v1" 17, "pole" 35 - the flagpole, among them; the course loader 0x70000a8a10 looks names up in it). The
// area keeps its name at +0x68 (a std::string), its object count at +0x24 and its records at +0x28. Right after an
// area's objects are read (0x70000a7e70, tools/patches.py) the kinds of its enemies change here; enemies never carry
// settings of their own (only kinds 36-59 - lifts, pipes, generators, fire bars - do), so any enemy can stand in for
// any other. Fire bars, cannons and the Cheep Cheep and Bowser-flame generators aren't enemies here: they stay.
//
// LARECOMP_ENEMY_RULES (test, wins over the setting) = rule[;rule...], rule = <course, or * for all>:<from>=<to>
// [,<from>=<to>...], each a course-object name (the table's) or a kind number; LARECOMP_ENEMY_LOG=1 lists every
// area's objects as it's read.
#include "hle.h"
#include "enemies.h"
#include "settings.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define KIND_TABLE 0xd91d10  // {u64 name, u64 kind (u32 read)} pairs, ended by a null name
#define RULES_MAX 64

// The enemies: the kinds courses place (by their names in the table), and kinds only the game's own generators and
// other players send (Bullet Bill 14, the Cheep Cheeps 20 and 22: by number - the table has no names for them).
static const struct {
    const char *key, *label, *name;  // the setting's word, the menu's label, the course-object name (or NULL)
    uint32_t kind;                   // (when it has no course-object name)
    int party;                       // its share of a Party
} KINDS[] = {
    {"goomba", "All Goombas", "goomba", 0, 6},
    {"koopa", "All Green Koopas", "koopa_troopa_g", 0, 4},
    {"red_koopa", "All Red Koopas", "koopa_troopa_r", 0, 3},
    {"paratroopa", "All Green Paratroopas", "koopa_paratroopa_g_v1", 0, 3},
    {"flying_paratroopa", "All Flying Paratroopas", "koopa_paratroopa_g_v2", 0, 2},
    {"red_paratroopa", "All Red Paratroopas", "koopa_paratroopa_r", 0, 2},
    {"buzzy_beetle", "All Buzzy Beetles", "buzzy_beetle", 0, 3},
    {"spiny", "All Spinies", "spiny", 0, 3},
    {"piranha_plant", "All Piranha Plants", "piranha_plant_g", 0, 2},
    {"blooper", "All Bloopers", "blooper", 0, 2},
    {"lakitu", "All Lakitus", "lakitu", 0, 1},
    {"hammer_bro", "All Hammer Bros", "hammer_bros_v1", 0, 3},
    {"podoboo", "All Podoboos", "padoboo", 0, 2},
    // (no course has these as enemies of its own - cannons fire them, generators send them leaping - but each works
    // as one: a Bullet Bill flies off from where the enemy stood, a Cheep Cheep leaps across; checked 2026-11-22)
    {"bullet_bill", "All Bullet Bills", NULL, 14, 2},
    {"cheep_cheep", "All Cheep Cheeps", NULL, 20, 2},
    {"bowser", "All Bowsers", "bowser_v1", 0, 1},
};
#define NKINDS (int)(sizeof KINDS / sizeof *KINDS)
// modes: 0 Normal, 1 Party, 2.. one kind each (KINDS[mode - 2])

int enemy_mode_count(void) { return 2 + NKINDS; }
const char *enemy_mode_label(int m) {
    return m == ENEMIES_NORMAL ? "Normal" : m == ENEMIES_PARTY ? "Party" : m - 2 < NKINDS ? KINDS[m - 2].label : "?";
}
const char *enemy_mode_key(int m) {
    return m == ENEMIES_NORMAL ? "normal" : m == ENEMIES_PARTY ? "party" : m - 2 < NKINDS ? KINDS[m - 2].key : "normal";
}
int enemy_mode_from_key(const char *k) {
    for (int m = 0; m < enemy_mode_count(); m++)
        if (!strcmp(k, enemy_mode_key(m))) return m;
    return ENEMIES_NORMAL;
}

// ---- the game's kind table
static bool table_ok(void) {
    static int ok = -1;
    if (ok < 0) {
        uint64_t t = MAIN_BASE + KIND_TABLE, name = LD64(t);
        ok = name && !strcmp((const char *)(uintptr_t)name, "mario") && LD32(t + 8) == 1;
        if (!ok) LOG("[enemies] the game's enemy name table isn't where expected (another game version?): normal enemies\n");
    }
    return ok;
}

static int kind_of(const char *name, size_t n) {
    if (n && name[0] >= '0' && name[0] <= '9') return atoi(name);  // (a kind number: tests)
    for (uint64_t t = MAIN_BASE + KIND_TABLE; LD64(t); t += 16) {
        const char *s = (const char *)(uintptr_t)LD64(t);
        if (strlen(s) == n && !memcmp(s, name, n)) return (int)LD32(t + 8);
    }
    return -1;
}

static const char *name_of(uint32_t kind) {
    for (uint64_t t = MAIN_BASE + KIND_TABLE; LD64(t); t += 16)
        if (LD32(t + 8) == kind) return (const char *)(uintptr_t)LD64(t);
    static char num[3][16];  // (kinds without a course-object name)
    static int i;
    i = (i + 1) % 3;
    snprintf(num[i], sizeof num[i], "kind %u", kind);
    return num[i];
}

// The kinds that are enemies (KINDS, resolved through the table once)
static uint32_t g_kind[NKINDS];
static bool kinds_ready(void) {
    static int ready = -1;
    if (ready < 0) {
        ready = table_ok();
        for (int i = 0; ready && i < NKINDS; i++) {
            int k = KINDS[i].name ? kind_of(KINDS[i].name, strlen(KINDS[i].name)) : (int)KINDS[i].kind;
            if (k <= 1) { LOG("[enemies] %s isn't in the game's table: normal enemies\n", KINDS[i].name); ready = 0; }
            g_kind[i] = (uint32_t)k;
        }
    }
    return ready;
}
static bool is_enemy(uint32_t k) {
    for (int i = 0; i < NKINDS; i++)
        if (g_kind[i] == k) return true;
    return k == 25 || k == 26 || k == 22;  // (the other two Bowsers, the green Cheep Cheep)
}

// ---- test rules (LARECOMP_ENEMY_RULES)
typedef struct {
    int world, stage;  // 0, 0: every course
    uint32_t from, to;
} Rule;
static Rule g_rules[RULES_MAX];
static int g_nrules = -1;  // (-1: not read yet)
static bool g_list;

static void rules_read(void) {
    g_nrules = 0;
    const char *e = getenv("LARECOMP_ENEMY_LOG");
    g_list = e && *e && *e != '0';
    const char *s = getenv("LARECOMP_ENEMY_RULES");
    if (!s || !*s || !kinds_ready()) return;
    while (*s) {
        int w = 0, st = 0, used = 0;
        if (*s == '*' && s[1] == ':') used = 2;
        else if (sscanf(s, "%d-%d:%n", &w, &st, &used) < 2 || !used || w < 1 || w > 8 || st < 1 || st > 4) {
            LOG("[enemies] rule not understood (course:name=name,...): %s\n", s);
            return;
        }
        s += used;
        while (*s && *s != ';') {  // name=name pairs
            size_t a = strcspn(s, "=;,"), b;
            if (s[a] != '=') { LOG("[enemies] rule not understood (name=name): %s\n", s); return; }
            b = strcspn(s + a + 1, ";,");
            int from = kind_of(s, a), to = kind_of(s + a + 1, b);
            if (from < 2 || !is_enemy((uint32_t)from) || to < 2 || to >= 35)  // (35 up: the flagpole, lifts, pipes...)
                LOG("[enemies] %.*s=%.*s: not two enemies\n", (int)a, s, (int)b, s + a + 1);
            else if (g_nrules < RULES_MAX)
                g_rules[g_nrules++] = (Rule){w, st, (uint32_t)from, (uint32_t)to};
            s += a + 1 + b;
            if (*s == ',') s++;
        }
        if (*s == ';') s++;
    }
    for (int i = 0; i < g_nrules; i++) {
        Rule *r = &g_rules[i];
        char where[8] = "*";
        if (r->world) snprintf(where, sizeof where, "%d-%d", r->world, r->stage);
        LOG("[enemies] test rule: %s %s -> %s\n", where, name_of(r->from), name_of(r->to));
    }
}

// libc++ std::string: short (first byte even: size << 1, text at +1) or long (text pointer at +0x10).
static const char *std_string(uint64_t s) {
    return LD8(s) & 1 ? (const char *)(uintptr_t)LD64(s + 0x10) : (const char *)(uintptr_t)(s + 1);
}

// Party's pick for one enemy: by the area's name and the enemy's place in it (FNV-1a), weighted by KINDS[].party
static uint32_t party_pick(const char *area, int i) {
    uint32_t h = 2166136261u;
    for (const char *p = area; *p; p++) h = (h ^ (uint8_t)*p) * 16777619u;
    for (int b = 0; b < 4; b++) h = (h ^ (uint8_t)(i >> (8 * b))) * 16777619u;
    h ^= h >> 15, h *= 0x2c1b3c6dU, h ^= h >> 12;
    int total = 0;
    for (int k = 0; k < NKINDS; k++) total += KINDS[k].party;
    int r = (int)(h % (uint32_t)total);
    for (int k = 0; k < NKINDS; k++) {
        if (r < KINDS[k].party) return g_kind[k];
        r -= KINDS[k].party;
    }
    return g_kind[0];
}

// tools/patches.py: an area's objects were just read.
void rt_course_area_loaded(uint64_t area) {
    if (g_nrules < 0) rules_read();
    int mode = g_nrules ? -1 : g_settings.enemies;  // (-1: the test rules)
    if (mode == ENEMIES_NORMAL && !g_list) return;
    const char *name = std_string(area + 0x68);
    int n = (int)LD32(area + 0x24);
    uint64_t rec = LD64(area + 0x28);
    if (n <= 0 || n > 4096 || !rec) return;
    const char *p = strstr(name, "stage_");
    int w = 0, st = 0;
    if (p) sscanf(p, "stage_%d-%d", &w, &st);
    const char *shown = p ? p : name;
    if (g_list) {
        LOG("[enemies] %s: %d objects\n", shown, n);
        for (int i = 0; i < n; i++) {
            uint64_t r = rec + (uint64_t)i * 0x30;
            LOG("[enemies]   %2d %-28s at %d,%d (trigger %d,%d size %d,%d)\n", i, name_of(LD32(r)), (int)LD32(r + 0x20),
                (int)LD32(r + 0x24), (int)LD32(r + 0x10), (int)LD32(r + 0x14), (int)LD32(r + 0x18), (int)LD32(r + 0x1c));
        }
    }
    if (mode == ENEMIES_NORMAL || !kinds_ready()) return;
    extern bool g_match_online;  // runtime/net/localnex.c
    if (g_match_online && mode != -1) {
        static int told;
        if (!told++) LOG("[enemies] a battle against other players: the courses' own enemies (setting: %s)\n",
                         enemy_mode_label(mode));
        return;
    }
    int changed = 0, of[RULES_MAX] = {0};
    uint32_t to = mode >= 2 ? g_kind[mode - 2] : 0;
    for (int i = 0; i < n; i++) {
        uint64_t r = rec + (uint64_t)i * 0x30;
        uint32_t k = LD32(r);
        if (mode == -1) {
            for (int j = 0; j < g_nrules; j++) {
                Rule *ru = &g_rules[j];
                if (ru->from != k || (ru->world && (ru->world != w || ru->stage != st))) continue;
                ST32(r, ru->to);
                of[j]++;
                break;
            }
            continue;
        }
        if (!is_enemy(k)) continue;
        uint32_t nk = mode == ENEMIES_PARTY ? party_pick(name, i) : to;
        if (nk != k) ST32(r, nk), changed++;
    }
    if (mode == -1) {
        for (int j = 0; j < g_nrules; j++)
            if (of[j]) LOG("[enemies] %s: %d %s -> %s\n", shown, of[j], name_of(g_rules[j].from), name_of(g_rules[j].to));
    } else if (changed)
        LOG("[enemies] %s: %d enemies changed (%s)\n", shown, changed, enemy_mode_label(mode));
}
