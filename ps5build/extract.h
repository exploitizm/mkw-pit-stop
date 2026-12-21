// The game's GPU programs out of its RomFS and ExeFS, in C: tools/shaders/extract.py for the console build. See
// extract.c.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t sha1[20];   // of control + trimmed code: extract.py's file name, the set's key
    char stage[8];      // sph_stage(code) or the BNSH slot's stage or "cs" (index.csv's stage)
    uint8_t *ctl, *code, *c1, *gsph;   // gsph: a mesh program's passthrough GS header
    size_t ctl_len, code_len, c1_len, gsph_len;
} ShaderStage;

typedef struct {
    ShaderStage *v;
    size_t n, cap;
    size_t *slot;     // open-addressing set by sha1
    size_t nslot;
    uint64_t files, bytes;   // files read and their bytes
} ShaderSet;

// romfs: a folder or a .nup package; exefs: a folder (main, sdk, subsdk* are scanned too). Returns 0, or -1 with a
// message in err. Each distinct stage is kept once, as first found (no stage appears with two stages or two c[1]
// banks in 1.0.0 or 1.8.0, so the order files are read in does not change the set).
int extract_shaders(const char *romfs, const char *exefs, ShaderSet *out, char *err, size_t errn);
void shader_set_free(ShaderSet *s);
