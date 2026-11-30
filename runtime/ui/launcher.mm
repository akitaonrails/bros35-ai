// Start screen, shown before the game boots (user 2026-10-08, styled after Dusklight's launcher; Super Mario Bros.'
// look since 2026-11-22 - theme.h): PLAY, SETTINGS, QUIT, game-files status at the lower left. Nothing of the game
// ships with bros35: on first launch the user picks the folder with their own game files (v1.0.2), we check the main
// module's build id, copy the files and build the game's data image; PLAY stays disabled until that worked. The
// background is a course drawn from shapes (scene_draw); the title and the menu are in Press Start 2P's NES-style
// letters, the smaller text in Rubik (both shipped, OFL: third_party/fonts).
//
// Skipped with --play, LARECOMP_NO_LAUNCHER=1, or any scripted test run (LARECOMP_INPUT): tests boot straight in.
// The in-game menu's "Quit to Start Screen" comes back here without leaving the process (runtime/main.c reboots the game).
#include <SDL3/SDL.h>
#include <ctype.h>
#include <dirent.h>
#include <pthread.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <atomic>

#include "imgui.h"
#include "imgui_internal.h"  // (SetKeyOwner)
#include "option_rows.h"
#include "osk.h"
#include "theme.h"
#include "imgui_impl_vulkan.h"
#include "imgui_impl_sdl3.h"

extern "C" {
#include "platform.h"
#include "paths.h"
#include "gamebuild.h"
#include "launcher_cli.h"
#include "gamelib.h"
#include "romfs_build.h"
#include "nup.h"
#include "saveimport.h"
#include "settings.h"
#include "update.h"
#include "input_bind.h"
void controls_bindings_draw(float scale);  // ui/controls_ui.mm
void ui_window_init(void);
SDL_Window *ui_window(void);
// runtime/nvn/vulkan: window frames and ImGui plumbing
bool vk_frame_begin(const float clear[4]);
void vk_frame_end(const char *shot_path);
void *vk_frame_cmd(void);
bool vk_imgui_backend_init(void);
void vk_imgui_backend_shutdown(void);
uint64_t vk_imgui_texture_rgba(const void *rgba, int w, int h);
void vk_imgui_texture_update(uint64_t id, const void *rgba, int w, int h);
void vk_preload_start(void);  // runtime/nvn/vulkan/exec.c: Video > Pre-load shaders
bool vk_preload_progress(int *done, int *total);
void vk_preload_seed_progress(int *done, int *total);  // (its first step: the shipped shader list's programs found)
}

static const uint8_t BUILD_ID_102[8] = {0xef, 0x1e, 0x5e, 0xa4, 0x17, 0x1b, 0x94, 0xb0};  // Super Mario Bros. 35 v1.0.2 main
static const uint8_t BUILD_ID_100[8] = {0x43, 0xc0, 0xf8, 0x0d, 0x3d, 0x1a, 0x7b, 0xd4};  // Super Mario Bros. 35 v1.0.0 main
static bool is_supported_build_id(const uint8_t id[8]) {
    return !memcmp(id, BUILD_ID_102, 8) || !memcmp(id, BUILD_ID_100, 8);
}
// The release tag this build is (also names the release files; Makefile / tools/bundle_macos.sh / make_dmg.sh read
// it): v<major>.<minor>.<patch>. (LAS Recomp's start screen asked its GitHub releases for updates; bros35 has none yet,
// so nothing is asked.)
#define LARECOMP_VERSION "v1.0.3"
extern "C" const char *rt_version(void) { return LARECOMP_VERSION; }  // (the log's first line: runtime/main.c)
extern "C" void input_gamecube_update(void);  // runtime/hle/input.c

// "Alpha 1" / "Beta 2" / "Version 1.0.0"
static std::string tag_label(const std::string &t) {
    int n;
    char end;
    if (sscanf(t.c_str(), "alpha_%d%c", &n, &end) == 1) return "Alpha " + std::to_string(n);
    if (sscanf(t.c_str(), "beta_%d%c", &n, &end) == 1) return "Beta " + std::to_string(n);
    return "Version " + (t.size() > 1 && t[0] == 'v' ? t.substr(1) : t);
}

// ------------------------------------------------------------------ game files
static std::string g_root;  // extracted game: <root>/exefs, <root>/romfs

static bool file_exists(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0;
}

// The copied game files alone ("" = there), without the game code built from them
static std::string check_copied_files(const std::string &root) {
    FILE *f = fopen((root + "/exefs/main").c_str(), "rb");
    if (!f) return "No game files";
    uint8_t id[8] = {0};
    fseek(f, 0x40, SEEK_SET);
    size_t n = fread(id, 1, 8, f);
    fclose(f);
    if (n != 8 || !is_supported_build_id(id)) return "Wrong game version (needs v1.0.0 or v1.0.2)";
    if (!file_exists(root + "/romfs/Archive")) return "Game data missing";
    return "";
}

// The game's own data files all in a romfs folder (runtime/romfs_files.h; 341 stat calls, so not every frame): "" =
// yes, else how many are missing, with the first few (issue #34: a romfs 20 files short crashed as the game started)
static std::string missing_game_data(const std::string &romfs) {
    struct Ctx { std::string names; int n; } c = {"", 0};
    int missing = romfs_check_files(romfs.c_str(), NULL, [](void *p, const char *path, long long have, unsigned long long) {
        Ctx *c = (Ctx *)p;
        if (have >= 0 || c->n++ >= 3) return;
        c->names += (c->names.empty() ? "" : ", ") + std::string(path);
    }, &c);
    if (!missing) return "";
    return std::to_string(missing) + " of the game's " + std::to_string(romfs_game_file_count()) + " files missing: " +
           c.names + (missing > 3 ? "..." : "");
}

static const char *const FILES_INCOMPLETE = "Game files incomplete";  // (check_game_files)

// "" = ready to play, else what is wrong (detail: for FILES_INCOMPLETE, which files)
static std::string check_game_files(const std::string &root, std::string *detail = NULL) {
    std::string why = check_copied_files(root);
    if (why.empty()) {
        std::string m = missing_game_data(root + "/romfs");
        if (!m.empty()) {
            if (detail) *detail = m;
            return FILES_INCOMPLETE;
        }
    }
    if (why.empty() && !gamelib_present(root.c_str())) return "Game code not built yet";
    return why;
}

// v0.0.7 - v0.0.10 could set up from a game package (NSP / XCI), its game data read from the package as the game
// played. That's gone: what such a setup left (romfs.src, which said how to read the package) is deleted, and the start
// screen asks for the extracted folders instead. true: there was one.
static bool remove_package_setup(void) {
    bool had = false;
    for (const char *n : {"romfs.src", "romfs.src.tmp"})
        if (file_exists(g_root + "/" + n)) {
            had = true;
            if (rt_remove_game_file(g_root.c_str(), n)) fprintf(stderr, "[launcher] removed %s (a game package setup)\n", n);
        }
    return had;
}

// Updates keep the game files: in the same data root (macOS, Linux; on Windows a copy unpacked over the earlier one)
// only the game code is built again, by itself on the start screen (an update changes what it's built from); a
// Windows copy unpacked into another folder takes an earlier copy's files instead (paths.h rt_earlier_copies), and
// its saves and settings.
static std::string g_earlier;  // that copy's data root ("" = none: this one has game files, or there's none)
static void find_earlier_copy(void) {
    g_earlier.clear();
    if (check_copied_files(g_root) != "No game files") return;
    char roots[8][1100];
    int n = rt_earlier_copies(roots, 8);
    for (int i = 0; i < n && g_earlier.empty(); i++)
        if (check_copied_files(std::string(roots[i]) + "/extracted").empty()) g_earlier = roots[i];
}

static std::string parent_dir(const std::string &p) {
    size_t i = p.find_last_of("/\\");
    return i == std::string::npos ? "." : p.substr(0, i);
}

// ------------------------------------------------------------------ setup (background thread)
// The player brings their own game files: a folder holding exefs/ and romfs/. They're copied into the data root (APFS
// clones / hard links where the file system allows); the game reads romfs/ in place (runtime/services/fs.c).
static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static std::string g_src;           // the picked folder
static std::string g_job;           // current setup step / result for the status line
static std::string g_job_hint;      // a failure: what to do about it (shown under it)
static bool g_busy, g_job_failed;
static bool g_confirm_delete;       // game-files page: "Delete the game files?" shown

static void set_job(const std::string &s, bool failed = false, const std::string &hint = "") {
    pthread_mutex_lock(&g_lock);
    g_job = s;
    g_job_failed = failed;
    g_job_hint = hint;
    pthread_mutex_unlock(&g_lock);
}

// Setup failures: a short headline and what to do next (also LARECOMP_LAUNCHER_SHOT=<f>:fail<1-8>, screenshots);
// detail: which files, after the hint
enum { FAIL_NOT_FOUND = 1, FAIL_UNUSABLE, FAIL_COPY, FAIL_VERSION, FAIL_MISSING, FAIL_BUILD, FAIL_NO_EXEFS, FAIL_NO_ROMFS,
       FAIL_NUP, FAIL_COUNT };
static void set_failure(int k, const std::string &detail = "") {
    static const char *const head[] = {"", "No game files found in that folder", "Those files can't be used",
                                       "Setup didn't finish", "Wrong version of the game", "Game files incomplete",
                                       "The game code didn't build", "Found the romfs, but no exefs",
                                       "Found the exefs, but no romfs", "That .nup can't be used"};
    static const char *const hint[] = {
        "",
        "Choose the folder that holds the game's extracted exefs and romfs folders, or a .nup package of the game.",
        "Game packages (NSP, XCI) can't be used: choose the folder that holds the game's extracted exefs and romfs "
        "folders, or a .nup package of the game.",
        "Make sure there's about 1 GB free and try again.",
        "bros35 needs version 1.0.2 of the game: its exefs and romfs with the 1.0.2 update applied.",
        "Some of the game's files are missing. Extract the game's romfs again (in Ryujinx: right-click the game, "
        "Extract Data -> RomFS) and choose that folder.",
        "Make sure there's about 2 GB free and try again. If it keeps happening, report it on GitHub.",
        // (issue #8: a romfs alone chosen, "no game files" didn't say what was missing)
        "The game's code is in its exefs folder (main, main.npdm), extracted apart from the romfs: in Ryujinx, "
        "right-click the game, Extract Data -> ExeFS. Put the exefs and romfs folders side by side and choose either "
        "one, or the folder holding both.",
        "The game's data is in its romfs folder (with Archive inside), extracted apart from the exefs: in Ryujinx, "
        "right-click the game, Extract Data -> RomFS. Put the exefs and romfs folders side by side and choose either "
        "one, or the folder holding both.",
        "Make it again from your game (github.com/a55uka/nup), or choose the game's extracted exefs and romfs folders "
        "instead."};
    static_assert(sizeof head / sizeof *head == FAIL_COUNT && sizeof hint / sizeof *hint == FAIL_COUNT, "a line each");
    if (k >= 1 && k < FAIL_COUNT) set_job(head[k], true, detail.empty() ? hint[k] : std::string(hint[k]) + " (" + detail + ")");
}

