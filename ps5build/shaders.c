// The shader half of a game build in one process, as tools/ps5/prepare_ps5.py's `shaders` step makes spirv.nup:
// extract.c finds every program (extract.py), sm86/native translates each to GLSL and reflection (translate.py's
// translate_one, driver mode: integer hints and the compute table), shaderc compiles the GLSL (Vulkan 1.3, -O, as
// glslc and libshaderc do for translate.py), and nup.c packs <key>.spv, <key>.cs.spv and <key>.res.json, sorted by
// name, as one package (nup_writer.py with keep = .spv and .res.json). Nothing goes to disk but spirv.nup.
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <shaderc/shaderc.h>

#include "../ps5link/sha256.h"
#include "../sm86/native/hash.h"
#include "../sm86/native/translate.h"
#include "build.h"
#include "extract.h"
#include "nup.h"
#include "../ps5link/zalloc.h"

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void say(BuildLog log, void *ctx, const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (log) log(ctx, buf);
    else fprintf(stderr, "ps5build: %s\n", buf);
}

typedef struct {
    char *name;
    void *data;
    size_t len;
} OutFile;

typedef struct {
    pthread_mutex_t lock;
    ShaderSet *set;
    size_t *order, next, done, translated, compiled, failed;
    OutFile *files;
    size_t nfiles, cap;
    shaderc_compiler_t comp;
    shaderc_compile_options_t opts;
    BuildLog log;
    void *log_ctx;
    BuildProgress progress;
    volatile int *cancel;
    double t0;
} Work;

static void add_out(Work *w, const char *key, const char *ext, const void *data, size_t len) {
    OutFile f;
    size_t nl = strlen(key) + strlen(ext) + 1;
    f.name = malloc(nl);
    snprintf(f.name, nl, "%s%s", key, ext);
    f.data = malloc(len ? len : 1);
    memcpy(f.data, data, len);
    f.len = len;
    pthread_mutex_lock(&w->lock);
    if (w->nfiles == w->cap) w->files = realloc(w->files, sizeof *w->files * (w->cap = w->cap ? w->cap * 2 : 4096));
    w->files[w->nfiles++] = f;
    pthread_mutex_unlock(&w->lock);
}

// The shaderc kind of a reflection stage (translate.py's GLSLC_STAGE).
static int kind_of(const char *stage, shaderc_shader_kind *k) {
    if (!strcmp(stage, "vs")) *k = shaderc_vertex_shader;
    else if (!strcmp(stage, "ps")) *k = shaderc_fragment_shader;
    else if (!strcmp(stage, "cs")) *k = shaderc_compute_shader;
    else if (!strcmp(stage, "task")) *k = shaderc_task_shader;
    else if (!strcmp(stage, "mesh")) *k = shaderc_mesh_shader;
    else return 0;
    return 1;
}

// compile_check: the SPIR-V into <key><ext> when shaderc takes the GLSL; nothing when it does not (translate.py then
// writes only its .result, which spirv.nup leaves out)
static int compile(Work *w, const char *glsl, const char *stage, const char *key, const char *ext) {
    shaderc_shader_kind kind;
    if (!kind_of(stage, &kind)) return 0;
    char name[128];
    snprintf(name, sizeof name, "%s%s", key, !strcmp(ext, ".spv") ? ".glsl" : ".cs.glsl");
    shaderc_compilation_result_t r = shaderc_compile_into_spv(w->comp, glsl, strlen(glsl), kind, name, "main", w->opts);
    int ok = shaderc_result_get_compilation_status(r) == shaderc_compilation_status_success;
    if (ok) add_out(w, key, ext, shaderc_result_get_bytes(r), shaderc_result_get_length(r));
    shaderc_result_release(r);
    return ok;
}

// "stage" of the compact reflection JSON the translator returns
static void refl_stage(const char *refl, char *out, size_t n) {
    const char *p = strstr(refl, "\"stage\":\"");
    out[0] = 0;
    if (!p) return;
    p += 9;
    size_t l = strcspn(p, "\"");
    if (l >= n) l = n - 1;
    memcpy(out, p, l);
    out[l] = 0;
}

static void *worker(void *arg) {
    Work *w = arg;
    for (;;) {
        pthread_mutex_lock(&w->lock);
        size_t k = w->next++;
        pthread_mutex_unlock(&w->lock);
        if (k >= w->set->n || (w->cancel && *w->cancel)) return NULL;
        ShaderStage *s = &w->set->v[w->order[k]];
        char key[65];
        sm86_program_key(s->ctl, s->ctl_len, s->code, s->code_len, key);
        Sm86Input in = {s->code, s->code_len, s->ctl,      s->ctl_len, s->c1,
                        s->c1_len, s->gsph, s->gsph_len, s->stage,   SM86_TRANSLATE_DRIVER};
        Sm86Output out = {0};
        int ok = sm86_translate(&in, &out), spv = 0;
        if (ok) {
            if (out.compute_glsl) compile(w, out.compute_glsl, "cs", key, ".cs.spv");   // task/mesh as compute
            char *pretty = sm86_reflection_json(out.reflection);
            if (pretty) add_out(w, key, ".res.json", pretty, strlen(pretty));
            free(pretty);
            char stage[16];
            refl_stage(out.reflection, stage, sizeof stage);
            spv = compile(w, out.glsl, stage, key, ".spv");
        }
        sm86_output_free(&out);
        pthread_mutex_lock(&w->lock);
        w->done++;
        w->translated += ok;
        w->compiled += spv;
        w->failed += !spv;
        size_t done = w->done;
        pthread_mutex_unlock(&w->lock);
        if (done % 1000 == 0 && !w->progress)   // a screen shows the count in its bar
            say(w->log, w->log_ctx, "shaders: %zu of %zu, %.0f s", done, w->set->n, now() - w->t0);
        if (w->progress && done % 25 == 0) w->progress(w->log_ctx, "Translating the shaders", (long)done, (long)w->set->n);
    }
}

