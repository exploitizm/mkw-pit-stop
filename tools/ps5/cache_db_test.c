/* Host test of ps5_mesa-cache-db-io-unlocked.patch, built and run by cache_db_test.py (which says how).
 *
 * Lookups of an owned (MESA_DISK_CACHE_DATABASE_EXCLUSIVE) Mesa cache database while another thread writes entries
 * whose file writes are slowed to the PS5's throttled rate for a title's writes (~2 MiB/s after a ~2 GB burst,
 * measured 23/11/2026): fwrite is interposed and sleeps size / RATE first. Before the patch, a lookup waited for the
 * whole write under the part's lock (on the console a shader compile, and the draws needing it, for seconds: T-008).
 * Also checks every entry reads back right after the slow writes and after a reopen, the batched access-time write
 * (300 entries read) and, with a small size limit and few parts (argv 2, 3), compaction.
 * Prints one line; exit status 0 when nothing read wrong and the longest lookup is under LIMIT_MS. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <stdarg.h>

#include "util/mesa_cache_db_multipart.h"

#define RATE_BPS (2.0 * 1024 * 1024)
#define BLOB (512 * 1024) /* ~250 ms per write at RATE_BPS */
#define WRITES 8
#define LIMIT_MS 50.0

static volatile int slow;

static void throttle(size_t n) {
   if (!slow || n < 4096) return;
   struct timespec ts = {0, 0};
   double s = n / RATE_BPS;
   ts.tv_sec = (time_t)s;
   ts.tv_nsec = (long)((s - (double)ts.tv_sec) * 1e9);
   nanosleep(&ts, NULL);
}

size_t fwrite(const void *p, size_t sz, size_t n, FILE *f) {
   static size_t (*real)(const void *, size_t, size_t, FILE *);
   if (!real) real = dlsym(RTLD_NEXT, "fwrite");
   throttle(sz * n);
   return real(p, sz, n, f);
}

/* What the cache database needs of os_misc.c and c11/impl/time.c, which need meson's platform defines */
const char *os_get_option(const char *name) { return getenv(name); }
const char *os_get_option_cached(const char *name) { return getenv(name); }
void os_log_message(const char *m) { fputs(m, stderr); }
size_t u_printf_length(const char *fmt, va_list ap) { va_list c; va_copy(c, ap); int n = vsnprintf(NULL, 0, fmt, c); va_end(c); return n; }
int c23_timespec_get(struct timespec *ts, int base) { (void)base; clock_gettime(CLOCK_REALTIME, ts); return 1; }