static bool is_dir(const std::string &p) {
    struct stat st;
    return stat(p.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

// exefs: the folder with main and main.npdm; romfs: the folder with Archive (the game's data root). Found
// in the picked folder or a few levels below it (some folder layouts nest them). unusable: game packages there (NSP,
// XCI, NSZ, XCZ, NCA), which bros35 doesn't read. nup (if given): the first .nup package there (nup.h), which it does.
static void find_game(const std::string &dir, int depth, std::string &exefs, std::string &romfs, bool &unusable,
                      std::string *nup = NULL) {
    if (depth > 4 || (!exefs.empty() && !romfs.empty())) return;
    if (exefs.empty() && file_exists(dir + "/main") && file_exists(dir + "/main.npdm")) exefs = dir;
    if (romfs.empty() && is_dir(dir + "/Archive")) romfs = dir;
    DIR *d = opendir(dir.c_str());
    if (!d) return;
    std::vector<std::string> sub;
    while (struct dirent *e = readdir(d)) {
        std::string n = e->d_name;
        if (n[0] == '.') continue;
        std::string ext = n.size() > 4 ? n.substr(n.size() - 4) : "";
        for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
        if (ext == ".xci" || ext == ".nsp" || ext == ".nca" || ext == ".nsz" || ext == ".xcz") unusable = true;
        if (nup && nup->empty() && ext == ".nup" && !is_dir(dir + "/" + n)) *nup = dir + "/" + n;
        if (n != "Archive" && is_dir(dir + "/" + n)) sub.push_back(dir + "/" + n);
    }
    closedir(d);
    std::sort(sub.begin(), sub.end());
    for (auto &s : sub) find_game(s, depth + 1, exefs, romfs, unusable, nup);
}

// The ExeFS's own files (main, main.npdm, rtld, sdk, subsdk0-9): an exefs and a romfs extracted into one folder are
// told apart by them (issue #25: setup copied the whole folder as both, 7 GB twice where nothing is shared)
static bool is_exefs_file(const char *n, bool dir) {
    return !dir && (!strcmp(n, "main") || !strcmp(n, "main.npdm") || !strcmp(n, "rtld") || !strcmp(n, "sdk") ||
                    (!strncmp(n, "subsdk", 6) && n[6] >= '0' && n[6] <= '9' && !n[7]));
}
static bool not_exefs_file(const char *n, bool dir) { return !is_exefs_file(n, dir); }

static bool build_id_ok(const std::string &main_path) {
    FILE *f = fopen(main_path.c_str(), "rb");
    if (!f) return false;
    uint8_t id[8] = {0};
    fseek(f, 0x40, SEEK_SET);
    size_t n = fread(id, 1, 8, f);
    fclose(f);
    return n == 8 && is_supported_build_id(id);
}

// progress (the overlay's bar): the romfs copy (bytes)
static std::atomic<unsigned long long> g_done, g_total;
// The bar: copying is the first tenth, building the game code (runtime/gamebuild.c) the rest
static std::atomic<unsigned long long> g_phase_base;
static std::atomic<float> g_build_frac{-1};  // -1: not building
static std::atomic<bool> g_copy_skipped;                  // (only the game code to build: the bar is all of that)
static std::atomic<float> g_copy_share{0.1f};            // (1: an earlier copy's game code is used, nothing to build)
// what the setup does, for the overlay's words: from the player's folder, the game code again after an update, an
// earlier copy's files (find_earlier_copy, or such a folder picked)
enum { SETUP_NEW, SETUP_UPDATE, SETUP_EARLIER };
static std::atomic<int> g_setup_kind{SETUP_NEW};
static void setup_progress(uint64_t done, uint64_t) { g_done = g_phase_base + done; }
static void build_progress(double f, const char *step) {
    g_build_frac = (float)f;
    static const char *last;
    if (step != last) last = step, set_job(step);
}
static float extract_progress(void) {
    unsigned long long t = g_total, d = g_done;
    float s = g_copy_share, b = g_build_frac;
    float f = b >= 0 ? (g_copy_skipped ? b : s + (1 - s) * b) : t ? s * (float)((double)d / (double)t) : 0;
    return f < 0 ? 0 : f > 0.99f ? 0.99f : f;
}

// Builds the game code from the copied files (a few minutes); false = failed (the job line says so).
// Compiles at once: half the logical cores (about one per physical core; at most 16), a GB of RAM each with 2 left
// over. Not one per logical core: every core at full load for minutes is what brings down a PC with an unstable CPU
// (2026-10-31, an i9-14900K on a 2023 BIOS: 32 compiles, corrected machine-check errors all through, then a fatal one
// and a reboot, twice), and the PC stays usable meanwhile. LARECOMP_BUILD_JOBS=<n> sets it.
static std::string g_prepare_source;  // headless setup's validated source
static bool note_setup_source(void) {
    if (g_prepare_source.empty()) return true;
    FILE *f = fopen(".bros35-setup-source.tmp", "wb");
    if (!f) return false;
    bool ok = fwrite(g_prepare_source.data(), 1, g_prepare_source.size(), f) == g_prepare_source.size();
    ok = fclose(f) == 0 && ok;
    return ok && plat_replace_file(".bros35-setup-source.tmp", ".bros35-setup-source");
}

static bool build_game_code(void) {
    // Only record a source after its staged files passed validation. A failed pick must never certify old files.
    if (!note_setup_source()) { set_failure(FAIL_COPY); return false; }
    int cores = SDL_GetNumLogicalCPUCores(), ram_gb = SDL_GetSystemRAM() / 1024;
    int jobs = cores / 2;
    if (jobs > 16) jobs = 16;
    if (jobs > ram_gb - 2) jobs = ram_gb - 2;
    if (const char *e = getenv("LARECOMP_BUILD_JOBS")) jobs = atoi(e);
    if (jobs < 1) jobs = 1;
    GameBuildOpts o = {build_progress, jobs};
    char why[256] = "";
    g_build_frac = 0;
    bool ok = gamebuild_run(g_root.c_str(), &o, why, sizeof why);
    if (!ok) {
        fprintf(stderr, "[launcher] game code: %s\n", why);
        set_failure(FAIL_BUILD);
    }
    return ok;
}

// The game files of another copy (an earlier version's game dir, `from`) as they were set up there: hard links where
// the file system allows (no second copy; that copy stays as it was), and its game code when this build can load it.
// (Not an older version's romfs.bin: the game reads romfs/ itself.)
static bool take_copy(const std::string &from) {
    g_setup_kind = SETUP_EARLIER;
    std::string lib = from + "/" GAMELIB_NAME;
    bool reuse_code = gamelib_current(lib.c_str());
    g_copy_share = reuse_code ? 1.0f : 0.1f;
    rt_remove_game_files(g_root.c_str());  // (an interrupted setup's)
    mkdir(g_root.c_str(), 0755);
    unsigned long long rbytes = romfs_dir_bytes((from + "/romfs").c_str());
    g_total = rbytes;
    set_job("Bringing over your game files...");
    fprintf(stderr, "[launcher] game files from %s%s\n", from.c_str(), reuse_code ? " (game code too)" : "");
    if (!romfs_copy_tree((from + "/exefs").c_str(), (g_root + "/exefs").c_str(), NULL) ||
        !romfs_copy_tree((from + "/romfs").c_str(), (g_root + "/romfs").c_str(), setup_progress)) {
        set_failure(FAIL_COPY);
        return false;
    }
    g_phase_base = rbytes, g_done = rbytes;
    if (reuse_code && romfs_copy_file(lib.c_str(), (g_root + "/" GAMELIB_NAME).c_str(), NULL) &&
        romfs_copy_file((lib + ".id").c_str(), (g_root + "/" GAMELIB_NAME ".id").c_str(), NULL))
        return true;
    g_copy_share = 0.1f;
    return build_game_code();
}

// A .nup package (nup.h): checked (the package, then its exefs main's build id: version 1.0.2), then its exefs and
// romfs - the base with its updates laid over it - unpacked into the data root, each file's SHA-256 checked; then the
// game code is built as from folders. The player's .nup isn't changed.
static bool is_nup_file(const std::string &p) {
    std::string ext = p.size() > 4 ? p.substr(p.size() - 4) : "";
    for (auto &ch : ext) ch = (char)tolower((unsigned char)ch);
    struct stat st;
    return ext == ".nup" && stat(p.c_str(), &st) == 0 && S_ISREG(st.st_mode);
}
static bool setup_from_nup(const std::string &path) {
    char why[400] = "";
    set_job("Reading the .nup...");
    NupGame *g = nup_open_game(path.c_str(), why, sizeof why);
    if (!g) {
        fprintf(stderr, "[launcher] the .nup can't be used: %s\n", why);
        set_failure(FAIL_NUP, why);
        return false;
    }
    fprintf(stderr, "[launcher] game files from a .nup: %s (exefs %d files, romfs %d files, %.2f GB)\n", nup_summary(g),
            nup_exefs_files(g), nup_romfs_files(g), nup_romfs_bytes(g) / 1e9);
    uint8_t head[0x48];
    if (!nup_exefs_files(g) || !nup_romfs_files(g)) {
        set_failure(FAIL_NUP, !nup_exefs_files(g) ? "it holds no exefs" : "it holds no romfs");
        nup_close(g);
        return false;
    }
    if (nup_read_exefs_head(g, "main", head, sizeof head) != (long)sizeof head || !is_supported_build_id(head + 0x40)) {
        nup_close(g);
        set_failure(FAIL_VERSION, "the .nup's game isn't Super Mario Bros. 35 v1.0.0 or v1.0.2");
        return false;
    }
    rt_remove_game_files(g_root.c_str());  // (an earlier or interrupted setup's; removes the folder too)
    mkdir(g_root.c_str(), 0755);
    g_total = nup_romfs_bytes(g);
    set_job("Unpacking the game files...");
    bool ok = nup_extract(g, (g_root + "/exefs").c_str(), (g_root + "/romfs").c_str(), setup_progress, why, sizeof why);
    nup_close(g);
    if (!ok) {
        fprintf(stderr, "[launcher] unpacking the .nup: %s\n", why);
        set_failure(strstr(why, "room") ? FAIL_COPY : FAIL_NUP, why);
        return false;
    }
    std::string m = missing_game_data(g_root + "/romfs");
    if (!m.empty()) { set_failure(FAIL_MISSING, m); return false; }
    g_phase_base = (unsigned long long)g_total, g_done = (unsigned long long)g_total;
    return build_game_code();
}

static void prepare_game(void) {
    std::string src;
    pthread_mutex_lock(&g_lock);
    src = g_src;
    pthread_mutex_unlock(&g_lock);
    g_done = 0, g_total = 0, g_phase_base = 0, g_build_frac = -1, g_copy_skipped = false, g_copy_share = 0.1f;
    g_setup_kind = SETUP_NEW;
    std::string exefs, romfs;
    bool unusable = false;  // (game packages rather than its files)
    if (src.empty() && check_copied_files(g_root).empty()) {  // copied already (an update needs new game code)
        {
            std::string detail;  // (short of files: no use building the game code for them)
            if (check_game_files(g_root, &detail) == FILES_INCOMPLETE) { set_failure(FAIL_MISSING, detail); goto done; }
        }
        g_copy_skipped = true;
        if (file_exists(g_root + "/" GAMELIB_NAME ".id")) g_setup_kind = SETUP_UPDATE;  // (else a first setup cut short)
        if (!build_game_code()) goto done;
        goto check;
    }
    if (src.empty() && !g_earlier.empty()) {  // none here, an earlier copy's (find_earlier_copy)
        if (!take_copy(g_earlier + "/extracted")) goto done;
        goto check;
    }
    if (is_nup_file(src)) {  // a .nup chosen
        if (!setup_from_nup(src)) goto done;
        goto check;
    }
    set_job("Looking for the game files...");
    {
        std::string nup;
        find_game(src, 0, exefs, romfs, unusable, &nup);
        if ((exefs.empty() || romfs.empty()) && !nup.empty()) {  // a folder holding a .nup (and not the folders)
            if (!setup_from_nup(nup)) goto done;
            goto check;
        }
    }
    // one of the two chosen itself (romfs/ or exefs/): the other is usually beside it (not another game's beside it)
    if (exefs.empty() != romfs.empty()) {
        std::string e = exefs, r = romfs;
        bool u = false;
        find_game(parent_dir(src), 3, e, r, u);
        if (exefs.empty() && !e.empty() && build_id_ok(e + "/main")) exefs = e;
        if (romfs.empty()) romfs = r;
    }
    if (exefs.empty() || romfs.empty()) {
        set_failure(unusable && exefs.empty() && romfs.empty() ? FAIL_UNUSABLE : exefs.empty() && !romfs.empty() ? FAIL_NO_EXEFS :
                    romfs.empty() && !exefs.empty() ? FAIL_NO_ROMFS : FAIL_NOT_FOUND);
        goto done;
    }
    if (!build_id_ok(exefs + "/main")) { set_failure(FAIL_VERSION); goto done; }
    {
        std::string m = missing_game_data(romfs);  // (the chosen romfs short of files: said before copying any)
        if (!m.empty()) { set_failure(FAIL_MISSING, m); goto done; }
    }
    {
        // (the picked folder can't be bros35's own copy: setting up again deletes that first)
        char a[4096], b[4096];
        mkdir(g_root.c_str(), 0755);
        if (realpath(exefs.c_str(), a) && realpath(g_root.c_str(), b) && !strncmp(a, b, strlen(b)) &&
            (a[strlen(b)] == '/' || a[strlen(b)] == '\\' || !a[strlen(b)])) {
            set_failure(FAIL_NOT_FOUND);
            goto done;
        }
        // another bros35's folder picked (an earlier version unpacked elsewhere): its files as set up there, and its
        // saves where this copy has none (its settings were read already: the window's)
        std::string dir = parent_dir(exefs);
        if (parent_dir(romfs) == dir && check_copied_files(dir).empty()) {
            if (!take_copy(dir)) goto done;
            rt_copy_saves(parent_dir(dir).c_str(), false);
            goto check;
        }
        rt_remove_game_files(g_root.c_str());  // (an earlier or interrupted setup's; removes the folder too)
        mkdir(g_root.c_str(), 0755);
        unsigned long long rbytes = romfs_dir_bytes(romfs.c_str());
        g_total = rbytes;
        set_job("Copying the game files...");
        char re[4096], rr[4096];  // (the exefs and romfs extracted into one folder: each copy only its own files)
        bool one = realpath(exefs.c_str(), re) && realpath(romfs.c_str(), rr) && !strcmp(re, rr);
        if (one) fprintf(stderr, "[launcher] the exefs and romfs are one folder: copied apart\n");
        if (!romfs_copy_tree_filtered(exefs.c_str(), (g_root + "/exefs").c_str(), NULL, one ? is_exefs_file : NULL) ||
            !romfs_copy_tree_filtered(romfs.c_str(), (g_root + "/romfs").c_str(), setup_progress,
                                      one ? not_exefs_file : NULL)) {
            set_failure(FAIL_COPY);
            goto done;
        }
        g_phase_base = rbytes, g_done = rbytes;
        if (!build_game_code()) goto done;
    }
check:
    {
        std::string detail, why = check_game_files(g_root, &detail);
        if (why.empty()) set_job("Game files ready."), rt_note_copy();
        else set_failure(why.find("version") != std::string::npos ? FAIL_VERSION : FAIL_MISSING, detail);
    }
done:
    pthread_mutex_lock(&g_lock);
    g_busy = false;
    pthread_mutex_unlock(&g_lock);
}

static void *extract_thread(void *) {
    prepare_game();
    return NULL;
}

extern "C" bool prime_game_ready(const char *root) { return check_game_files(root).empty(); }

// Reuse the UI's setup state and progress, but never initialize its SDL window, Vulkan, audio or dialogs.
static std::string setup_source(const char *source) {
    std::string path = source ? source : "", result = std::to_string(path.size()) + ":" + path + "\n";
    struct stat st;
    const char *names[] = {"", "/exefs/main", "/exefs/sdk", "/exefs/main.npdm", "/main", "/sdk", "/main.npdm"};
    for (const char *name : names)
        if (!path.empty() && !stat((path + name).c_str(), &st))
            result += std::string(name) + ":" + std::to_string((long long)st.st_size) + ":" +
                      std::to_string((long long)st.st_mtime) + "\n";
    return result + "0:\n0:\n";  // (two empty fields: a stamp written by an earlier version still matches)
}

extern "C" int prime_prepare(const char *source) {
    g_root = "extracted";
    g_src = source ? source : "";
    g_job_failed = false;
    g_job.clear();
    g_job_hint.clear();
    remove_package_setup();
    std::string stamp = setup_source(source), previous;
    if (FILE *f = fopen(".bros35-setup-source", "rb")) {
        char buf[1024]; size_t n;
        while ((n = fread(buf, 1, sizeof buf, f))) previous.append(buf, n);
        fclose(f);
    }
    if (previous == stamp && check_copied_files(g_root).empty() &&
        (!is_dir(g_root + "/romfs") || missing_game_data(g_root + "/romfs").empty())) {
        if (prime_game_ready(g_root.c_str())) {
            const char *ini = getenv("LARECOMP_SETTINGS");
            if (!ini || !*ini) ini = "bros35.ini";
            if (!file_exists(ini)) { settings_load(); settings_save(); }
            if (!file_exists(ini)) return 1;
            return printf("progress 1.0000 Game files ready.\n") < 0 || fflush(stdout) ? 1 : 0;
        }
        g_src.clear();  // retry/rebuild game code from the already validated files
    }
    g_prepare_source = stamp;
    g_busy = true;
    pthread_t worker;
    if (pthread_create(&worker, NULL, extract_thread, NULL)) return 1;
    float last = -1;
    std::string last_job;
    uint64_t last_time = 0;
    for (;;) {
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy, failed = g_job_failed;
        std::string job = g_job, hint = g_job_hint;
        pthread_mutex_unlock(&g_lock);
        float progress = extract_progress();
        uint64_t now = plat_now_ns();
        if (progress > last + 0.001f || job != last_job || now - last_time > 1000000000ull || !busy) {
            if (progress < last) progress = last;
            // A disconnected launcher's pipe means cancellation too (Linux SIGPIPE is ignored in main).
            if (printf("progress %.4f %s\n", progress, job.c_str()) < 0 || fflush(stdout))
                exit(130);  // gamebuild's atexit handler ends its subprocess groups
            last = progress, last_job = job, last_time = now;
        }
        if (!busy) {
            pthread_join(worker, NULL);
            if (failed) fprintf(stderr, "[setup] %s: %s\n", job.c_str(), hint.c_str());
            if (failed || !prime_game_ready(g_root.c_str()) || !note_setup_source()) return 1;
            const char *ini = getenv("LARECOMP_SETTINGS");
            if (!ini || !*ini) ini = "bros35.ini";
            if (!file_exists(ini)) { settings_load(); settings_save(); }
            if (!file_exists(ini)) return 1;
            return printf("progress 1.0000 Game files ready.\n") < 0 || fflush(stdout) ? 1 : 0;
        }
        plat_sleep_until_ns(now + 100000000ull);
    }
}

// ------------------------------------------------------------------ folder dialog (SDL calls back on any thread)
static void SDLCALL picked(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_src = files[0];
    pthread_mutex_unlock(&g_lock);
}

// ------------------------------------------------------------------ background: a course, drawn
// The start screen's backdrop is drawn here, from shapes (nothing of the game's art ships with bros35): an NES-blue sky
// with clouds drifting by, hills and bushes, a row of floating blocks - the ? blocks' color cycling gold to brown and
// back, now and then one bumping up a spinning coin - a pipe, and brick ground along the bottom, where the status and
// version lines sit. Sizes follow the window's height (u: one block); a wider window shows more sky and ground.
static const ImU32 SKY_TOP = IM_COL32(92, 148, 252, 255), SKY_LOW = IM_COL32(132, 182, 255, 255);
static const ImU32 INK = IM_COL32(20, 14, 34, 255);  // (every shape's outline)

static float scene_ground_y(ImVec2 ds) { return ds.y - ds.y * (104.0f / 720); }

// The top half of an ellipse standing on y (a hill, a bush's puff), outlined
static void dome(ImDrawList *dl, float cx, float y, float rx, float ry, ImU32 fill, float ol) {
    ImVec2 pts[40];
    for (int i = 0; i < 40; i++) {
        float a = 3.14159265f * i / 39;
        pts[i] = ImVec2(cx - cosf(a) * rx, y - sinf(a) * ry);
    }
    dl->AddConvexPolyFilled(pts, 40, fill);
    if (ol > 0) dl->AddPolyline(pts, 40, INK, ImDrawFlags_None, ol);
}

// A cloud: puffs over a flat bottom, a light blue shade underneath, outlined (w: its width)
static void cloud(ImDrawList *dl, float x, float y, float w, float ol) {
    const float puffs[][3] = {{0.18f, 0.02f, 0.20f}, {0.42f, -0.14f, 0.27f}, {0.66f, -0.04f, 0.22f}, {0.84f, 0.06f, 0.16f}};
    for (int pass = 0; pass < 3; pass++)  // outline, white, shade
        for (const auto &p : puffs) {
            ImVec2 c(x + p[0] * w, y + p[1] * w);
            float r = p[2] * w;
            if (pass == 0) dl->AddCircleFilled(c, r + ol, INK, 28);
            else if (pass == 1) dl->AddCircleFilled(c, r, IM_COL32(255, 255, 255, 255), 28);
            else dl->AddCircleFilled(ImVec2(c.x + r * 0.12f, c.y + r * 0.28f), r * 0.62f, IM_COL32(198, 226, 255, 255), 24);
        }
    for (const auto &p : puffs)  // (the white over the shade's top again: the shade only shows low)
        dl->AddCircleFilled(ImVec2(x + p[0] * w - p[2] * w * 0.12f, y + p[1] * w - p[2] * w * 0.18f), p[2] * w * 0.8f,
                            IM_COL32(255, 255, 255, 255), 24);
}

// A brick block (the ground's, the floating row's): mortar lines, a light top edge, outlined
static void brick(ImDrawList *dl, ImVec2 a, float u, float ol) {
    ImVec2 b(a.x + u, a.y + u);
    dl->AddRectFilled(a, b, IM_COL32(200, 76, 12, 255));
    dl->AddRectFilled(a, ImVec2(b.x, a.y + u * 0.08f), IM_COL32(252, 160, 108, 255));
    ImU32 m = IM_COL32(60, 18, 4, 255);
    float t = fmaxf(1.0f, u * 0.05f);
    dl->AddLine(ImVec2(a.x, a.y + u * 0.5f), ImVec2(b.x, a.y + u * 0.5f), m, t);
    dl->AddLine(ImVec2(a.x + u * 0.5f, a.y), ImVec2(a.x + u * 0.5f, a.y + u * 0.5f), m, t);
    dl->AddLine(ImVec2(a.x + u * 0.25f, a.y + u * 0.5f), ImVec2(a.x + u * 0.25f, b.y), m, t);
    dl->AddLine(ImVec2(a.x + u * 0.75f, a.y + u * 0.5f), ImVec2(a.x + u * 0.75f, b.y), m, t);
    dl->AddRect(a, b, INK, 0, 0, ol);
}

// A ? block in its color of the moment (the game's cycle: gold, amber, brown, amber), rivets in the corners
static void question_block(ImDrawList *dl, ImVec2 a, float u, float ol, ImFont *font, double t) {
    static const ImU32 cyc[4] = {IM_COL32(252, 188, 60, 255), IM_COL32(228, 148, 40, 255), IM_COL32(172, 92, 20, 255),
                                 IM_COL32(228, 148, 40, 255)};
    int ph = (int)(fmod(t, 1.2) / 1.2 * 6);  // (gold half the time)
    ImU32 fill = cyc[ph < 3 ? 0 : ph - 2];
    ImVec2 b(a.x + u, a.y + u);
    dl->AddRectFilled(a, b, fill, u * 0.08f);
    dl->AddRectFilled(ImVec2(a.x + u * 0.06f, a.y + u * 0.06f), ImVec2(b.x - u * 0.06f, a.y + u * 0.13f),
                      IM_COL32(255, 236, 170, 140));
    float rv = u * 0.07f;
    for (float fx : {0.14f, 0.86f})
        for (float fy : {0.14f, 0.86f})
            dl->AddRectFilled(ImVec2(a.x + u * fx - rv * 0.5f, a.y + u * fy - rv * 0.5f),
                              ImVec2(a.x + u * fx + rv * 0.5f, a.y + u * fy + rv * 0.5f), IM_COL32(90, 40, 8, 255));
    if (font) {
        float fs = u * 0.62f;
        ImVec2 qs = font->CalcTextSizeA(fs, FLT_MAX, 0, "?");
        ImVec2 q(a.x + (u - qs.x) * 0.5f + u * 0.03f, a.y + (u - qs.y) * 0.5f + u * 0.04f);
        dl->AddText(font, fs, ImVec2(q.x + u * 0.05f, q.y + u * 0.05f), IM_COL32(90, 40, 8, 255), "?");
        dl->AddText(font, fs, q, IM_COL32(255, 244, 214, 255), "?");
    }
    dl->AddRect(a, b, INK, u * 0.08f, 0, ol);
}

// A coin seen turning (phase: 0..1 one turn), outlined
static void coin(ImDrawList *dl, ImVec2 c, float r, float phase, float ol, float alpha = 1) {
    float w = fabsf(cosf(phase * 6.2831853f));
    float rx = fmaxf(r * 0.62f * w, r * 0.12f);
    int a = (int)(255 * alpha);
    dl->AddEllipseFilled(c, ImVec2(rx + ol, r + ol), IM_COL32(20, 14, 34, a));
    dl->AddEllipseFilled(c, ImVec2(rx, r), IM_COL32(252, 196, 40, a));
    if (w > 0.35f) dl->AddRectFilled(ImVec2(c.x - rx * 0.18f, c.y - r * 0.55f), ImVec2(c.x + rx * 0.18f, c.y + r * 0.55f),
                                     IM_COL32(255, 244, 190, a));
}

// A pipe standing on y (w: its width, h: its height above y), with its lip and shine
static void pipe(ImDrawList *dl, float cx, float y, float w, float h, float ol) {
    ImU32 g = IM_COL32(64, 176, 40, 255), dk = IM_COL32(20, 100, 20, 255), lt = IM_COL32(176, 240, 120, 255);
    float bw = w * 0.86f, lip = w * 0.42f;
    ImVec2 a(cx - bw * 0.5f, y - h + lip), b(cx + bw * 0.5f, y);
    dl->AddRectFilled(a, b, g);
    dl->AddRectFilled(ImVec2(a.x + bw * 0.12f, a.y), ImVec2(a.x + bw * 0.24f, b.y), lt);
    dl->AddRectFilled(ImVec2(b.x - bw * 0.2f, a.y), ImVec2(b.x - bw * 0.1f, b.y), dk);
    dl->AddRect(a, b, INK, 0, 0, ol);
    ImVec2 la(cx - w * 0.5f, y - h), lb(cx + w * 0.5f, y - h + lip);
    dl->AddRectFilled(la, lb, g);
    dl->AddRectFilled(ImVec2(la.x + w * 0.1f, la.y), ImVec2(la.x + w * 0.22f, lb.y), lt);
    dl->AddRectFilled(ImVec2(lb.x - w * 0.18f, la.y), ImVec2(lb.x - w * 0.08f, lb.y), dk);
    dl->AddRect(la, lb, INK, 0, 0, ol);
}

static void scene_draw(ImDrawList *dl, ImVec2 ds, ImFont *glyphs) {
    double t = ImGui::GetTime();
    float u = ds.y / 12.5f, ol = fmaxf(1.5f, ds.y / 360), gy = scene_ground_y(ds);
    dl->AddRectFilledMultiColor(ImVec2(0, 0), ds, SKY_TOP, SKY_TOP, SKY_LOW, SKY_LOW);
    // clouds drifting left at their own speeds, wrapping around
    const float clouds[][3] = {{0.08f, 0.14f, 2.6f}, {0.46f, 0.08f, 3.4f}, {0.74f, 0.22f, 2.2f}, {0.30f, 0.30f, 1.8f},
                               {0.92f, 0.06f, 2.9f}};
    for (int i = 0; i < 5; i++) {
        float w = clouds[i][2] * u, span = ds.x + w * 2;
        float x = fmodf(clouds[i][0] * span - (float)t * u * (0.18f + 0.05f * i), span);
        if (x < 0) x += span;
        cloud(dl, x - w, clouds[i][1] * ds.y + u * 0.6f, w, ol);
    }
    // hills (a big one and a small one, again and again across), then bushes
    for (float x = -0.05f * ds.x; x < ds.x + 6 * u; x += 13 * u) {
        dome(dl, x + 2.5f * u, gy, 3.0f * u, 2.2f * u, IM_COL32(72, 168, 56, 255), ol);
        dl->AddEllipseFilled(ImVec2(x + 2.0f * u, gy - 1.5f * u), ImVec2(u * 0.12f, u * 0.32f), IM_COL32(24, 96, 24, 255));
        dl->AddEllipseFilled(ImVec2(x + 2.9f * u, gy - 1.6f * u), ImVec2(u * 0.12f, u * 0.32f), IM_COL32(24, 96, 24, 255));
        dome(dl, x + 8.6f * u, gy, 1.8f * u, 1.2f * u, IM_COL32(88, 188, 64, 255), ol);
    }
    for (float x = 4.8f * u; x < ds.x + 4 * u; x += 11 * u)
        for (int k = 0; k < 3; k++)
            dome(dl, x + k * 0.75f * u, gy, 0.62f * u, (k == 1 ? 0.78f : 0.6f) * u, IM_COL32(120, 216, 72, 255), ol);
    // the ground: two rows of bricks to the bottom
    for (float y = gy; y < ds.y; y += u)
        for (float x = 0; x < ds.x; x += u) brick(dl, ImVec2(x, y), u, ol);
    // a pipe on the right
    pipe(dl, ds.x - 3.2f * u, gy, 1.6f * u, 2.1f * u, ol);
    // the floating row: ? brick ? brick ?, its ? blocks bumping up a coin in turn
    float row_x = ds.x * 0.5f + fmaxf(0, ds.x - ds.y * 16 / 9) * 0.25f + 1.5f * u, row_y = gy - 4.2f * u;
    const double bump_every = 2.6, bump_len = 0.28, coin_len = 0.75;
    int turn = (int)(t / bump_every);
    double since = t - turn * bump_every;
    for (int i = 0; i < 5; i++) {
        ImVec2 a(row_x + i * u, row_y);
        if (i % 2) { brick(dl, a, u, ol); continue; }
        int q = i / 2;  // (which ? block: 0..2)
        bool mine = turn % 3 == q;
        if (mine && since < coin_len) {  // its coin: up, spinning, fading
            float f = (float)(since / coin_len);
            float cy = row_y - u * 0.3f - u * 2.2f * sinf(f * 1.7f);
            coin(dl, ImVec2(a.x + u * 0.5f, cy), u * 0.42f, f * 3, ol, f < 0.7f ? 1 : (1 - f) / 0.3f);
        }
        if (mine && since < bump_len) a.y -= u * 0.3f * sinf((float)(since / bump_len) * 3.14159265f);
        question_block(dl, a, u, ol, glyphs, t);
    }
    // coins floating over the bricks, turning
    for (int i = 0; i < 2; i++)
        coin(dl, ImVec2(row_x + (i * 2 + 1.5f) * u, row_y - 1.1f * u + sinf((float)t * 2 + i) * u * 0.08f), u * 0.36f,
             (float)fmod(t * 0.9 + i * 0.5, 1.0), ol);
}

// ------------------------------------------------------------------ screen
static ImFont *g_font_title, *g_font_menu, *g_font_small;
enum Page { MAIN, SETTINGS, SETUP };  // SETTINGS: the in-game menu's tabs (runtime/ui/menu.mm)
static int g_refocus = MAIN;  // back on the main page: select the item of the page we came from (controllers)

// A big menu line: gold + a turning coin when focused / hovered (keyboard, gamepad or mouse), gray when disabled
static bool g_menu_small;  // sub pages: buttons in the small font
void menu_tabs_draw(float scale, ImFont *font, ImFont *font_big, bool in_game, void (*prelaunch)(float));  // menu.mm
bool menu_window_header(float scale, ImFont *title_font);  // menu.mm
bool menu_key_event(const SDL_Event *e, void (*emit)(ImGuiKey key, bool down, void *ctx), void *ctx);  // menu.mm
void menu_tabs_focus(bool first_tab);
extern int g_tab_request_ext;
extern "C" void menu_apply_window_requests(void *sdl_window);
extern "C" int g_start_screen;  // runtime/hle/game.c: the start screen is up (no game loaded: don't read its memory)
static float g_menu_gap = 0.35f;  // space under each item, in line heights

// The first PLAY ever (settings.menu_tip_seen): a note on opening the bros35 menu in game (it isn't obvious),
// OK starts the game. Returns true once OK is pressed. (LAS Recomp asked "authentic 16:9 or unlocked?" first; the
// Aspect ratio setting only matters on windows wider than 16:9, so that isn't asked.)
static bool g_tip_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:tip)
static bool g_update_test;  // (LARECOMP_LAUNCHER_SHOT=<frame>:update)
static bool menu_tip(float s) {
    bool go = false;
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.8f, 760 * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::panel);
    bool open = ImGui::BeginPopupModal("##menutip", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if (open) {
        ImGui::SetWindowFontScale(1.25f);
        // both sticks pressed in first (Steam keeps the home button for its overlay), then the home button
        static const char *const home[] = {"Home button", "Xbox button", "PlayStation button"};  // (bind_label_family)
        static const char *const sticks[] = {"both sticks pressed in", "LS + RS pressed in", "L3 + R3"};
        ImGui::PushTextWrapPos(0);
        ImGui::TextUnformatted("bros35 has its own menu: resolution, HDR, sound, controls, online play and more.");
        ImGui::Spacing();
        int fam = bind_label_family() % 3;
        ImGui::Text("Open it in game with F1, or on a controller with %s (or the %s).", sticks[fam], home[fam]);
        ImGui::PopTextWrapPos();
        ImGui::Dummy(ImVec2(0, 14 * s));
        ImGui::SetCursorPosX((ImGui::GetWindowWidth() - 180 * s) * 0.5f);
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("OK", ImVec2(180 * s, 44 * s)) || ImGui::IsKeyPressed(ImGuiKey_Enter) ||
            ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown)) {
            g_settings.menu_tip_seen = true;
            settings_save();
            ImGui::CloseCurrentPopup();
            go = true;
        }
        ImGui::EndPopup();
    }
    return go;
}

