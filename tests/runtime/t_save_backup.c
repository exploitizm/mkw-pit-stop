// Host harness for the save backups (runtime/core/base/save_backup.c, test_save_backup.py): every call of the header
// from the command line, with the platform layer's file calls stubbed on POSIX so the source builds alone with
// -fsanitize=address,undefined. Fault injection for the restore's rollback and an interrupted start:
//   SB_FAIL_RENAME=N   the Nth plat_fs_rename (from 1) fails
//   SB_CRASH_RENAME=N  the process exits (code 3) at the Nth plat_fs_rename, as a start that lost power
//   SB_BUSY_AFTER=N    the quiet callback says a save is being written from its Nth call on (0: from the first)
//
// Usage: t_save_backup create PROFILE BACKUPS LABEL | list BACKUPS | verify BACKUPS NAME | stage BACKUPS NAME [ID] |
//        pending BACKUPS | cancel BACKUPS | apply BASE BACKUPS | result BACKUPS | delete BACKUPS NAME |
//        entry-safe NAME... | name-ok NAME...
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "platform/platform.h"
#include "save_backup.h"

// ---- stubs of the platform layer and the log
void rt_log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "log: ");
    vfprintf(stderr, fmt, ap);
    fprintf(stderr, "\n");
    va_end(ap);
}

struct PlatFile {
    int fd;
};

static int env_int(const char *name) {
    const char *v = getenv(name);
    return v && *v ? atoi(v) : -1;
}

int plat_fs_kind(const char *path) {
    struct stat st;
    if (lstat(path, &st)) return PLAT_FS_MISSING;
    return S_ISLNK(st.st_mode) ? PLAT_FS_LINK : S_ISDIR(st.st_mode) ? PLAT_FS_DIR : PLAT_FS_FILE;
}
static int err_of(int e) {
    return e == ENOENT ? PLAT_FS_NOT_FOUND : e == EEXIST ? PLAT_FS_EXISTS : e == ENOTEMPTY ? PLAT_FS_NOT_EMPTY
                                                                                            : PLAT_FS_ERROR;
}
int plat_fs_mkdir(const char *path) { return mkdir(path, 0755) ? err_of(errno) : PLAT_FS_OK; }
int plat_fs_rmdir(const char *path) { return rmdir(path) ? err_of(errno) : PLAT_FS_OK; }
int plat_fs_unlink(const char *path) { return unlink(path) ? err_of(errno) : PLAT_FS_OK; }
static int renames;
int plat_fs_rename(const char *from, const char *to, int durable) {
    (void)durable;
    renames++;
    if (renames == env_int("SB_CRASH_RENAME")) _exit(3);
    if (renames == env_int("SB_FAIL_RENAME")) return PLAT_FS_ERROR;
    struct stat st;
    if (!lstat(to, &st)) return PLAT_FS_EXISTS;
    return rename(from, to) ? err_of(errno) : PLAT_FS_OK;
}
void plat_fs_sync_dir(const char *path) { (void)path; }
int plat_fs_list(const char *dir, int (*cb)(const char *, int, uint64_t, void *), void *ctx) {
    DIR *d = opendir(dir);
    if (!d) return err_of(errno);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char p[4096];
        snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
        struct stat st;
        if (lstat(p, &st)) continue;
        int kind = S_ISLNK(st.st_mode) ? PLAT_FS_LINK : S_ISDIR(st.st_mode) ? PLAT_FS_DIR : PLAT_FS_FILE;
        if (!cb(e->d_name, kind, (uint64_t)st.st_size, ctx)) break;
    }
    closedir(d);
    return PLAT_FS_OK;
}
PlatFile *plat_fs_create(const char *path, int *err) {
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
    if (fd < 0) {
        if (err) *err = err_of(errno);
        return NULL;
    }
    PlatFile *f = malloc(sizeof *f);
    f->fd = fd;
    if (err) *err = PLAT_FS_OK;
    return f;
}
int64_t plat_file_pwrite(PlatFile *f, const void *buf, uint32_t n, uint64_t off) {
    return pwrite(f->fd, buf, n, (off_t)off);
}
int plat_file_fsync(PlatFile *f) { return f && fsync(f->fd) == 0; }
PlatFile *plat_file_open(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    PlatFile *f = malloc(sizeof *f);
    f->fd = fd;
    return f;
}
void plat_file_close(PlatFile *f) {
    if (!f) return;
    close(f->fd);
    free(f);
}
int64_t plat_file_pread(PlatFile *f, void *buf, uint32_t n, uint64_t off) { return pread(f->fd, buf, n, (off_t)off); }
int64_t plat_file_size(const char *path) {
    struct stat st;
    return stat(path, &st) || !S_ISREG(st.st_mode) ? -1 : (int64_t)st.st_size;
}
int plat_file_exists(const char *path) {
    struct stat st;
    return !stat(path, &st) && S_ISREG(st.st_mode);
}
void plat_file_mkdir_p(const char *path) {
    char p[4096];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') *s = 0, mkdir(p, 0755), *s = '/';
    mkdir(p, 0755);
}
uint8_t *plat_file_read(const char *path, uint64_t *size) {
    int64_t n = plat_file_size(path);
    if (n <= 0) return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    uint8_t *b = malloc((size_t)n + 1);
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[got] = 0;
    *size = got;
    return b;
}
int plat_file_write_atomic(const char *path, const void *data, size_t n) {
    char tmp[4200];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return 0;
    int ok = fwrite(data, 1, n, f) == n;
    ok = !fclose(f) && ok;
    return ok && !rename(tmp, path);
}
void plat_local_time(struct tm *out) {
    time_t now = time(NULL);
    localtime_r(&now, out);
}