static double now_ms(void) {
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static struct mesa_cache_db_multipart db;
static uint64_t limit = 1024ull * 1024 * 1024; /* argv[2] MiB, argv[3] parts: small ones make the writes compact parts */
static volatile int writing_done;
static unsigned evicted; /* entries a compaction removed (small limits only) */

static void key_of(uint8_t k[32], unsigned i) {
   memset(k, 0, 32);
   for (unsigned b = 0; b < 8; b++) k[b] = (uint8_t)((i * 2654435761u + 7) >> (b * 3));
   k[31] = (uint8_t)i;
}

static void *writer(void *arg) {
   (void)arg;
   uint8_t *blob = malloc(BLOB);
   for (unsigned i = 0; i < BLOB; i++) blob[i] = (uint8_t)(i * 31 + 1);
   for (unsigned i = 0; i < WRITES; i++) {
      uint8_t k[32];
      key_of(k, 1000 + i);
      if (!mesa_cache_db_multipart_entry_write(&db, k, blob, BLOB)) fprintf(stderr, "slow write %u failed\n", i);
   }
   free(blob);
   writing_done = 1;
   return NULL;
}

int main(int argc, char **argv) {
   if (argc < 2) return fprintf(stderr, "usage: %s DIR [LIMIT_MIB]\n", argv[0]), 2;
   if (argc > 2) limit = strtoull(argv[2], NULL, 10) << 20;
   setenv("MESA_DISK_CACHE_DATABASE_EXCLUSIVE", "1", 1);
   setenv("MESA_DISK_CACHE_DATABASE_NUM_PARTS", argc > 3 ? argv[3] : "50", 1);
   if (!mesa_cache_db_multipart_open(&db, argv[1])) return fprintf(stderr, "open failed\n"), 1;
   mesa_cache_db_multipart_set_size_limit(&db, limit);

   /* a small entry to hit, written fast, in the part the slow writes go to */
   uint8_t hk[32], small[256];
   for (unsigned i = 0; i < sizeof small; i++) small[i] = (uint8_t)i;
   key_of(hk, 1);
   if (!mesa_cache_db_multipart_entry_write(&db, hk, small, sizeof small)) return fprintf(stderr, "write failed\n"), 1;

   /* 300 small entries read once each: over the 256 access times written in a batch at the next write */
   for (unsigned i = 0; i < 300; i++) {
      uint8_t k[32];
      key_of(k, 100000 + i);
      small[0] = (uint8_t)i;
      if (!mesa_cache_db_multipart_entry_write(&db, k, small, sizeof small)) return fprintf(stderr, "write failed\n"), 1;
   }
   small[0] = 0;
   for (unsigned i = 0; i < 300; i++) {
      uint8_t k[32];
      size_t size = 0;
      key_of(k, 100000 + i);
      void *d = mesa_cache_db_multipart_read_entry(&db, k, &size);
      if (limit < (1ull << 30) && !d) { evicted++; continue; }
      if (!d || size != sizeof small || ((uint8_t *)d)[0] != (uint8_t)i) return fprintf(stderr, "small read %u failed\n", i), 1;
      free(d);
   }

   slow = 1;
   pthread_t t;
   pthread_create(&t, NULL, writer, NULL);
   usleep(20000);
   double worst_miss = 0, worst_hit = 0;
   unsigned n = 0, bad = 0;
   while (!writing_done) {
      uint8_t k[32];
      size_t size = 0;
      key_of(k, 5000000 + n);
      double t0 = now_ms();
      void *d = mesa_cache_db_multipart_read_entry(&db, k, &size);
      double ms = now_ms() - t0;
      if (d) bad++, free(d);
      if (ms > worst_miss) worst_miss = ms;
      t0 = now_ms();
      d = mesa_cache_db_multipart_read_entry(&db, hk, &size);
      ms = now_ms() - t0;
      if (!d || size != sizeof small || memcmp(d, small, sizeof small)) bad++;
      free(d);
      if (ms > worst_hit) worst_hit = ms;
      n++;
      usleep(1000);
   }
   pthread_join(t, NULL);
   slow = 0;

   /* every slow write readable afterwards */
   for (unsigned i = 0; i < WRITES; i++) {
      uint8_t k[32];
      size_t size = 0;
      key_of(k, 1000 + i);
      void *d = mesa_cache_db_multipart_read_entry(&db, k, &size);
      if (limit < (1ull << 30) && !d) { evicted++; continue; } /* evicted by a compaction */
      if (!d || size != BLOB || ((uint8_t *)d)[BLOB - 1] != (uint8_t)((BLOB - 1) * 31 + 1)) bad++;
      free(d);
   }
   mesa_cache_db_multipart_close(&db);

   /* and after a reopen (index file and access times) */
   if (!mesa_cache_db_multipart_open(&db, argv[1])) return fprintf(stderr, "reopen failed\n"), 1;
   mesa_cache_db_multipart_set_size_limit(&db, limit);
   for (unsigned i = 0; i < WRITES; i++) {
      uint8_t k[32];
      size_t size = 0;
      key_of(k, 1000 + i);
      void *d = mesa_cache_db_multipart_read_entry(&db, k, &size);
      if (limit < (1ull << 30) && !d) { evicted++; continue; } /* evicted by a compaction */
      if (!d || size != BLOB || ((uint8_t *)d)[BLOB - 1] != (uint8_t)((BLOB - 1) * 31 + 1)) bad++;
      free(d);
   }
   mesa_cache_db_multipart_close(&db);

   printf("%u lookup pairs during %d writes of %d KiB at %.0f KiB/s: longest miss %.1f ms, longest hit %.1f ms, "
          "%u wrong results, %u evicted\n", n, WRITES, BLOB / 1024, RATE_BPS / 1024, worst_miss, worst_hit, bad,
          evicted);
   return bad || worst_miss > LIMIT_MS || worst_hit > LIMIT_MS;
}
