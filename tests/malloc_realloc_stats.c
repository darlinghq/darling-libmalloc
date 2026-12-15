// Regression test: malloc_zone_statistics(NULL, ...) must return to its baseline after
// realloc shrink/grow and posix_memalign loops (realloc shrinking in place used to leave a
// phantom object behind in the tiny allocator, and the small allocator never decremented its
// object count on free). Plain C, exits non-zero on failure.
#include <malloc/malloc.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/sysctl.h>

#define WARMUP 1000
#define ITERS 5000
#define RSS_ITERS 200000
// A free()d block may sit in a per-magazine last-free cache (tiny and small), still counted as in
// use, and a thread can visit up to one magazine per CPU, so the slack scales with the CPU count.
static long BLOCKS_SLACK, BYTES_SLACK;
// Iterations in which the grow-into-freed loops really grew a block in place into the cached one.
static long grow_hits;
#define RSS_SLACK (4 * 1024 * 1024)

enum mode { CALLOC_FREE, SHRINK_HALF, SHRINK_ONE, GROW_DOUBLE, MEMALIGN, GROW_INTO_FREED, GROW_INTO_FREED_BIG };

static const char *mode_names[] = { "calloc/free", "shrink(n/2)", "shrink(1)", "grow(2n)", "posix_memalign(64)",
    "grow into freed(n)", "grow into freed(2n)" };

static void stats(long *blocks, long *bytes)
{
    malloc_statistics_t s;
    malloc_zone_statistics(NULL, &s);
    *blocks = (long)s.blocks_in_use;
    *bytes = (long)s.size_in_use;
}

static long rss(void)
{
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &count) != KERN_SUCCESS) {
        fprintf(stderr, "task_info failed\n");
        exit(2);
    }
    return (long)info.resident_size;
}

static void batch(enum mode mode, size_t n, int iters)
{
    for (int i = 0; i < iters; i++) {
        void *p;
        if (mode == GROW_INTO_FREED || mode == GROW_INTO_FREED_BIG) {
            // b is carved right after a; freeing it parks it in the last-free cache, and growing a
            // then consumes the cached block in place (all of it, or the first part).
            void *a = malloc(n * 8), *b = malloc(mode == GROW_INTO_FREED ? n * 8 : n * 16);
            if (!a || !b) { fprintf(stderr, "allocation failed\n"); exit(2); }
            size_t asize = malloc_size(a);
            free(b);
            void *g = realloc(a, n * 16);
            if (!g) { fprintf(stderr, "realloc failed\n"); exit(2); }
            if (g == a && (char *)b == (char *)a + asize) grow_hits++;
            free(g);
            continue;
        }
        if (mode == MEMALIGN) {
            if (posix_memalign(&p, 64, n * 8)) { fprintf(stderr, "posix_memalign failed\n"); exit(2); }
        } else {
            p = calloc(n, 8);
        }
        if (!p) { fprintf(stderr, "allocation failed\n"); exit(2); }
        if (mode == SHRINK_HALF || mode == SHRINK_ONE || mode == GROW_DOUBLE) {
            size_t to = mode == SHRINK_HALF ? (n / 2 ? n / 2 : 1) : mode == SHRINK_ONE ? 1 : n * 2;
            void *q = realloc(p, to * 8);
            if (!q) { fprintf(stderr, "realloc failed\n"); exit(2); }
            p = q;
        }
        free(p);
    }
}

int main(void)
{
    // tiny (32..512 bytes), small (4 KiB, 16 KiB)
    // Sizes in bytes are 8n: n=4,16 may be served by the nano zone (run with MallocNanoZone=0 to reach
    // tiny), 48 is tiny both before and after growing (384, 768), 64 grows past the tiny limit, 512 and
    // 2048 are small, 16384 (128 KiB) is medium, which only exists on machines with enough memory.
    size_t ns[] = { 4, 16, 48, 64, 512, 2048, 16384 };
    int failures = 0;
    int ncpu = 1;
    size_t len = sizeof ncpu;
    if (sysctlbyname("hw.activecpu", &ncpu, &len, NULL, 0) || ncpu < 1) ncpu = 1;
    BLOCKS_SLACK = 2L * ncpu + 4;
    BYTES_SLACK = 64L * 1024 * ncpu;
    for (size_t k = 0; k < sizeof ns / sizeof *ns; k++) {
        for (enum mode m = CALLOC_FREE; m <= GROW_INTO_FREED_BIG; m++) {
            batch(m, ns[k], WARMUP);
            long b0, y0, b1, y1;
            stats(&b0, &y0);
            grow_hits = 0;
            batch(m, ns[k], ITERS);
            stats(&b1, &y1);
            long db = b1 - b0, dy = y1 - y0;
            int bad = db > BLOCKS_SLACK || db < -BLOCKS_SLACK || dy > BYTES_SLACK || dy < -BYTES_SLACK;
            printf("%s n=%zu %-20s blocks_in_use %+ld size_in_use %+ld over %d iterations\n",
                    bad ? "FAIL" : "ok  ", ns[k], mode_names[m], db, dy, ITERS);
            failures += bad;
            if (m >= GROW_INTO_FREED) {
                // Without hits the loop proves nothing. Nano-sized and medium sizes may be unreachable.
                size_t lo = ns[k] * 8, hi = ns[k] * 16;
                int must_hit = (lo > 256 && hi <= 1008) || (lo > 1008 && hi <= 32 * 1024);
                int vacuous = grow_hits == 0;
                printf("%s n=%zu %-20s grew in place into the freed block %ld of %d times%s\n",
                        vacuous && must_hit ? "FAIL" : "ok  ", ns[k], mode_names[m], grow_hits, ITERS,
                        vacuous && !must_hit ? " (not reachable here: nano or medium)" : "");
                failures += vacuous && must_hit;
            }
        }
    }

    // Supports "statistics only, not a leak": resident size stays flat while shrinking and growing.
    // This also holds without the fix, so it is not a regression check.
    for (enum mode m = SHRINK_HALF; m <= GROW_DOUBLE; m++) {
        batch(m, 64, WARMUP);
        long r0 = rss();
        batch(m, 64, RSS_ITERS);
        long dr = rss() - r0;
        int bad = dr > RSS_SLACK;
        printf("%s %-20s rss %+ld bytes over %d iterations\n", bad ? "FAIL" : "ok  ", mode_names[m], dr, RSS_ITERS);
        failures += bad;
    }
    printf(failures ? "FAILED: %d checks\n" : "PASS\n", failures);
    return failures ? 1 : 0;
}