// ---- the quiet callback the Pit Stop page passes
static int quiet_calls;
static int quiet(void *ctx) {
    (void)ctx;
    int after = env_int("SB_BUSY_AFTER");
    return after < 0 || quiet_calls++ < after;
}

static int fail(int rc, const char *why) {
    printf("err %d %s: %s\n", rc, save_backup_error(rc), why);
    return 1;
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const char *cmd = argv[1];
    char why[600] = "", name[SAVE_BACKUP_NAME_MAX];
    if (!strcmp(cmd, "create") && argc == 5) {
        uint32_t files = 0;
        uint64_t bytes = 0;
        int rc = save_backup_create(argv[2], argv[3], argv[4], getenv("SB_BUSY_AFTER") ? quiet : NULL, NULL, name,
                                    sizeof name, &files, &bytes, why, sizeof why);
        if (rc) return fail(rc, why);
        printf("ok %s %u %llu\n", name, files, (unsigned long long)bytes);
        return 0;
    }
    if (!strcmp(cmd, "list") && argc == 3) {
        SaveBackupInfo b[64];
        int total = 0;
        uint64_t sum = 0;
        int n = save_backup_list(argv[2], b, 64, &total, &sum);
        printf("total %d %llu\n", total, (unsigned long long)sum);
        for (int i = 0; i < n; i++)
            printf("%s|%s|%lld|%llu|%u|%d|%d\n", b[i].name, b[i].date, (long long)b[i].stamp,
                   (unsigned long long)b[i].size, b[i].files, b[i].readable, b[i].automatic);
        return 0;
    }
    if (!strcmp(cmd, "verify") && argc == 4) {
        uint32_t files = 0;
        uint64_t bytes = 0;
        int rc = save_backup_verify(argv[2], argv[3], &files, &bytes, why, sizeof why);
        if (rc) return fail(rc, why);
        printf("ok %u %llu\n", files, (unsigned long long)bytes);
        return 0;
    }
    if (!strcmp(cmd, "stage") && (argc == 4 || argc == 5)) {
        int rc = save_backup_stage_restore(argv[2], argv[3], argc == 5 ? argv[4] : "", why, sizeof why);
        if (rc) return fail(rc, why);
        puts("ok");
        return 0;
    }
    if (!strcmp(cmd, "pending") && argc == 3) {
        char id[16];
        if (save_backup_pending(argv[2], name, sizeof name, id, sizeof id)) printf("pending %s|%s\n", name, id);
        else puts("none");
        return 0;
    }
    if (!strcmp(cmd, "cancel") && argc == 3) {
        int rc = save_backup_cancel_restore(argv[2]);
        if (rc) return fail(rc, "");
        puts("ok");
        return 0;
    }
    if (!strcmp(cmd, "apply") && argc == 4) {
        int restored = 0;
        int rc = save_backup_apply_pending(argv[2], argv[3], &restored, why, sizeof why);
        if (rc) return fail(rc, why);
        printf("ok restored=%d\n", restored);
        return 0;
    }
    if (!strcmp(cmd, "result") && argc == 3) {
        char line[700];
        if (save_backup_last_result(argv[2], line, sizeof line)) printf("result %s\n", line);
        else puts("none");
        return 0;
    }
    if (!strcmp(cmd, "delete") && argc == 4) {
        int rc = save_backup_delete(argv[2], argv[3], why, sizeof why);
        if (rc) return fail(rc, why);
        puts("ok");
        return 0;
    }
    if (!strcmp(cmd, "entry-safe") || !strcmp(cmd, "name-ok")) {
        int entry = !strcmp(cmd, "entry-safe");
        for (int i = 2; i < argc; i++)
            printf("%d %s\n", entry ? save_backup_entry_safe(argv[i]) : save_backup_name_ok(argv[i]), argv[i]);
        return 0;
    }
    return 2;
}