// The start screen's UPDATE item (issue #36, runtime/update.c): what's new, then Update now (installed here, then
// restarted) or, where this copy can't install it, the release page
static void update_popup(float s) {
    ImVec2 ds = ImGui::GetIO().DisplaySize;
    ImGui::SetNextWindowPos(ImVec2(ds.x * 0.5f, ds.y * 0.5f), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(fminf(ds.x * 0.85f, 900 * s), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(36 * s, 28 * s));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 16 * s);
    ImGui::PushStyleColor(ImGuiCol_PopupBg, theme::panel);
    bool open = ImGui::BeginPopupModal("##update", NULL, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
                                       ImGuiWindowFlags_NoMove | ImGuiWindowFlags_AlwaysAutoResize);
    ImGui::PopStyleColor();
    ImGui::PopStyleVar(2);
    if (!open) return;
    UpdateInfo u;
    char msg[300];
    int st = update_state(&u, NULL, msg, sizeof msg);
    ImGui::SetWindowFontScale(1.15f);
    ImGui::PushFont(g_font_menu);
    ImGui::TextColored(theme::heading, "bros35 %s", u.tag[0] == 'v' ? u.tag + 1 : u.tag);
    ImGui::PopFont();
    ImGui::PushTextWrapPos(0);
    if (u.name[0]) ImGui::TextUnformatted(u.name);
    ImGui::Spacing();
    if (st == UPD_FAILED) {
        ImGui::TextColored(theme::warn, "%s", msg);
        ImGui::TextDisabled("bros35 is as it was. The release page has the download.");
    } else {
        for (int i = 0; i < u.nnews; i++) ImGui::BulletText("%s", u.news[i]);
        ImGui::Spacing();
        ImGui::TextDisabled(u.installs ? "Your game files, saves and settings stay. bros35 restarts by itself."
                                       : "Download it from the release page (this copy can't update itself).");
    }
    ImGui::PopTextWrapPos();
    ImGui::Dummy(ImVec2(0, 14 * s));
    float bw = 260 * s, bh = 44 * s;
    if (st == UPD_AVAILABLE && u.installs) {
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Update now", ImVec2(bw, bh))) update_install_start(), ImGui::CloseCurrentPopup();
        ImGui::SameLine();
    }
    if (ImGui::Button(u.installs && st != UPD_FAILED ? "Release notes" : "Open the release page", ImVec2(bw, bh)))
        SDL_OpenURL(u.page);
    ImGui::SameLine();
    if (ImGui::Button("Not now", ImVec2(bw * 0.7f, bh)) || ImGui::IsKeyPressed(ImGuiKey_Escape, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false))
        ImGui::CloseCurrentPopup();
    ImGui::EndPopup();
}

