/* Native SM86 -> GLSL library. All state is per call; only libc is required. */
#ifndef SM86_NATIVE_TRANSLATE_H
#define SM86_NATIVE_TRANSLATE_H
#include <stddef.h>
#define SM86_TRANSLATE_SPECIALIZE 1u
#define SM86_TRANSLATE_DRIVER 2u
typedef struct {
    const void *code;
    size_t code_size;
    const void *control;
    size_t control_size;
    const void *constants;
    size_t constants_size;
    /* A mesh program's passthrough GS header (extract.py's .gsph), or none: its per-primitive outputs. */
    const void *primitive_header;
    size_t primitive_header_size;
    const char *stage; /* NULL: SPH detection, otherwise index.csv's stage */
    unsigned flags;
} Sm86Input;
typedef struct {
    char *glsl, *reflection, *compute_glsl, *error;
    size_t arena_bytes;
} Sm86Output;
/* 1 on success, 0 on failure. Buffers are NUL-terminated, independently owned and never alias inputs. */
int sm86_translate(const Sm86Input *, Sm86Output *);
void sm86_output_free(Sm86Output *);
/* json.dumps(reflection, indent=1) of a compact reflection; malloc'd, NULL when out of memory. */
char *sm86_reflection_json(const char *compact);
const char *sm86_mesh_vertex_source(void);
const char *sm86_mesh_vertex_key(void);
#endif