static int cmp_out(const void *a, const void *b) { return strcmp(((const OutFile *)a)->name, ((const OutFile *)b)->name); }

static const ShaderSet *g_sort_set;
static int cmp_size(const void *a, const void *b) {   // largest code first, as translate.py orders its jobs
    size_t x = g_sort_set->v[*(const size_t *)a].code_len, y = g_sort_set->v[*(const size_t *)b].code_len;
    return (x < y) - (x > y);
}

int ps5build_shaders(const ShaderOptions *o, char *err, size_t errn) {
    Work w;
    memset(&w, 0, sizeof w);
    pthread_mutex_init(&w.lock, NULL);
    w.log = o->log, w.log_ctx = o->log_ctx;
    w.progress = o->progress, w.cancel = o->cancel;
    if (w.progress) w.progress(w.log_ctx, "Reading the game's shaders", 0, 0);
    w.t0 = now();
    ShaderSet set;
    if (extract_shaders(o->romfs, o->exefs, &set, err, errn)) return 1;
    say(w.log, w.log_ctx, "shaders: %zu programs from %llu files (%.0f MB) in %.1f s", set.n,
        (unsigned long long)set.files, set.bytes / 1e6, now() - w.t0);
    w.set = &set;
    w.order = malloc(sizeof *w.order * (set.n + 1));
    for (size_t i = 0; i < set.n; i++) w.order[i] = i;
    g_sort_set = &set;
    qsort(w.order, set.n, sizeof *w.order, cmp_size);
    w.comp = shaderc_compiler_initialize();
    w.opts = shaderc_compile_options_initialize();
    shaderc_compile_options_set_target_env(w.opts, shaderc_target_env_vulkan, shaderc_env_version_vulkan_1_3);
    shaderc_compile_options_set_optimization_level(w.opts, shaderc_optimization_level_performance);

    // the vertex shader of task/mesh as compute, under its fixed key (translate.py's write_mesh_cs_vs)
    const char *mkey = sm86_mesh_vertex_key();
    char *mrefl = sm86_reflection_json("{\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[],\"spec\":[]}");
    add_out(&w, mkey, ".res.json", mrefl, strlen(mrefl));
    free(mrefl);
    int rc = 1;
    if (!compile(&w, sm86_mesh_vertex_source(), "vs", mkey, ".spv")) {
        snprintf(err, errn, "the mesh-as-compute vertex shader does not compile");
        goto done;
    }
    int nth = o->jobs > 0 ? o->jobs : 8;
    pthread_t *th = zcalloc((size_t)nth, sizeof *th);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 16u << 20);   // glslang and SPIRV-Tools recurse on deep expressions
    for (int i = 0; i < nth; i++) pthread_create(&th[i], &at, worker, &w);
    pthread_attr_destroy(&at);
    for (int i = 0; i < nth; i++) pthread_join(th[i], NULL);
    free(th);
    if (o->cancel && *o->cancel) {
        snprintf(err, errn, "cancelled");
        goto done;
    }
    if (w.progress) w.progress(w.log_ctx, "Writing spirv.nup", 0, 0);
    say(w.log, w.log_ctx, "shaders: %zu translated, %zu compiled, %zu without SPIR-V; %.0f s", w.translated, w.compiled,
        w.failed, now() - w.t0);

    qsort(w.files, w.nfiles, sizeof *w.files, cmp_out);
    NupFile *nf = malloc(sizeof *nf * (w.nfiles + 1));
    Sha256 h;   // the package's UUID: nup_writer.py writes a random one; this one is the content's, so a rebuild is equal
    pl_sha256_init(&h);
    size_t total = 0;
    for (size_t i = 0; i < w.nfiles; i++) {
        nf[i] = (NupFile){w.files[i].name, w.files[i].data, w.files[i].len};
        pl_sha256_update(&h, w.files[i].name, strlen(w.files[i].name) + 1);
        pl_sha256_update(&h, w.files[i].data, w.files[i].len);
        total += w.files[i].len;
    }
    uint8_t dg[32];
    pl_sha256_final(&h, dg);
    double tw = now();
    rc = nupk_write_flat(o->out_nup, nf, w.nfiles, dg, err, errn) ? 1 : 0;
    free(nf);
    if (!rc)
        say(w.log, w.log_ctx, "shaders: wrote %s (%zu files, %.0f MB) in %.1f s; total %.0f s", o->out_nup, w.nfiles,
            total / 1e6, now() - tw, now() - w.t0);
done:
    for (size_t i = 0; i < w.nfiles; i++) free(w.files[i].name), free(w.files[i].data);
    free(w.files), free(w.order);
    shaderc_compile_options_release(w.opts);
    shaderc_compiler_release(w.comp);
    shader_set_free(&set);
    return rc;
}