// Start-screen text, as the game's own: a dark drop down and right (drop), a dark outline all around (o), then the
// text (o, drop 0: plain)
static void outlined_text(ImDrawList *dl, ImFont *font, float size, ImVec2 p, ImU32 col, const char *t, float o,
                          float drop, int alpha = 255) {
    ImU32 ink = (INK & 0x00FFFFFF) | (ImU32)alpha << 24;
    if (drop > 0) dl->AddText(font, size, ImVec2(p.x + drop, p.y + drop), ink, t);
    if (o > 0)
        for (int dx = -1; dx <= 1; dx++)
            for (int dy = -1; dy <= 1; dy++)
                if (dx || dy) dl->AddText(font, size, ImVec2(p.x + dx * o, p.y + dy * o), ink, t);
    dl->AddText(font, size, p, col, t);
}

// The same with a top-to-bottom color gradient on the text (top == bottom: flat); o: the outline (0: none)
static void text_fx(ImDrawList *dl, ImFont *font, float size, ImVec2 p, ImU32 top, ImU32 bottom, const char *t,
                    float o) {
    outlined_text(dl, font, size, p, 0, t, o, o * 1.6f);  // (the drop and the outline; the text itself below)
    int v0 = dl->VtxBuffer.Size;
    dl->AddText(font, size, p, top, t);
    if (top == bottom) return;
    float y0 = p.y + size * 0.2f, y1 = p.y + size * 0.85f;
    for (int i = v0; i < dl->VtxBuffer.Size; i++) {
        float f = (dl->VtxBuffer[i].pos.y - y0) / (y1 - y0);
        f = f < 0 ? 0 : f > 1 ? 1 : f;
        ImVec4 a = ImGui::ColorConvertU32ToFloat4(top), b = ImGui::ColorConvertU32ToFloat4(bottom);
        dl->VtxBuffer[i].col = ImGui::ColorConvertFloat4ToU32(ImVec4(a.x + (b.x - a.x) * f, a.y + (b.y - a.y) * f,
                                                                     a.z + (b.z - a.z) * f, a.w + (b.w - a.w) * f));
    }
}

// Text with extra space between the letters (the title's RECOMPILED), outlined (o); returns its width
static float text_spaced(ImDrawList *dl, ImFont *font, float size, ImVec2 p, ImU32 col, const char *t, float spacing,
                         float o) {
    float x = p.x;
    for (const char *c = t; *c; c++) {
        char ch[2] = {*c, 0};
        outlined_text(dl, font, size, ImVec2(x, p.y), col, ch, o, o * 1.6f);
        x += font->CalcTextSizeA(size, FLT_MAX, 0, ch).x + (c[1] ? spacing : 0);
    }
    return x - p.x;
}

// split .. split_end: that part of the label in its own colour (PLAY's choice: Vanilla in vanilla cream)
static bool menu_item(const char *label, bool enabled, bool *hovered = NULL, const char *split = NULL, ImU32 col2 = 0,
                      const char *split_end = NULL) {
    ImGui::PushFont(g_menu_small ? g_font_small : g_font_menu);
    ImGui::BeginDisabled(!enabled);
    ImVec2 at = ImGui::GetCursorScreenPos();
    // (the ID from the label's fixed part: PLAY's changes with the seed shown, and a new ID loses the selection)
    ImGui::PushID(label, split ? split : label + strlen(label));
    ImVec2 sz = ImGui::CalcTextSize(label);
    // (EnableNav: otherwise an InvisibleButton can't be reached with the d-pad / arrow keys - ImGui 1.91)
    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));  // (the coin shows the selection, no box)
    bool clicked = ImGui::InvisibleButton("##b", ImVec2(sz.x + 40, sz.y + 6), ImGuiButtonFlags_EnableNav);
    ImGui::PopStyleColor();
    bool hot = ImGui::IsItemFocused() || ImGui::IsItemHovered();
    ImGui::PopID();
    if (hovered) *hovered = hot;
    ImU32 col = !enabled ? IM_COL32(176, 184, 210, 255) : hot ? theme::u32(theme::accent) : IM_COL32(255, 255, 255, 255);
    ImDrawList *dl = ImGui::GetWindowDrawList();
    if (hot && enabled) {  // the selected item: a coin turning left of it, the item riding up a little
        float r = sz.y * 0.42f, ph = (float)fmod(ImGui::GetTime() * 0.8, 1.0);
        coin(dl, ImVec2(at.x - sz.y * 0.9f, at.y + sz.y * 0.48f), r, ph, fmaxf(1.5f, sz.y * 0.07f));
        at.y -= sz.y * 0.06f * (0.5f + 0.5f * sinf((float)ImGui::GetTime() * 5));
    }
    // (outlined like the title, NES-style: readable over the sky and the bricks)
    float o = enabled ? sz.y * 0.075f : sz.y * 0.05f;
    ImU32 col_b = hot && enabled ? IM_COL32(255, 160, 20, 255) : col;
    if (split && enabled) {
        std::string head(label, split - label);
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), at, col, col_b, head.c_str(), o);
        std::string mid = split_end ? std::string(split, split_end - split) : std::string(split);
        ImVec2 p2(at.x + ImGui::CalcTextSize(label, split).x, at.y);
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), p2, col2, col2, mid.c_str(), o);
        if (split_end)
            text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), ImVec2(at.x + ImGui::CalcTextSize(label, split_end).x, at.y),
                    col, col, split_end, o);
    } else
        text_fx(dl, ImGui::GetFont(), ImGui::GetFontSize(), at, col, col_b, label, o);
    if (g_menu_gap >= 0) ImGui::Dummy(ImVec2(0, sz.y * g_menu_gap));  // line spacing
    else ImGui::SetCursorPosY(ImGui::GetCursorPosY() + sz.y * g_menu_gap);  // (tighter than the font's line height)
    ImGui::EndDisabled();
    ImGui::PopFont();
    return clicked;
}

// Controllers, as in the in-game menu (runtime/ui/menu.mm): read straight from SDL; A confirms, B goes back (the face
// buttons as the Face buttons setting has them: bind_face_label); d-pad / left stick move.
// (ImGui's own SDL gamepad handling is switched off: it used the Xbox layout and, per the user, didn't work on the
// start screen.)
static ImGuiKey launcher_pad_key(SDL_JoystickID which, Uint8 b) {
    switch (bind_face_label(which, b)) {
    case BIND_A: return ImGuiKey_GamepadFaceDown;   // activate
    case BIND_B: return ImGuiKey_GamepadFaceRight;  // back
    case BIND_X: return ImGuiKey_GamepadFaceUp;
    case BIND_Y: return ImGuiKey_GamepadR3;  // (not FaceLeft: ImGui's window-switching key - menu.mm key_from_pad)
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

static void launcher_pad_open_all(void) {
    int n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    for (int i = 0; ids && i < n; i++) SDL_OpenGamepad(ids[i]);
    SDL_free(ids);
}

// true when the event was a controller event (handled here)
static bool launcher_pad_event(const SDL_Event &e) {
    ImGuiIO &io = ImGui::GetIO();
    switch (e.type) {
    case SDL_EVENT_GAMEPAD_ADDED:
        SDL_OpenGamepad(e.gdevice.which);
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
        return true;
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN: case SDL_EVENT_GAMEPAD_BUTTON_UP: {
        ImGuiKey k = launcher_pad_key(e.gbutton.which, e.gbutton.button);
        if (k != ImGuiKey_None) io.AddKeyEvent(k, e.type == SDL_EVENT_GAMEPAD_BUTTON_DOWN);
        return true;
    }
    case SDL_EVENT_GAMEPAD_AXIS_MOTION: {
        float v = e.gaxis.value / 32767.0f;
        // the left stick also works as the d-pad (ImGui moves between items with the d-pad only; the stick scrolls):
        // pressed past half way, released under 0.3
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX || e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            static bool held[4];  // left, right, up, down
            bool x = e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX;
            int neg = x ? 0 : 2, pos = neg + 1;
            const ImGuiKey keys[4] = {ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadDpadRight, ImGuiKey_GamepadDpadUp,
                                      ImGuiKey_GamepadDpadDown};
            for (int i : {neg, pos}) {
                float m = i == neg ? -v : v;
                bool now = held[i] ? m > 0.3f : m > 0.5f;
                if (now != held[i]) { held[i] = now; io.AddKeyEvent(keys[i], now); }
            }
        }
        if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTX) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickLeft, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickRight, v > 0.3f, v > 0.3f ? v : 0);
        } else if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFTY) {
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickUp, v < -0.3f, v < -0.3f ? -v : 0);
            io.AddKeyAnalogEvent(ImGuiKey_GamepadLStickDown, v > 0.3f, v > 0.3f ? v : 0);
        }
        return true;
    }
    default: return false;
    }
}

