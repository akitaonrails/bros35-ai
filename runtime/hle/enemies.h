// Enemies setting (runtime/hle/enemies.c): Normal, Party, or one kind on every course.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum { ENEMIES_NORMAL = 0, ENEMIES_PARTY = 1 };  // (2 and up: one kind each)
int enemy_mode_count(void);
const char *enemy_mode_label(int mode);      // "Normal", "Party", "All Goombas"...
const char *enemy_mode_key(int mode);        // bros35.ini's word: "normal", "party", "goomba"...
int enemy_mode_from_key(const char *key);    // (unknown: Normal)

#ifdef __cplusplus
}
#endif
