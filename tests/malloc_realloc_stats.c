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
// A free()d block may sit in a last-free cache (one each for tiny, small and medium, in every
// magazine), still counted as in use. Magazines are chosen by the CPU the thread runs on, so a
// thread that migrates leaves a cached block behind in each magazine it visited: the slack scales
// with the CPU count and, for bytes, with the block sizes of the loop.
static int ncpu;
static long BLOCKS_SLACK;
static long bytes_slack(size_t n) { return (long)ncpu * (64 * 1024 + 3 * (long)n * 16); }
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
            // For the 2n variant b is one quantum bigger than the grown block: if it were exactly the
            // size that realloc leaves in the cache, malloc would hand the cache block out as b, in
            // front of a, and the two would not be adjacent.
            size_t extra = n * 8 > 1008 ? 512 : 16;
            void *a = malloc(n * 8), *b = malloc(mode == GROW_INTO_FREED ? n * 8 : n * 16 + extra);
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
    ncpu = 1;
    size_t len = sizeof ncpu;
    if (sysctlbyname("hw.activecpu", &ncpu, &len, NULL, 0) || ncpu < 1) ncpu = 1;
    BLOCKS_SLACK = 3L * ncpu + 4;
    printf("hw.activecpu %d, blocks slack %ld\n", ncpu, BLOCKS_SLACK);
    for (size_t k = 0; k < sizeof ns / sizeof *ns; k++) {
        for (enum mode m = CALLOC_FREE; m <= GROW_INTO_FREED_BIG; m++) {
            batch(m, ns[k], WARMUP);
            long b0, y0, b1, y1;
            stats(&b0, &y0);
            grow_hits = 0;
            batch(m, ns[k], ITERS);
            stats(&b1, &y1);
            long db = b1 - b0, dy = y1 - y0;
            int bad = db > BLOCKS_SLACK || db < -BLOCKS_SLACK || dy > bytes_slack(ns[k]) || dy < -bytes_slack(ns[k]);
            printf("%s n=%zu %-20s blocks_in_use %+ld size_in_use %+ld over %d iterations\n",
                    bad ? "FAIL" : "ok  ", ns[k], mode_names[m], db, dy, ITERS);
            failures += bad;
            if (m >= GROW_INTO_FREED) {
                // Without hits the loop proves nothing. Nano-sized and medium sizes may be unreachable.
                size_t lo = ns[k] * 8, hi = ns[k] * 16;
                // Only the same-size variant is required to hit: the 2n variant depends on how the free
                // list happens to place a and b next to each other.
                // On i386 there is no nano zone, and the tiny blocks of this size are not laid out next to each other, so the
                // grow-into-the-cache path is only required for small and medium sizes there.
#ifdef __LP64__
                int tiny_must_hit = lo > 256 && hi <= 1008;
#else
                int tiny_must_hit = 0;
#endif
                int must_hit = m == GROW_INTO_FREED && (tiny_must_hit || (lo > 1008 && hi <= 32 * 1024));
                int vacuous = grow_hits == 0;
                printf("%s n=%zu %-20s grew in place into the freed block %ld of %d times%s\n",
                        vacuous && must_hit ? "FAIL" : "ok  ", ns[k], mode_names[m], grow_hits, ITERS,
                        vacuous && !must_hit ? " (not required: nano, medium, or a and b not adjacent)" : "");
                failures += vacuous && must_hit;
            }
        }
    }

    // info: does a residual grow with the iteration count (a leak) or stay constant (cached blocks)?
    // Each count starts from a fresh warm-up and snapshot. Not checked.
    size_t scale_ns[] = { 512, 16384 };
    int scale_iters[] = { 1000, 5000, 20000 };
    for (size_t k = 0; k < sizeof scale_ns / sizeof *scale_ns; k++) {
        for (size_t j = 0; j < sizeof scale_iters / sizeof *scale_iters; j++) {
            long b0, y0, b1, y1;
            batch(SHRINK_ONE, scale_ns[k], WARMUP);
            stats(&b0, &y0);
            batch(SHRINK_ONE, scale_ns[k], scale_iters[j]);
            stats(&b1, &y1);
            printf("info: n=%zu shrink(1) over %5d iterations: blocks_in_use %+ld size_in_use %+ld\n",
                    scale_ns[k], scale_iters[j], b1 - b0, y1 - y0);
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