// Returns when PLAY is chosen; QUIT exits.
// Settings' first tab, on the start screen only: the extracted game files (size, delete) and the user's own Switch
// fonts (import / back to the substitute)
// Open a folder in Finder / Explorer (relative paths are in the data root, the working directory)
static void reveal_folder(const std::string &dir) {
    std::string path = dir;
    bool abs = !path.empty() && (path[0] == '/' || path[0] == '\\' || (path.size() > 1 && path[1] == ':'));
    if (!abs) path = std::string(rt_data_root()) + "/" + path;
    std::string url = "file://";
    if (path[0] != '/') url += "/";  // (Windows: file:///C:/...)
    for (char ch : path) {
        if (ch == '\\') ch = '/';
        if (ch == ' ') url += "%20";
        else if (ch == '%') url += "%25";
        else if (ch == '#') url += "%23";
        else url += ch;
    }
    SDL_OpenURL(url.c_str());
}

static SDL_Window *g_launcher_win;
static bool g_files_deleted;  // set here: the start screen goes back to setting the game files up
// Prelaunch, "Saves": where bros35's save is, and a save imported from a Switch emulator or a folder
// (runtime/saveimport.c) - the current one moved aside as a backup, listed with the others to go back to.
// LARECOMP_LAUNCHER_SHOT=<frame>:askimport (test): the list; :askimport<n> the question for its n-th; :import<n> that
// one imported, as if Import was chosen.
static std::string g_save_pick;  // (the folder dialog's pick: SDL calls back on any thread - under g_lock)
static void SDLCALL picked_save_folder(void *, const char *const *files, int) {
    if (!files || !files[0]) return;
    pthread_mutex_lock(&g_lock);
    g_save_pick = files[0];
    pthread_mutex_unlock(&g_lock);
}

static std::string when(long long t) {  // "Feb 6, 2026, 23:00"
    time_t tt = (time_t)t;
    struct tm *tm = localtime(&tt);
    char b[64];
    if (!tm || !strftime(b, sizeof b, "%b %d, %Y, %H:%M", tm)) return "?";
    if (b[4] == '0') memmove(b + 4, b + 5, strlen(b + 5) + 1);  // (Feb 6, not Feb 06)
    return b;
}

static std::string save_label(const FoundSave &s) {  // "Eden (joe) - Feb 6, 2026, 23:00 - 266 KB"
    std::string l = !strcmp(s.from, "Backup") ? "Your save before an import" : s.from;
    if (s.user[0]) l += std::string(" (") + s.user + ")";
    char sz[32];
    snprintf(sz, sizeof sz, "%.0f KB", s.bytes / 1024.0 < 1 ? 1 : s.bytes / 1024.0);
    return l + " - " + when(s.mtime) + " - " + sz;
}

static bool own_save(void) {  // (bros35 has a save: what an import moves aside)
    std::string d = std::string(saves_dir()) + "/save_0";
    DIR *dir = opendir(d.c_str());
    bool any = false;
    struct dirent *e;
    while (dir && !any && (e = readdir(dir))) any = e->d_name[0] != '.';
    if (dir) closedir(dir);
    return any;
}

