/* PC folder checks over the same memory API used by a title; no chdir, interpreter, compiler or GPU calls. */
#define _POSIX_C_SOURCE 200809L
#include "hash.h"
#include "program.h"
#include "stage.h"
#include "translate.h"
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
typedef struct {
    char sha[41], stage[16];
} Job;
typedef struct {
    pthread_mutex_t lock;
    Job *jobs;
    size_t count, next, ok, failed, peak;
    const char *shaders, *out, *dump;
    unsigned flags;
    int no_write;
} Work;
static char *join(const char *dir, const char *base, const char *ext) {
    size_t n = strlen(dir) + strlen(base) + strlen(ext) + 3;
    char *s = malloc(n);
    if (s)
        snprintf(s, n, "%s/%s%s", dir, base, ext);
    return s;
}
static void *read_file(const char *path, size_t *size) {
    *size = 0;
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END)) {
        fclose(f);
        return NULL;
    }
    long n = ftell(f);
    if (n < 0 || fseek(f, 0, SEEK_SET)) {
        fclose(f);
        return NULL;
    }
    void *p = malloc((size_t)n + 1);
    if (!p) {
        fclose(f);
        return NULL;
    }
    if (fread(p, 1, (size_t)n, f) != (size_t)n) {
        free(p);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *size = (size_t)n;
    return p;
}
static int write_file(const char *path, const char *data) {
    /* Publish beside the destination: interrupted writes and hard-linked caches remain safe. */
    size_t size = strlen(path) + 5;
    char *tmp = malloc(size);
    if (!tmp)
        return 0;
    snprintf(tmp, size, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) {
        free(tmp);
        return 0;
    }
    size_t n = strlen(data);
    int ok = fwrite(data, 1, n, f) == n;
    if (fclose(f))
        ok = 0;
    if (ok && rename(tmp, path))
        ok = 0;
    if (!ok)
        remove(tmp);
    free(tmp);
    return ok;
}
static int output_file(Work *w, const char *key, const char *ext, const char *data) {
    char *path = join(w->out, key, ext);
    if (!path)
        return 0;
    int ok = write_file(path, data);
    if (!ok)
        fprintf(stderr, "cannot write %s\n", path);
    free(path);
    return ok;
}
static void *worker(void *arg) {
    Work *w = arg;
    for (;;) {
        pthread_mutex_lock(&w->lock);
        size_t k = w->next++;
        pthread_mutex_unlock(&w->lock);
        if (k >= w->count)
            break;
        Job job = w->jobs[k];
        size_t n = 0, cn = 0, c1n = 0, gn = 0;
        char *codepath = join(w->shaders, job.sha, ".code"), *ctlpath = join(w->shaders, job.sha, ".ctl"),
             *c1path = join(w->shaders, job.sha, ".c1"), *gpath = join(w->shaders, job.sha, ".gsph");
        void *code = codepath ? read_file(codepath, &n) : NULL, *ctl = ctlpath ? read_file(ctlpath, &cn) : NULL,
             *c1 = c1path ? read_file(c1path, &c1n) : NULL, *gsph = gpath ? read_file(gpath, &gn) : NULL;
        int ok = code && ctl;
        size_t peak = 0;
        if (ok && w->dump) {
            Sm86StageResult result = {0};
            ok = !strcmp(w->dump, "program") ? sm86_dump_program(code, n, ctl, cn, job.stage, &result)
                 : !strcmp(w->dump, "alu")   ? sm86_dump_alu(code, n, ctl, cn, job.stage, &result)
                                             : sm86_dump_operations(code, n, ctl, cn, job.stage, &result);
            peak = result.arena_bytes;
            if (ok && !w->no_write) {
                char ext[64];
                snprintf(ext, sizeof(ext), ".%s.json", w->dump);
                ok = output_file(w, job.sha, ext, result.data);
            }
            if (!ok && result.error)
                fprintf(stderr, "%s: %s\n", job.sha, result.error);
            sm86_stage_free(&result);
        } else if (ok) {
            Sm86Input in = {code, n, ctl, cn, c1, c1n, gsph, gn, job.stage, w->flags | SM86_TRANSLATE_DRIVER};
            Sm86Output result = {0};
            ok = sm86_translate(&in, &result);
            peak = result.arena_bytes;
            if (ok && !w->no_write) {
                char key[65];
                sm86_program_key(ctl, cn, code, st_trim(code, n, job.stage), key);
                char *pretty = sm86_reflection_json(result.reflection);
                ok = pretty && output_file(w, key, ".glsl", result.glsl) && output_file(w, key, ".res.json", pretty);
                if (ok && result.compute_glsl)
                    ok = output_file(w, key, ".cs.glsl", result.compute_glsl);
                free(pretty);
            }
            if (!ok && result.error)
                fprintf(stderr, "%s: %s\n", job.sha, result.error);
            sm86_output_free(&result);
        } else
            fprintf(stderr, "cannot read %s\n", job.sha);
        free(code);
        free(ctl);
        free(c1);
        free(gsph);
        free(codepath);
        free(ctlpath);
        free(c1path);
        free(gpath);
        pthread_mutex_lock(&w->lock);
        if (ok)
            w->ok++;
        else
            w->failed++;
        if (w->peak < peak)
            w->peak = peak;
        pthread_mutex_unlock(&w->lock);
    }
    return NULL;
}
int main(int argc, char **argv) {
    Work w = {.lock = PTHREAD_MUTEX_INITIALIZER};
    int threads = 1;
    for (int j = 1; j < argc; j++) {
        if (!strcmp(argv[j], "--shaders") && j + 1 < argc)
            w.shaders = argv[++j];
        else if (!strcmp(argv[j], "--out") && j + 1 < argc)
            w.out = argv[++j];
        else if (!strcmp(argv[j], "--threads") && j + 1 < argc)
            threads = atoi(argv[++j]);
        else if (!strcmp(argv[j], "--dump-stage") && j + 1 < argc)
            w.dump = argv[++j];
        else if (!strcmp(argv[j], "--no-write"))
            w.no_write = 1;
        else if (!strcmp(argv[j], "--specialize"))
            w.flags |= SM86_TRANSLATE_SPECIALIZE;
        else {
            fprintf(
                stderr,
                "usage: %s --shaders DIR --out DIR [--threads N] [--no-write] [--dump-stage program|alu|operations]\n",
                argv[0]);
            return 2;
        }
    }
    if (!w.shaders || (!w.out && !w.no_write) || threads < 1 || threads > 128 ||
        (w.dump && strcmp(w.dump, "program") && strcmp(w.dump, "alu") && strcmp(w.dump, "operations")))
        return 2;
    if (w.out && mkdir(w.out, 0755) && errno != EEXIST) {
        perror(w.out);
        return 2;
    }
    if (!w.no_write && !w.dump) {
        const char *key = sm86_mesh_vertex_key();
        char *reflection =
            sm86_reflection_json("{\"stage\":\"vs\",\"cbufs\":[],\"sbufs\":[],\"textures\":[],\"images\":[],\"spec\":[]}");
        int ok = reflection && output_file(&w, key, ".glsl", sm86_mesh_vertex_source()) &&
                 output_file(&w, key, ".res.json", reflection);
        free(reflection);
        if (!ok)
            return 2;
    }
    char *index = join(w.shaders, "index", ".csv");
    FILE *f = index ? fopen(index, "r") : NULL;
    free(index);
    if (!f) {
        fprintf(stderr, "cannot read index.csv\n");
        return 2;
    }
    char line[8192];
    size_t cap = 0;
    while (fgets(line, sizeof(line), f)) {
        Job job = {0};
        if (sscanf(line, "%40[^,],%15[^,]", job.sha, job.stage) != 2 || !strcmp(job.sha, "sha1"))
            continue;
        if (strlen(job.sha) != 40) {
            fclose(f);
            free(w.jobs);
            return 2;
        }
        if (w.count == cap) {
            cap = cap ? cap * 2 : 256;
            Job *jobs = realloc(w.jobs, cap * sizeof(*jobs));
            if (!jobs) {
                fclose(f);
                free(w.jobs);
                return 2;
            }
            w.jobs = jobs;
        }
        w.jobs[w.count++] = job;
    }
    fclose(f);
    struct timespec start, end;
    clock_gettime(CLOCK_MONOTONIC, &start);
    if (threads == 1)
        worker(&w);
    else {
        pthread_t *pool = calloc((size_t)threads, sizeof(*pool));
        if (!pool) {
            free(w.jobs);
            return 2;
        }
        int launched = 0;
        for (int j = 0; j < threads; j++) {
            if (pthread_create(&pool[j], NULL, worker, &w))
                break;
            launched++;
        }
        for (int j = 0; j < launched; j++)
            pthread_join(pool[j], NULL);
        free(pool);
        if (launched != threads) {
            fprintf(stderr, "created %d of %d requested worker threads\n", launched, threads);
            free(w.jobs);
            return 2;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &end);
    double seconds = (double)(end.tv_sec - start.tv_sec) + (double)(end.tv_nsec - start.tv_nsec) * 1e-9;
    printf("{\"programs\":%zu,\"ok\":%zu,\"failed\":%zu,\"threads\":%d,\"seconds\":%.6f,\"peak_arena_bytes\":%zu}\n",
           w.count, w.ok, w.failed, threads, seconds, w.peak);
    free(w.jobs);
    pthread_mutex_destroy(&w.lock);
    return w.failed ? 1 : 0;
}
