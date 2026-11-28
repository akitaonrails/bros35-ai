// Game packages in the NUP format (.nup: github.com/a55uka/nup, SPEC.md v1 - a container for unencrypted Switch
// game dumps: the base game, its updates and add-ons, each an exefs/ and a romfs/ tree, the files stored raw or as zstd
// frames). Setup takes one in place of the extracted exefs and romfs folders (runtime/ui/launcher.mm; user
// 2026-11-27). No keys are involved: the content is plain.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct NupGame NupGame;

// Opens a .nup and checks it as SPEC.md asks (the header, the table of contents against its SHA-256, every offset
// against the file), then lays the game's packages over each other: the base, then each update by version, a later
// one's file taking the place of the same path below it (add-ons aren't used). NULL: not usable (why says why).
NupGame *nup_open_game(const char *path, char *why, size_t why_size);
void nup_close(NupGame *g);

int nup_exefs_files(const NupGame *g);    // files in the laid-over exefs / romfs
int nup_romfs_files(const NupGame *g);
uint64_t nup_romfs_bytes(const NupGame *g);
const char *nup_summary(const NupGame *g);  // "base 1.0.0 + update 1.0.2" (for the log)

// The first n bytes of the exefs file `name` (such as "main": its build id at 0x40). Bytes read, -1: no such file
// or it couldn't be read.
long nup_read_exefs_head(NupGame *g, const char *name, uint8_t *buf, size_t n);

// Writes the laid-over exefs into exefs_dst and romfs into romfs_dst (folders made as needed), each file's SHA-256
// checked against the package's. progress: romfs bytes written, of nup_romfs_bytes. false: failed (why).
bool nup_extract(NupGame *g, const char *exefs_dst, const char *romfs_dst,
                 void (*progress)(uint64_t done, uint64_t total), char *why, size_t why_size);

#ifdef __cplusplus
}
#endif