static void saves_section(float sc) {
    static FoundSave found[24], chosen;
    static int nfound;
    static std::string result;
    static bool result_failed, ask, has_own;
    static const char *shot = getenv("LARECOMP_LAUNCHER_SHOT") ? strchr(getenv("LARECOMP_LAUNCHER_SHOT"), ':') : NULL;
    static bool shot_list = shot && !strcmp(shot, ":askimport");
    static int shot_ask = shot && !strncmp(shot, ":askimport", 10) && shot[10] ? atoi(shot + 10) + 1 : 0;
    static int shot_import = shot && !strncmp(shot, ":import", 7) ? atoi(shot + 7) + 1 : 0;
    auto do_import = [&] {
        char backup[1200], msg[600];
        bool ok = saves_import(&chosen, backup, sizeof backup, msg, sizeof msg);
        result = msg, result_failed = !ok;
        if (ok && backup[0]) {
            const char *base = strrchr(backup, '/');
            result += std::string(" The save you had is kept (") + (base ? base + 1 : backup) +
                      "): Import a save lists it as \"Your save before an import\".";
        }
    };
    ImGui::PushTextWrapPos(0);
    ImGui::TextDisabled("bros35's save is in %s", saves_dir());
    ImGui::PopTextWrapPos();
    if (ImGui::Button("Show save folder")) {
        mkdir(saves_dir(), 0755);
        reveal_folder(saves_dir());
    }
    ImGui::SameLine();
    if (ImGui::Button("Import a save...") || shot_list || shot_ask || shot_import) {
        nfound = saves_find(found, 24);
        if (shot_ask || shot_import) {  // (test: the n-th found)
            int k = (shot_ask ? shot_ask : shot_import) - 1;
            if (k < nfound) {
                chosen = found[k], has_own = own_save();
                if (shot_import) do_import();
                else ask = true;
            }
        } else {
            ImGui::OpenPopup("##importsave");
        }
        shot_list = false, shot_ask = shot_import = 0;
    }
    {   // a folder picked (Choose a folder): its save, then the question
        pthread_mutex_lock(&g_lock);
        std::string pick = g_save_pick;
        g_save_pick.clear();
        pthread_mutex_unlock(&g_lock);
        if (!pick.empty()) {
            if (saves_from_folder(pick.c_str(), &chosen)) ask = true, has_own = own_save();
            else result = "No Metroid Prime Remastered save in " + pick + " (its save.bin).", result_failed = true;
        }
    }
    if (!result.empty()) {
        ImGui::PushTextWrapPos(0);
        ImGui::TextColored(result_failed ? theme::warn : theme::accent, "%s", result.c_str());
        ImGui::PopTextWrapPos();
    }
    ImVec2 vs = ImGui::GetMainViewport()->Size;
    ImGui::SetNextWindowSizeConstraints(ImVec2(fminf(760 * sc, vs.x * 0.9f), 0), ImVec2(vs.x * 0.9f, vs.y * 0.85f));
    if (ImGui::BeginPopupModal("##importsave", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(theme::heading, "Import a save");
        ImGui::PopFont();
        ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + fminf(760 * sc, vs.x * 0.85f));
        if (!nfound)
            ImGui::TextDisabled("No Metroid Prime Remastered saves found in Ryujinx, yuzu, suyu, Sudachi, Citron, Eden or "
                                "torzu.");
        else
            ImGui::TextDisabled("Metroid Prime Remastered saves found on this computer, latest first:");
        ImGui::Spacing();
        for (int i = 0; i < nfound; i++) {
            ImGui::PushID(i);
            if (ImGui::Selectable(save_label(found[i]).c_str())) {
                chosen = found[i], ask = true, has_own = own_save();
                ImGui::CloseCurrentPopup();
            }
            if (i == 0) ImGui::SetItemDefaultFocus();
            if (ImGui::IsItemHovered() || ImGui::IsItemFocused()) ImGui::SetItemTooltip("%s", found[i].dir);
            ImGui::PopID();
        }
        ImGui::Spacing();
        ImGui::TextDisabled("From a Switch (a save backup, such as JKSV's) or a portable emulator: choose its folder.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (ImGui::Button("Choose a folder...", ImVec2(260 * sc, 0))) {
            SDL_ShowOpenFolderDialog(picked_save_folder, NULL, g_launcher_win, NULL, false);
            ImGui::CloseCurrentPopup();
        }
        if (!nfound) ImGui::SetItemDefaultFocus();
        ImGui::SameLine();
        if (ImGui::Button("Cancel", ImVec2(220 * sc, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (ask) ImGui::OpenPopup("##importask"), ask = false;
    if (ImGui::BeginPopupModal("##importask", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(theme::warn, "Import this save?");
        ImGui::PopFont();
        ImGui::Text("%s", save_label(chosen).c_str());
        ImGui::TextDisabled("%s", chosen.dir);
        ImGui::Spacing();
        if (has_own) {
            ImGui::Text("It replaces bros35's save - every slot in it.");
            ImGui::TextDisabled("Yours is kept: moved aside, and listed under Import a save to go back to.");
        } else {
            ImGui::Text("bros35 has no save yet: this becomes it.");
        }
        ImGui::Spacing();
        if (ImGui::Button("Import", ImVec2(220 * sc, 0))) {
            do_import();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Cancel", ImVec2(220 * sc, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}

static void prelaunch_tab(float sc) {
    auto heading = [&](const char *t) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(theme::heading, "%s", t);
        ImGui::PopFont();
        ImGui::Separator();
        ImGui::Spacing();
    };
    heading("Game files");
    static double gb = -1;
    if (gb < 0) gb = rt_game_files_size(g_root.c_str()) / 1e9;
#ifdef _WIN32
    if (ImGui::Button("Show in Explorer")) reveal_folder(g_root);
#elif defined(__linux__)
    if (ImGui::Button("Open folder")) reveal_folder(g_root);
#else
    if (ImGui::Button("Show in Finder")) reveal_folder(g_root);
#endif
    ImGui::SameLine();
    static bool shot_del = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":askdelete");
    if (ImGui::Button("Delete game files") || shot_del) ImGui::OpenPopup("##delfiles"), shot_del = false;  // (test: :askdelete)
    if (ImGui::BeginPopupModal("##delfiles", NULL, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoTitleBar)) {
        ImGui::PushFont(g_font_menu);
        ImGui::TextColored(theme::warn, "Are you sure?");
        ImGui::PopFont();
        ImGui::Text("This deletes bros35's copy of the game files (%.1f GB).", gb);
        ImGui::TextDisabled("Saves and settings are kept. Your own game files aren't touched.");
        if (rt_dev_mode()) {  // (a source checkout: the files are the project's own extracted/)
            bool abs = !g_root.empty() && (g_root[0] == '/' || (g_root.size() > 1 && g_root[1] == ':'));
            std::string where = abs ? g_root : std::string(rt_data_root()) + "/" + g_root;
            ImGui::TextColored(ImVec4(1, 0.5f, 0.4f, 1), "Dev checkout: this is %s", where.c_str());
        }
        ImGui::Spacing();
        if (ImGui::Button("Delete", ImVec2(220 * sc, 0))) {
            bool ok = rt_remove_game_files(g_root.c_str());  // (runtime/paths.c: only what the extraction made)
            set_job(ok ? "Game files deleted." : "Could not delete the game files (not in bros35's data folder?).", !ok);
            g_files_deleted = true, gb = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        ImGui::SetItemDefaultFocus();
        if (ImGui::Button("Cancel", ImVec2(220 * sc, 0)) || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
            ImGui::IsKeyPressed(ImGuiKey_Escape, false))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Saves");
    saves_section(sc);
    ImGui::Spacing();
    ImGui::Spacing();
    heading("Updates");  // (runtime/update.c)
    {
        UpdateInfo u;
        char msg[300];
        int st = update_state(&u, NULL, msg, sizeof msg);
        bool on = g_settings.check_updates;
        if (ImGui::Checkbox("Check for updates when bros35 starts", &on)) {
            g_settings.check_updates = on;
            settings_save();
            if (on) update_check_start(false);
        }
        ImGui::TextDisabled("Asks GitHub for the latest release; nothing else is sent.");
        ImGui::PushTextWrapPos(0);
        if (st == UPD_CHECKING) ImGui::Text("Checking...");
        else if (st == UPD_AVAILABLE) ImGui::TextColored(theme::accent, "%s is out: %s", tag_label(u.tag).c_str(), u.name);
        else if (st == UPD_NONE && u.tag[0]) ImGui::Text("bros35 is up to date (the latest is %s).", tag_label(u.tag).c_str());
        else if (st == UPD_FAILED) ImGui::TextColored(theme::warn, "%s", msg);
        ImGui::PopTextWrapPos();
        if (st != UPD_CHECKING && st != UPD_DOWNLOADING && st != UPD_INSTALLING) {
            if (ImGui::Button("Check now")) update_check_start(true);
            if (st == UPD_AVAILABLE) {
                ImGui::SameLine();
                if (ImGui::Button(u.installs ? "Update now" : "Open the download page")) {
                    if (u.installs) update_install_start();
                    else SDL_OpenURL(u.page);
                }
            }
        }
    }
    ImGui::Spacing();
    ImGui::Spacing();
    heading("About");
    ImGui::PushTextWrapPos(0);
    ImGui::Text("bros35 %s - Super Mario Bros. 35, recompiled to run natively on this computer.",
                tag_label(LARECOMP_VERSION).c_str());
    ImGui::TextDisabled("Built from your own copy of the game (Nintendo Switch, v1.0.2); nothing of the game is included.");
    ImGui::PopTextWrapPos();
}

// Everything dimmed, a panel in front: a title, a progress bar (f: 0..1), a line under it and notes under that
static void progress_panel(ImVec2 ds, float sc, const char *title, const char *line, const char *const *notes, int nnotes,
                           float f) {
    ImDrawList *fg = ImGui::GetForegroundDrawList();
    ImVec2 o = ImGui::GetMainViewport()->Pos;
    fg->AddRectFilled(o, ImVec2(o.x + ds.x, o.y + ds.y), IM_COL32(0, 0, 0, 170));
    float tfs = g_font_menu->FontSize * 0.75f, sfs = g_font_small->FontSize * 0.85f;
    ImVec2 ts = g_font_menu->CalcTextSizeA(tfs, FLT_MAX, 0, title);
    float line_h = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, "A").y;
    float pw = fminf(ds.x * 0.6f, 900 * sc), bar_y = 36 * sc + ts.y + 30 * sc;
    for (int i = 0; i < nnotes; i++)  // (wide enough for its text, within the window)
        pw = fmaxf(pw, g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, notes[i]).x + 96 * sc);
    pw = fminf(fmaxf(pw, ts.x + 96 * sc), ds.x - 32 * sc);
    float ph = bar_y + 24 * sc + 26 * sc + line_h + (nnotes ? 14 * sc + nnotes * line_h : 0) + 40 * sc;
    ImVec2 a(o.x + (ds.x - pw) * 0.5f, o.y + (ds.y - ph) * 0.5f), b(a.x + pw, a.y + ph);
    fg->AddRectFilled(a, b, theme::u32(theme::panel, 0.98f), 14 * sc);
    fg->AddRect(a, b, theme::u32(theme::accent, 0.55f), 14 * sc, 0, 1.5f * sc);
    fg->AddText(g_font_menu, tfs, ImVec2((a.x + b.x - ts.x) * 0.5f, a.y + 36 * sc), theme::u32(theme::heading), title);
    ImVec2 ba(a.x + 48 * sc, a.y + bar_y), bb(b.x - 48 * sc, a.y + bar_y + 24 * sc);
    fg->AddRectFilled(ba, bb, IM_COL32(255, 255, 255, 25), 12 * sc);
    if (f > 0) fg->AddRectFilled(ba, ImVec2(ba.x + (bb.x - ba.x) * fminf(f, 1), bb.y), theme::u32(theme::accent), 12 * sc);
    ImVec2 ls = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, line);
    fg->AddText(g_font_small, sfs, ImVec2((a.x + b.x - ls.x) * 0.5f, bb.y + 26 * sc), theme::u32(theme::text), line);
    for (int i = 0; i < nnotes; i++) {
        ImVec2 ns = g_font_small->CalcTextSizeA(sfs, FLT_MAX, 0, notes[i]);
        fg->AddText(g_font_small, sfs, ImVec2((a.x + b.x - ns.x) * 0.5f, bb.y + 26 * sc + (i + 1) * line_h + 14 * sc),
                    theme::u32(theme::text_dim), notes[i]);
    }
}

extern "C" void launcher_run(const char *root) {
    g_root = root;
    g_start_screen = 1;
    find_earlier_copy();
    if (!g_earlier.empty()) rt_copy_saves(g_earlier.c_str(), true);  // (before the window reads the settings)
    ui_window_init();
    SDL_Window *win = ui_window();
    g_launcher_win = win;

    IMGUI_CHECKVERSION();
    ImGuiContext *prev_ctx = ImGui::GetCurrentContext();  // the in-game menu's, when back here after a reboot
    ImGuiContext *ctx = ImGui::CreateContext();
    ImGui::SetCurrentContext(ctx);
    ImGuiIO &io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    io.IniFilename = NULL;
    // fonts belong to this context: back here via "Quit to Start Screen" (in-place reboot) the previous run's are gone with
    // its context, so load them again (a stale pointer here aborted in PushFont - user, 0.1 RC)
    g_font_small = g_font_menu = g_font_title = NULL;
    // shipped (OFL, third_party/fonts): Press Start 2P, the NES's pixel letters, for the title and the menu; Rubik
    // SemiBold for the smaller text (the first font added: ImGui's default here). Sizes for ~2x (FontGlobalScale).
    char pixel[1024], rows[1024];
    std::string px = rt_resource("PressStart2P-Regular.ttf", "third_party/fonts/PressStart2P/PressStart2P-Regular.ttf",
                                 pixel, sizeof pixel) ? pixel : "";
    std::string rb = rt_resource("Rubik-SemiBold.ttf", "third_party/fonts/Rubik/Rubik-SemiBold.ttf", rows, sizeof rows)
                         ? rows : "";
    if (const char *f = getenv("LARECOMP_LAUNCHER_FONT")) rb = f;  // (test) another face for the small text
    const char *sys[] = {"/System/Library/Fonts/Avenir Next.ttc", "/System/Library/Fonts/Helvetica.ttc",
                         "C:/Windows/Fonts/segoeui.ttf"};
    std::string fallback;
    for (const char *p : sys) if (fallback.empty() && file_exists(p)) fallback = p;
    static const ImWchar ranges[] = {0x20, 0xFF, 0x2039, 0x203A, 0x2192, 0x2192, 0x2713, 0x2713, 0x25B8, 0x25B8, 0};  // + ‹ › → ✓ ▸
    const std::string &small = !rb.empty() && file_exists(rb) ? rb : fallback;
    const std::string &big = !px.empty() && file_exists(px) ? px : small;
    if (!small.empty()) {
        g_font_small = io.Fonts->AddFontFromFileTTF(small.c_str(), 40, NULL, ranges);
        g_font_menu = io.Fonts->AddFontFromFileTTF(big.c_str(), big == px ? 52 : 70, NULL, ranges);
        g_font_title = io.Fonts->AddFontFromFileTTF(big.c_str(), big == px ? 112 : 150, NULL, ranges);
    }
    if (!g_font_menu) g_font_small = g_font_menu = g_font_title = io.Fonts->AddFontDefault();
    ImGuiStyle &st = ImGui::GetStyle();
    theme::apply(st);  // (theme.h: buttons, popups, their dimming)
    st.Colors[ImGuiCol_Header] = ImVec4(0, 0, 0, 0);
    st.Colors[ImGuiCol_HeaderHovered] = ImVec4(1, 1, 1, 0.08f);
    st.Colors[ImGuiCol_HeaderActive] = ImVec4(1, 1, 1, 0.14f);
    st.Colors[ImGuiCol_NavCursor] = theme::accent;
    st.FrameRounding = st.WindowRounding = 10;
    ImGui_ImplSDL3_InitForVulkan(win);
    vk_imgui_backend_init();
    ImGui_ImplSDL3_SetGamepadMode(ImGui_ImplSDL3_GamepadMode_Manual, NULL, 0);  // (controllers: launcher_pad_event)
    launcher_pad_open_all();
    io.BackendFlags |= ImGuiBackendFlags_HasGamepad;

    update_cleanup();               // (an update's old program files: runtime/update.c)
    // a newer release: the UPDATE item (not in screenshot tests, unless they pretend an older version)
    if (!getenv("LARECOMP_LAUNCHER_SHOT") || getenv("LARECOMP_UPDATE_FROM")) update_check_start(false);
    // an older version's game data image: the game reads the romfs/ folder itself now - 6.8 GB back (issues #11, #15)
    if (check_copied_files(g_root).empty() && file_exists(g_root + "/romfs.bin") &&
        rt_remove_game_file(g_root.c_str(), "romfs.bin"))
        fprintf(stderr, "[launcher] removed the old game data image (romfs.bin)\n");
    bool was_package = remove_package_setup();
    std::string incomplete, status = check_game_files(g_root, &incomplete);
    if (status.empty()) rt_note_copy();
    Page page = status.empty() ? MAIN : SETUP;
    if (was_package && !status.empty())
        set_job("Game packages can't be used anymore", true, "bros35 takes the game's extracted exefs and romfs "
                "folders now: choose the folder that holds them, then Set up. Your saves and settings stay.");
    if (status == FILES_INCOMPLETE) set_failure(FAIL_MISSING, incomplete);  // (not set up by itself: it'd fail the same)
    bool play = false;
    // LARECOMP_LAUNCHER_SHOT=<frame>[:<page>] (test): save build/launcher.png at that frame and exit; page: settings[:<tab>] / askdelete / setup
    long shot_at = getenv("LARECOMP_LAUNCHER_SHOT") ? atol(getenv("LARECOMP_LAUNCHER_SHOT")) : 0, frame = 0;
    if (shot_at) {
        const char *pg = strchr(getenv("LARECOMP_LAUNCHER_SHOT"), ':');
        if (pg && (!strncmp(pg + 1, "settings", 8) || !strcmp(pg + 1, "askdelete") || !strncmp(pg + 1, "askimport", 9) ||
                   !strncmp(pg + 1, "import", 6)))
            page = SETTINGS, menu_tabs_focus(true);
        if (pg && !strcmp(pg + 1, "setup")) page = SETUP;
        if (const char *p = getenv("LARECOMP_LAUNCHER_PICK")) g_src = p;  // (as if chosen)
        if (pg && !strncmp(pg + 1, "fail", 4)) page = SETUP, set_failure(atoi(pg + 5));  // (the failure messages)
        if (pg && !strncmp(pg + 1, "settings", 8) && pg[9] == ':') g_tab_request_ext = atoi(pg + 10);  // settings:<tab>
        if (pg && !strcmp(pg + 1, "delete")) page = SETUP, g_confirm_delete = true;
        if (pg && !strcmp(pg + 1, "tip")) g_settings.menu_tip_seen = false, g_tip_test = true;
        if (pg && !strcmp(pg + 1, "update")) g_update_test = true;  // (the UPDATE dialog, once the check has found one)
    }
    // PLAY chosen while the shader pre-load runs (Video > Pre-load shaders): its progress until it's done, then the game
    bool wait_shaders = false;
    bool wait_test = shot_at && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":shaders");  // (test: that panel)

    static int runs;  // (test: =once - only the first time, so a "Quit to Start Screen" reboot lands here)
    const char *ap = getenv("LARECOMP_LAUNCHER_AUTOPLAY");
    // (test: PLAY at once - in the first frame, so it waits for a shader pre-load as PLAY does; --preload-shaders,
    // runtime/main.c: so too, the first time only - a "Quit to Start Screen" lands on the start screen as it is)
    extern bool g_cli_preload_shaders;
    bool autoplay = (ap || (g_cli_preload_shaders && !runs)) && status.empty() && !(runs && ap && !strcmp(ap, "once"));
    runs++;
    // an update (game files there, the game code not built for this version) or an earlier copy found: set up by itself
    bool auto_setup = (check_copied_files(g_root).empty() && !status.empty() && status != FILES_INCOMPLETE) ||
                      !g_earlier.empty();
    if (const char *t = getenv("LARECOMP_LAUNCHER_EXTRACT")) {  // (test) <folder>, or auto: what the start screen
        g_src = strcmp(t, "auto") ? t : "";                     // starts by itself; set the game files up, log, exit
        g_busy = true;
        extract_thread(NULL);
        fprintf(stderr, "[launcher] setup: %s -> %s\n", g_job.c_str(), check_game_files(g_root).empty() ? "READY" : "NOT READY");
        exit(0);
    }
    const char *setup_env = getenv("LARECOMP_LAUNCHER_SETUP");  // (test) <folder>: Set up started on the start screen
    if (setup_env || auto_setup) {
        g_src = setup_env ? setup_env : "";
        g_busy = true;
        page = SETUP;
        pthread_t th;
        pthread_create(&th, NULL, extract_thread, NULL);
        pthread_detach(th);
    }
    if (getenv("LARECOMP_LAUNCHER_DELETE")) {  // (test) what DELETE GAME FILES does, logged; then the start screen
        double gb = rt_game_files_size(g_root.c_str()) / 1e9;
        bool ok = rt_remove_game_files(g_root.c_str());
        status = check_game_files(g_root);
        fprintf(stderr, "[launcher] delete %.1f GB: %s -> %s\n", gb, ok ? "ok" : "refused", status.c_str());
        if (!status.empty()) page = SETUP;
    }
    while (!play) {
        menu_apply_window_requests(win);  // (the Video tab's Fullscreen)
        vk_preload_start();  // (on from the start, or just turned on in Settings: starts now, once)
        if (g_files_deleted) {  // (Settings > Prelaunch deleted them)
            g_files_deleted = false;
            status = check_game_files(g_root);
            if (!status.empty()) { bind_capture_cancel(); settings_save(); page = SETUP; }
        }
        SDL_Event e;
        input_gamecube_update();  // (the GameCube layout for a GameCube controller here too: its Controls page)
        while (SDL_PollEvent(&e)) {
            if (page == SETTINGS && bind_capture_event(&e)) continue;  // (waiting for a new binding: controls_ui.mm)
            // the keyboard's menu keys as bound (Space accepts, Left Alt goes back: menu.mm), not while typing
            if (!io.WantTextInput && menu_key_event(&e, [](ImGuiKey k, bool down, void *) { ImGui::GetIO().AddKeyEvent(k, down); }, NULL))
                continue;
            if (!launcher_pad_event(e)) ImGui_ImplSDL3_ProcessEvent(&e);
            if (e.type == SDL_EVENT_QUIT) exit(0);
        }
        // extraction finished: re-check, load the background
        pthread_mutex_lock(&g_lock);
        bool busy = g_busy;
        pthread_mutex_unlock(&g_lock);
        static bool was_busy;
        if (was_busy && !busy) {
            status = check_game_files(g_root);
            if (status.empty()) page = MAIN;
        }
        was_busy = busy;

        {
            // one frame per refresh of the window's display: the swapchain presents without waiting (mailbox, for the
            // game's own pacing: device.c), so the start screen alone would draw as fast as the GPU goes
            static uint64_t next_frame;
            const SDL_DisplayMode *dm = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(win));
            uint64_t period = (uint64_t)(1e9 / (dm && dm->refresh_rate > 1 ? dm->refresh_rate : 60.0f)), now = plat_now_ns();
            bool on_time = next_frame > now && next_frame - now <= period;  // (else late, or the rate changed: start over)
            if (on_time) plat_sleep_until_ns(next_frame);
            next_frame = (on_time ? next_frame : now) + period;
            static const float clear_col[4] = {0.0f, 0.02f, 0.04f, 1};
            if (!vk_frame_begin(clear_col)) { SDL_Delay(16); continue; }
            ImGui_ImplVulkan_NewFrame();
            ImGui_ImplSDL3_NewFrame();
            // the backend (manual mode, no gamepads of its own) clears HasGamepad every frame, and ImGui then drops the
            // controller presses launcher_pad_event fed in and turns gamepad navigation off: set it again while a
            // controller is connected
            if (SDL_HasGamepad()) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            {   // (test) LARECOMP_LAUNCHER_KEYS=<frame>:<key>[,...]: a controller press at that start-screen frame,
                // let go the frame after (key: up, down, left, right, a, b, l1, r1); or a keyboard key as SDL events
                // (space, lalt, enter, esc: through the event loop, as typed)
                static struct { long at; ImGuiKey k; int sc; } tk[32];
                static int ntk = -1;
                static long tframe;
                static ImGuiKey held = ImGuiKey_None;
                static int held_sc;
                auto key_ev = [win](int sc, bool down) {  // (the window's: ImGui's backend drops other windows' keys)
                    SDL_Event ev = {};
                    ev.type = down ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
                    ev.key.scancode = (SDL_Scancode)sc, ev.key.down = down, ev.key.windowID = SDL_GetWindowID(win);
                    ev.key.key = SDL_GetKeyFromScancode((SDL_Scancode)sc, SDL_KMOD_NONE, false);
                    SDL_PushEvent(&ev);
                };
                if (ntk < 0) {
                    ntk = 0;
                    for (const char *e = getenv("LARECOMP_LAUNCHER_KEYS"); e && *e && ntk < 32;) {
                        char name[16] = "";
                        long at = 0;
                        if (sscanf(e, "%ld:%15[a-z0-9]", &at, name) == 2) {
                            static const struct { const char *n; ImGuiKey k; } map[] = {
                                {"up", ImGuiKey_GamepadDpadUp}, {"down", ImGuiKey_GamepadDpadDown},
                                {"left", ImGuiKey_GamepadDpadLeft}, {"right", ImGuiKey_GamepadDpadRight},
                                {"a", ImGuiKey_GamepadFaceDown}, {"b", ImGuiKey_GamepadFaceRight},
                                {"l1", ImGuiKey_GamepadL1}, {"r1", ImGuiKey_GamepadR1}};
                            static const struct { const char *n; int sc; } kmap[] = {
                                {"space", SDL_SCANCODE_SPACE}, {"lalt", SDL_SCANCODE_LALT}, {"enter", SDL_SCANCODE_RETURN},
                                {"esc", SDL_SCANCODE_ESCAPE}};
                            for (auto &m : map) if (!strcmp(name, m.n)) tk[ntk].at = at, tk[ntk].sc = 0, tk[ntk++].k = m.k;
                            for (auto &m : kmap) if (!strcmp(name, m.n)) tk[ntk].at = at, tk[ntk].k = ImGuiKey_None, tk[ntk++].sc = m.sc;
                        }
                        e = strchr(e, ',');
                        e = e ? e + 1 : NULL;
                    }
                }
                tframe++;
                if (held != ImGuiKey_None) io.AddKeyEvent(held, false), held = ImGuiKey_None;
                if (held_sc) key_ev(held_sc, false), held_sc = 0;
                for (int i = 0; i < ntk; i++)
                    if (tk[i].at == tframe) {
                        if (tk[i].sc) key_ev(tk[i].sc, true), held_sc = tk[i].sc;
                        else io.AddKeyEvent(tk[i].k, true), held = tk[i].k;
                    }
                if (ntk > 0) io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
            }
            ImGui::NewFrame();

            ImVec2 ds = io.DisplaySize;
            float s = ds.y / 720.0f;  // layout scale (fonts are built for ~2x)
            ImGui::GetIO().FontGlobalScale = s * 0.5f;
            ImDrawList *bg = ImGui::GetBackgroundDrawList();
            scene_draw(bg, ds, g_font_menu);  // (the course behind it all)

            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ds);
            ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0, 0, 0, 0));
            ImGui::Begin("##launcher", NULL, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                                 ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBringToFrontOnFocus);
            ImGui::SetScrollX(0);  // (the start screen never scrolls: a stray nav move mustn't shift it)
            ImGui::SetScrollY(0);
            float x0 = 90 * s;
            ImGui::SetCursorPos(ImVec2(x0, 120 * s));
            ImGui::PushFont(g_font_title);
            if (page == MAIN) {  // (not behind the Settings / Game Files windows)
                // BROS 35 in the NES letters, each its own color (red, gold, green, blue), outlined over a dark drop,
                // riding a gentle wave; RECOMPILED in white, spaced out, under it
                ImDrawList *dl = ImGui::GetWindowDrawList();
                ImFont *f = ImGui::GetFont();
                float fs = ImGui::GetFontSize();
                const char *t = "BROS 35";
                static const ImU32 cols[] = {IM_COL32(229, 37, 33, 255), IM_COL32(252, 196, 0, 255),
                                             IM_COL32(72, 184, 56, 255), IM_COL32(24, 160, 232, 255)};
                ImVec2 p = ImGui::GetCursorScreenPos();
                float x = p.x, o = fs * 0.045f, tm = (float)ImGui::GetTime();
                int ci = 0;
                for (const char *c = t; *c; c++) {
                    char ch[2] = {*c, 0};
                    if (*c != ' ') {
                        float y = p.y + sinf(tm * 2.2f - (float)(c - t) * 0.6f) * fs * 0.04f;
                        outlined_text(dl, f, fs, ImVec2(x, y), cols[ci++ % 4], ch, o, fs * 0.11f);
                    }
                    x += f->CalcTextSizeA(fs, FLT_MAX, 0, ch).x * (*c == ' ' ? 0.5f : 1);  // (a half space before 35)
                }
                ImVec2 tsz = f->CalcTextSizeA(fs, FLT_MAX, 0, t);
                float sub = fs * 0.22f, y = p.y + tsz.y + fs * 0.3f;
                text_spaced(dl, f, sub, ImVec2(p.x + o, y), IM_COL32(255, 255, 255, 255), "RECOMPILED", sub * 0.38f,
                            sub * 0.09f);
                ImGui::Dummy(ImVec2(tsz.x, y + sub - p.y));
            }
            ImGui::PopFont();
            ImGui::SetCursorPos(ImVec2(x0, 285 * s));
            // typing in a text field / the on-screen keyboard (osk.h): B / Esc are for it, not "back" (from the frame
            // before too, so the Esc that ends the typing doesn't also leave the page)
            static bool typed_before;
            bool typing = typed_before || ui_text_busy();

            UpdateInfo upd;  // (runtime/update.c: a newer release, or one being installed)
            float upd_f = 0;
            int upd_s = update_state(&upd, &upd_f, NULL, 0);
            bool updating = upd_s == UPD_DOWNLOADING || upd_s == UPD_INSTALLING || upd_s == UPD_DONE;
            if (page == MAIN) {
                // (waiting for the shaders or an update: the panel in front has the input)
                ImGui::BeginDisabled(wait_shaders || updating);
                {  // the four items close together, the block anchored where QUIT always was (the gap to the status
                   // line stays; a fifth - UPDATE with SET UP GAME FILES - above them)
                    ImGui::PushFont(g_font_menu);
                    float h = ImGui::CalcTextSize("A").y, sp = ImGui::GetStyle().ItemSpacing.y;
                    ImGui::PopFont();
                    auto pitch = [&](float gap) { return h + 6 + gap * h + (gap >= 0 ? 2 : 1) * sp; };
                    g_menu_gap = 0.42f;
                    int above = upd_s == UPD_AVAILABLE && (!status.empty() || busy) ? 4 : 3;
                    ImGui::SetCursorPosY(285 * s + 3 * pitch(0.35f) - above * pitch(g_menu_gap));
                }
                bool hov = false;
                ImGui::SetCursorPosX(x0);
                static bool focused_once;
                if (!focused_once) { ImGui::SetKeyboardFocusHere(); focused_once = true; }
                ImVec2 play_at = ImGui::GetCursorScreenPos();
                bool pressed = menu_item("PLAY", status.empty(), &hov);
                if (status.empty() && !hov) {  // PLAY pulses softly while the game is ready (a scan line across it)
                    ImGui::PushFont(g_font_menu);
                    ImVec2 psz = ImGui::CalcTextSize("PLAY");
                    ImGui::PopFont();
                    float t = fmodf((float)ImGui::GetTime(), 3.2f) / 0.9f;
                    if (t < 1) {
                        float x = play_at.x - psz.y * 0.2f + (psz.x + psz.y * 0.4f) * t, a = sinf(t * 3.14159265f);
                        ImDrawList *dl = ImGui::GetWindowDrawList();
                        dl->AddRectFilledMultiColor(ImVec2(x - psz.y * 0.35f, play_at.y + psz.y * 0.12f),
                                                    ImVec2(x, play_at.y + psz.y * 0.92f), theme::u32(theme::accent, 0),
                                                    theme::u32(theme::accent, 0.30f * a), theme::u32(theme::accent, 0.30f * a),
                                                    theme::u32(theme::accent, 0));
                    }
                }
                // first PLAY ever: how to reach our menu, then the game
                if (pressed) {
                    if (!g_settings.menu_tip_seen) ImGui::OpenPopup("##menutip");
                    else play = true;
                }
                if (g_tip_test) ImGui::OpenPopup("##menutip"), g_tip_test = false;
                if (menu_tip(s)) play = true;
                if (upd_s == UPD_AVAILABLE || (upd_s == UPD_FAILED && upd.tag[0])) {  // (a newer release: issue #36)
                    ImGui::SetCursorPosX(x0);
                    std::string l = std::string("UPDATE TO ") + (upd.tag[0] == 'v' ? upd.tag + 1 : upd.tag);
                    if (menu_item(l.c_str(), true) || g_update_test) ImGui::OpenPopup("##update"), g_update_test = false;
                }
                {   // (an install that failed: the dialog again, saying so)
                    static int was = UPD_IDLE;
                    if (upd_s == UPD_FAILED && (was == UPD_DOWNLOADING || was == UPD_INSTALLING)) ImGui::OpenPopup("##update");
                    was = upd_s;
                }
                update_popup(s);
                ImGui::SetCursorPosX(x0);
                if (g_refocus == SETTINGS) ImGui::SetKeyboardFocusHere(), g_refocus = MAIN;  // (back from Settings: it
                if (menu_item("SETTINGS", true)) {                                             //  stays selected)
                    static bool opened;
                    menu_tabs_focus(!opened);  // (first time this session: Prelaunch; later: the selected tab)
                    opened = true;
                    page = SETTINGS;
                }
                if (!status.empty() || busy) {  // (once set up, the game files are kept up in Settings > Prelaunch)
                    ImGui::SetCursorPosX(x0);
                    if (g_refocus == SETUP) ImGui::SetKeyboardFocusHere(), g_refocus = MAIN;
                    if (menu_item("SET UP GAME FILES", !busy)) page = SETUP;
                }
                ImGui::SetCursorPosX(x0);
                if (menu_item("QUIT", true)) exit(0);
                g_menu_gap = 0.35f;
                ImGui::EndDisabled();
            } else if (page == SETTINGS) {
                // the in-game menu's tabs (runtime/ui/menu.mm), in a window like the in-game one; tabs that need a
                // loaded game say so
                float sc = ds.y / 1080.0f, w = fminf(ds.x * 0.9f, 1500 * sc), h = ds.y - 2 * 18 * sc;  // (all the height: a slim margin)
                ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ds.x,
                                                          ImGui::GetWindowPos().y + ds.y), IM_COL32(0, 0, 0, 110));
                ImVec2 wp = ImGui::GetWindowPos();
                ImGui::SetCursorScreenPos(ImVec2(wp.x + (ds.x - w) * 0.5f, wp.y + (ds.y - h) * 0.5f));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));  // (menu_window_header draws the panel)
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 24 * sc));
                ImGui::BeginChild("##settings", ImVec2(w, h), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                ImGui::PushFont(g_font_small);
                // the in-game menu's look: the frame, the title and a close X in the corner (B / Esc too)
                bool back = menu_window_header(sc, g_font_menu);
                bool popup = ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId);  // (before the pages run, like the menu)
                menu_tabs_draw(sc, g_font_small, g_font_menu, false, prelaunch_tab);
                int cap_dev;
                bind_capture_active(&cap_dev, NULL, NULL);
                if (!popup && !typing && cap_dev < 0 && ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows) &&
                    (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    back = true;
                ImGui::PopFont();
                ImGui::EndChild();
                if (back) {
                    bind_capture_cancel();
                    settings_save();
                    page = MAIN, g_refocus = SETTINGS;
                }
            } else {
                // SETUP: the game files, in a window like Settings (option rows: runtime/ui/option_rows.h) - choose the
                // folder with the game files, set up; once set up, delete. Each row's explanation on the right.
                float sc = ds.y / 1080.0f, w = fminf(ds.x * 0.9f, 1500 * sc), h = ds.y - 2 * 18 * sc;
                ImGui::GetWindowDrawList()->AddRectFilled(ImGui::GetWindowPos(), ImVec2(ImGui::GetWindowPos().x + ds.x,
                                                          ImGui::GetWindowPos().y + ds.y), IM_COL32(0, 0, 0, 110));
                ImVec2 wp = ImGui::GetWindowPos();
                ImGui::SetCursorScreenPos(ImVec2(wp.x + (ds.x - w) * 0.5f, wp.y + (ds.y - h) * 0.5f));
                ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0, 0, 0, 0));  // (drawn: as Settings' window)
                ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(28 * sc, 24 * sc));
                ImGui::BeginChild("##setup", ImVec2(w, h), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NavFlattened);
                ImGui::PopStyleVar();
                ImGui::PopStyleColor();
                {   // the deep blue panel with its dot grid and glowing gold frame (menu.mm menu_window_header's)
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    ImVec2 a = ImGui::GetWindowPos(), b(a.x + w, a.y + h);
                    float r = 26 * sc, in = 9 * sc;
                    theme::box_fill(dl, a, b, r, theme::u32(theme::mp_bg));
                    theme::dot_grid(dl, ImVec2(a.x + in, a.y + in), ImVec2(b.x - in, b.y - in), 26 * sc,
                                    theme::u32(theme::mp_line, 0.07f));
                    theme::box_glow(dl, a, b, r, theme::mp_line, 3.0f * sc, sc, 1.4f);
                }
                ImGui::PushFont(g_font_small);
                ImGui::PushFont(g_font_menu);
                ImGui::TextColored(theme::heading, "Game Files");
                ImGui::PopFont();
                bool back = false;
                if (!busy) {  // close: the drawn X in the corner, as Settings (B / Esc too)
                    float bx = 44 * sc;
                    ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - bx);
                    ImVec2 p = ImGui::GetCursorScreenPos();
                    ImGui::PushStyleColor(ImGuiCol_NavCursor, ImVec4(0, 0, 0, 0));
                    back = ImGui::InvisibleButton("##close", ImVec2(bx, bx), ImGuiButtonFlags_EnableNav);
                    ImGui::PopStyleColor();
                    bool hot = ImGui::IsItemHovered() || ImGui::IsItemFocused();
                    ImU32 col = hot ? theme::u32(theme::accent) : theme::u32(theme::text);
                    float m = bx * 0.3f, t = (hot ? 3.0f : 2.4f) * sc * 1.5f;
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    if (hot) dl->AddRectFilled(p, ImVec2(p.x + bx, p.y + bx), IM_COL32(255, 255, 255, 20), 8 * sc);
                    dl->AddLine(ImVec2(p.x + m, p.y + m), ImVec2(p.x + bx - m, p.y + bx - m), col, t);
                    dl->AddLine(ImVec2(p.x + bx - m, p.y + m), ImVec2(p.x + m, p.y + bx - m), col, t);
                }
                ImGui::Spacing();

                pthread_mutex_lock(&g_lock);
                std::string src = g_src, job = g_job, job_hint = g_job_hint;
                bool failed = g_job_failed;
                pthread_mutex_unlock(&g_lock);
                bool ready = status.empty() && !busy;  // (set up: the window offers to delete them)
                static double files_gb = -1;
                // chosen: "Selected" with a green check (long paths ran over the label); the path is in the
                // explanation, and choosing again opens the picker again
                bool src_nup = is_nup_file(src);
                std::string src_v = src.empty() || src_nup ? "Choose..." : "Selected",
                            nup_v = src_nup ? "Selected" : "Choose...";
                auto check_left_of_value = [&](const std::string &v) {
                    if (v != "Selected") return;
                    ImVec2 rb = ImGui::GetItemRectMax(), ra = ImGui::GetItemRectMin();
                    float fs = ImGui::GetFontSize(), vw = ImGui::CalcTextSize(v.c_str()).x;
                    float x = rb.x - 16 * sc - vw - fs * 0.95f, cy = (ra.y + rb.y) * 0.5f, u = fs * 0.62f;
                    ImU32 g = IM_COL32(120, 220, 120, 255);
                    ImDrawList *dl = ImGui::GetWindowDrawList();
                    dl->AddLine(ImVec2(x, cy), ImVec2(x + u * 0.35f, cy + u * 0.35f), g, fs * 0.11f);
                    dl->AddLine(ImVec2(x + u * 0.35f, cy + u * 0.35f), ImVec2(x + u, cy - u * 0.4f), g, fs * 0.11f);
                };
                std::string src_d = "The folder with your own game folders (exefs/romfs) of Super Mario Bros. 35 for "
                                    "Nintendo Switch, version 1.0.2 - or the folder holding your .nup of it. The game "
                                    "isn't included with bros35.";
                std::string nup_d = "Your own .nup package of Super Mario Bros. 35 for Nintendo Switch (the NUP format: "
                                    "github.com/a55uka/nup), with the 1.0.2 update. Its game files are unpacked once; "
                                    "the .nup itself isn't changed. The game isn't included with bros35.";
                if (!src.empty() && !src_nup) src_d += "\n\nChosen: " + src;
                if (src_nup) nup_d += "\n\nChosen: " + src;
                // the step that's running / its result, under the rows and in the Set up row's explanation
                const std::string &job_line = job;
                std::string ex_d = "Copies the game files bros35 needs and recompiles the game from them. This only "
                                   "needs to be done once and may take a while. Your own files aren't changed.";
                if (src.empty() && !g_earlier.empty())
                    ex_d = "Uses the game files of your earlier copy of bros35, in " + g_earlier + " (that copy stays "
                           "as it is), and brings over its saves and settings.";
                else if (src.empty() && status == FILES_INCOMPLETE)
                    ex_d = "Choose your game files folder above first: some of the game's files are missing from "
                           "bros35's copy.";
                else if (src.empty() && check_copied_files(g_root).empty())
                    ex_d = "Recompiles the game for this version of bros35. Your game files and saves stay as they are.";
                if (!job.empty()) ex_d += "\n\n" + job + (job_hint.empty() ? "" : ".\n" + job_hint);

                // the controller's cursor starts on the first row (not the X), a few frames while the window lays out
                static int seen_frame = -10, focus_first;  // (not drawn last frame: the window has just opened)
                if (seen_frame != ImGui::GetFrameCount() - 1) focus_first = 4;
                seen_frame = ImGui::GetFrameCount();
                auto first_row = [&] {
                    if (focus_first > 0 && focus_first--) ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
                };
                opt_begin("##files", sc);
                if (!ready) {
                    opt_section("Your copy of the game");
                    if (busy) opt_disable_next();
                    if (opt_action("Game files folder", src_v.c_str(), src_d.c_str(), true))
                        SDL_ShowOpenFolderDialog(picked, NULL, win, NULL, false);
                    check_left_of_value(src_v);
                    first_row();
                    if (busy) opt_disable_next();
                    static const SDL_DialogFileFilter nup_filter[] = {{"Game package (.nup)", "nup"}};
                    if (opt_action("Or a .nup package", nup_v.c_str(), nup_d.c_str(), true))
                        SDL_ShowOpenFileDialog(picked, NULL, win, nup_filter, 1, NULL, false);
                    check_left_of_value(nup_v);
                    opt_section("Set up");
                    if (busy || (src.empty() && g_earlier.empty() &&
                                 (!check_copied_files(g_root).empty() || status == FILES_INCOMPLETE)))
                        opt_disable_next();
                    if (opt_action("Set up game files", busy ? "Working..." : "", ex_d.c_str(), true)) {
                        pthread_mutex_lock(&g_lock);
                        g_busy = true;
                        pthread_mutex_unlock(&g_lock);
                        pthread_t t;
                        pthread_create(&t, NULL, extract_thread, NULL);
                        pthread_detach(t);
                    }
                    files_gb = -1;  // (re-measured after a setup)
                } else {
                    // DELETE: frees bros35's copy (runtime/paths.c removes only what the setup made, only inside
                    // the data root). Saves, settings and the user's own files stay.
                    if (files_gb < 0) files_gb = rt_game_files_size(g_root.c_str()) / 1e9;
                    char gb[32];
                    snprintf(gb, sizeof gb, "%.1f GB", files_gb);
                    opt_section("Game files");
                    if (!g_confirm_delete) {
                        if (opt_action("Delete game files", gb, "Frees the space bros35's copy of the game files takes. "
                                       "Saves and settings are kept, and your own game files aren't touched: you can "
                                       "set the game files up again from them.", true))
                            g_confirm_delete = true;
                        first_row();
                    } else {
                        if (opt_action("Yes, delete them", gb, "Deletes the extracted game files now.", true)) {
                            bool ok = rt_remove_game_files(g_root.c_str());
                            status = check_game_files(g_root);
                            if (ok) set_job("Game files deleted.");
                            else set_job("Couldn't delete the game files", true, "They aren't in bros35's data folder, "
                                         "so they were left alone.");
                            g_confirm_delete = false, files_gb = -1;
                        }
                        if (opt_action("Cancel", "", "Keeps the game files.", true)) g_confirm_delete = false;
                    }
                }
                if (!job_line.empty()) {  // the current step / result
                    ImGui::Dummy(ImVec2(0, 14 * sc));
                    ImGui::PushTextWrapPos(0);
                    ImGui::TextColored(failed ? theme::bad : busy ? theme::accent : theme::good, "%s", job_line.c_str());
                    if (failed && !job_hint.empty())  // (what to do next, in the rows' own text colour)
                        ImGui::TextColored(ImVec4(0.86f, 0.85f, 0.80f, 1), "%s", job_hint.c_str());
                    ImGui::PopTextWrapPos();
                }
                opt_end();
                if (g_confirm_delete && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                         ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    g_confirm_delete = false;  // (B / Esc: back out of the question first)
                else if (!busy && !typing && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                              ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    back = true;
                ImGui::PopFont();
                ImGui::EndChild();
                if (back && !busy) {
                    settings_save();
                    g_confirm_delete = false;
                    page = MAIN, g_refocus = SETUP;
                }
                static bool test_busy = getenv("LARECOMP_LAUNCHER_SHOT") && strstr(getenv("LARECOMP_LAUNCHER_SHOT"), ":extracting");
                if (busy || test_busy) {  // extracting: everything dimmed, a progress bar in front (input waits)
                    float f = test_busy ? 0.42f : extract_progress();
                    // (while the game code is built: what's happening, on whose files - runtime/gamebuild.c)
                    bool recompiling = g_build_frac >= 0;
                    int kind = test_busy ? SETUP_NEW : (int)g_setup_kind;
                    const char *title = recompiling ? (kind == SETUP_NEW ? "Recompiling the game" : "Updating the game")
                                        : kind == SETUP_EARLIER ? "Bringing over your game files" : "Setting up the game files";
                    const char *notes[] = {
                        !recompiling ? "From your earlier copy of bros35, which stays as it is."
                        : kind == SETUP_NEW ? "This only needs to be done once and may take a while."
                                            : "Once for this version; it may take a while. Your game files and saves stay."};
                    char line[200];
                    snprintf(line, sizeof line, "%s   %d%%", test_busy ? "Setting up the game files..." : job.c_str(),
                             (int)(f * 100));
                    progress_panel(ds, sc, title, line, notes, recompiling || kind == SETUP_EARLIER ? 1 : 0, f);
                }
            }

            // status (lower left) and version (lower right) - not under the Settings / Game Files windows
            if (page == MAIN) {
            ImGui::PushFont(g_font_small);
            {  // on the bricks: the game files' status (lower left), bros35's version (lower right), outlined
                ImDrawList *dl = ImGui::GetWindowDrawList();
                ImFont *font = ImGui::GetFont();
                ImVec2 wp = ImGui::GetWindowPos();
                float fs = ImGui::GetFontSize(), o = fmaxf(1.5f, fs * 0.08f), lh = fs * 1.2f;
                float y = wp.y + scene_ground_y(ds) + (ds.y - scene_ground_y(ds) - 2 * lh) * 0.5f, x = wp.x + x0;
                if (status.empty()) {
                    // a drawn check mark (the fonts have no ✓), outlined like the text
                    float u = fs, cx = x + u * 0.1f;
                    ImVec2 c0(cx, y + u * 0.55f), c1(cx + u * 0.3f, y + u * 0.82f), c2(cx + u * 0.8f, y + u * 0.18f);
                    for (int pass = 0; pass < 2; pass++) {
                        ImU32 c = pass ? theme::u32(theme::good) : INK;
                        float w = u * 0.14f + (pass ? 0 : 2 * o);
                        dl->AddLine(c0, c1, c, w), dl->AddLine(c1, c2, c, w);
                    }
                    outlined_text(dl, font, fs, ImVec2(x + u * 1.15f, y), theme::u32(theme::good), "Game files ready.", o, o);
                    outlined_text(dl, font, fs, ImVec2(x, y + lh), IM_COL32(255, 236, 200, 255),
                                  "Nintendo Switch  \xc2\xb7  v1.0.2", o, o);
                } else {
                    std::string l = std::string("!  ") + (busy ? "Setting up the game files..." : status.c_str());
                    outlined_text(dl, font, fs, ImVec2(x, y), theme::u32(theme::warn), l.c_str(), o, o);
                    outlined_text(dl, font, fs, ImVec2(x, y + lh), IM_COL32(255, 236, 200, 255),
                                  "Set up the game files to play.", o, o);
                }
                if (const char *f = getenv("LARECOMP_LAUNCHER_FONT")) {  // (test) which typeface this window shows
                    const char *b = strrchr(f, '/');
                    outlined_text(dl, font, fs, ImVec2(wp.x + 20 * s, wp.y + 16 * s), IM_COL32(255, 255, 255, 255),
                                  b ? b + 1 : f, o, o);
                }
                float right = wp.x + ds.x - 48 * s;
                std::string ver = tag_label(LARECOMP_VERSION);
                ImVec2 vsz = font->CalcTextSizeA(fs, FLT_MAX, 0, ver.c_str());
                outlined_text(dl, font, fs, ImVec2(right - vsz.x, y), IM_COL32(255, 255, 255, 255), ver.c_str(), o, o);
                const char *name = "bros35";
                ImVec2 nsz = font->CalcTextSizeA(fs, FLT_MAX, 0, name);
                outlined_text(dl, font, fs, ImVec2(right - nsz.x, y + lh), theme::u32(theme::accent), name, o, o);
            }
            ImGui::PopFont();
            }
            ImGui::End();
            ImGui::PopStyleColor();
            osk_draw(g_font_menu, s * 0.7f);  // (a text field activated with the controller)
            typed_before = ui_text_busy();

            {   // PLAY while the shader pre-load runs: wait for it (B / back: play now, the game takes what's ready)
                int done = 0, total = 0;
                bool loading = vk_preload_progress(&done, &total);
                if (autoplay) play = true, autoplay = false;
                if (play && loading) play = false, wait_shaders = true;
                if (wait_shaders && !loading) play = true, wait_shaders = false;
                if (wait_shaders && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) ||
                                     ImGui::IsKeyPressed(ImGuiKey_Escape, false)))
                    play = true, wait_shaders = false;
                if (wait_shaders || wait_test) {
                    if (wait_test) done = 1234, total = 2900;
                    char line[160];
                    int sdone, stotal;
                    vk_preload_seed_progress(&sdone, &stotal);
                    if (total) snprintf(line, sizeof line, "%d of %d   %d%%", done, total, (int)(100.0 * done / total));
                    else if (stotal) snprintf(line, sizeof line, "Finding the game's shaders: %d of %d", sdone, stotal);
                    else snprintf(line, sizeof line, "Reading the shader record...");
                    char now_line[96];  // (back as bound on the keyboard: Left Alt by default, menu.mm menu_key_event)
                    snprintf(now_line, sizeof now_line, "B / %s: play now - the rest loads while you play.",
                             bind_key_label(g_bind_key[BIND_MENU_BACK]));
                    const char *notes[] = {"The game's shaders, so nothing pops in or hitches the first time you see it.",
                                           now_line};
                    progress_panel(ds, ds.y / 1080.0f, "Loading shaders", line, notes, 2, total ? (float)done / total : 0);
                }
            }

            {   // an update being installed (runtime/update.c): its progress in front
                if (updating) {
                    char line[160], title[80];
                    snprintf(title, sizeof title, "Updating to %s", upd.tag[0] == 'v' ? upd.tag + 1 : upd.tag);
                    if (upd_s == UPD_DOWNLOADING && upd.size)
                        snprintf(line, sizeof line, "Downloading: %.0f of %.0f MB", upd_f * upd.size / 1e6, upd.size / 1e6);
                    else snprintf(line, sizeof line, upd_s == UPD_DOWNLOADING ? "Downloading..." :
                                                     upd_s == UPD_INSTALLING ? "Installing..." : "Restarting...");
                    const char *notes[] = {"Your game files, saves and settings stay."};
                    progress_panel(ds, ds.y / 1080.0f, title, line, notes, 1, upd_s == UPD_DOWNLOADING ? upd_f : 1);
                }
            }

            ImGui::Render();
            ImGui_ImplVulkan_RenderDrawData(ImGui::GetDrawData(), (VkCommandBuffer)vk_frame_cmd());
            bool shot = shot_at && ++frame == shot_at;
            vk_frame_end(shot ? getenv("LARECOMP_SHOT_PATH") ? getenv("LARECOMP_SHOT_PATH") : "build/launcher.png" : NULL);
            if (shot) exit(0);
            static int restart_in = 3;  // (installed: "Restarting..." on screen, then the new version)
            if (upd_s == UPD_DONE && --restart_in <= 0) {
                settings_save();
                update_restart();
            }
        }
    }
    // play: hand the window to the game
    settings_save();
    vk_imgui_backend_shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext(ctx);
    ImGui::SetCurrentContext(prev_ctx);
    g_start_screen = 0;
}
