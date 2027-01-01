// Care of the PS5 title heap (malloc for the whole title), off the frame's threads and the same for every renderer: the
// Vulkan back end calls it from its headroom thread, the ProsperoDirect one from a thread of its own. Call it every 200 ms while
// the largest free area of direct memory is under 128 MiB, and every 500 ms otherwise.
#ifdef MKW_PS5_NATIVE
#include <stdint.h>

#include "cfg.h"
#include "host.h"
#include "platform/platform.h"

#define HEAP_TRIM_MS 10000u   // the SDK header's "every 10 s, say"

// who: the log lines' prefix; now: plat_now_ns(). One thread only.
void rt_heap_care(const char *who, uint64_t now) {
    // MKW_HEAP_PIECES (default 0, 1 in the PS5 profile; ps5_heap_pieces.c): each new block built so is noted. First: the
    // rest can wait, a heap that cannot grow ends the title.
    static int hpieces = -1;
    static uint64_t hp_seen[2];
    if (hpieces < 0) {
        plat_heap_pieces_mode(hpieces = rt_knob("HEAP_PIECES", "0") > 0);
        rt_log("%s: title heap: blocks from pieces %s", who, hpieces ? "on" : "off");
    }
    uint64_t hp[4];
    plat_heap_pieces_stats(hp);
    if (hp[2] != hp_seen[0] || hp[3] != hp_seen[1]) {
        rt_log("%s: title heap: %llu blocks built from pieces so far, %llu refused; now %llu MiB in %llu pieces "
               "(largest free area %llu MiB; MKW_HEAP_PIECES)", who, (unsigned long long)hp[2], (unsigned long long)hp[3],
               (unsigned long long)(hp[0] >> 20), (unsigned long long)hp[1],
               (unsigned long long)(plat_mem_dmem_avail() >> 20));
        hp_seen[0] = hp[2], hp_seen[1] = hp[3];
    }
    // What a burst of allocations left free goes back every HEAP_TRIM_MS (extoverflow/mkw-recomp ac72ec5, MIT: its
    // memory thread, every 10 s). Their race: heap mapped 750 MiB at 14.5 min and 958 at 36 without it, 650 and 692 with
    // it.
    static uint64_t trim_last;
    if (!trim_last) {
        trim_last = now;
    } else if (now - trim_last >= HEAP_TRIM_MS * 1000000ull) {
        trim_last = now;
        uint64_t was = 0, is = 0;
        plat_heap_stats(NULL, NULL, &was);
        plat_heap_trim();
        plat_heap_stats(NULL, NULL, &is);
        if (was >= is + (8ull << 20))
            rt_log("%s: title heap trimmed: %llu -> %llu MiB in %.1f ms", who, (unsigned long long)(was >> 20),
                   (unsigned long long)(is >> 20), (plat_now_ns() - now) / 1e6);
    }
    // MKW_HEAP_GRAIN (default 1; platform/heap_grain.h): the title heap grows by a quarter of the largest free area of
    // direct memory at most, not always 16 MiB. In wave1-ctl the area fell 30 -> 18 -> 12 -> 6 MiB over two minutes
    // before the heap's 16 MiB grow failed (T-008).
    static int grain = -1;
    if (grain < 0) grain = rt_knob("HEAP_GRAIN", "1");
    if (RT_KNOB_ON(grain)) {
        uint64_t largest = plat_mem_dmem_avail();
        char note[192];
        if (largest != UINT64_MAX && plat_heap_guard(largest, note, sizeof note))
            rt_log("%s: title heap granularity %s", who, note);
    }
}
#endif
