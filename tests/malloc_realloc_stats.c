// Regression test: malloc_zone_statistics(NULL, ...) must return to its baseline after
// realloc shrink/grow and posix_memalign loops (realloc shrinking in place used to leave a
// phantom object behind in the tiny allocator, and the small allocator never decremented its
// object count on free). Plain C, exits non-zero on failure.
#include <malloc/malloc.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>

#define WARMUP 1000
#define ITERS 5000
#define RSS_ITERS 200000
// A free()d block may sit in the per-magazine last-free cache, still counted as in use.
#define BLOCKS_SLACK 4
#define BYTES_SLACK (64 * 1024)
#define RSS_SLACK (4 * 1024 * 1024)

enum mode { CALLOC_FREE, SHRINK_HALF, SHRINK_ONE, GROW_DOUBLE, MEMALIGN };

static const char *mode_names[] = { "calloc/free", "shrink(n/2)", "shrink(1)", "grow(2n)", "posix_memalign(64)" };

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
    size_t ns[] = { 4, 16, 64, 512, 2048 };
    int failures = 0;
    for (size_t k = 0; k < sizeof ns / sizeof *ns; k++) {
        for (enum mode m = CALLOC_FREE; m <= MEMALIGN; m++) {
            batch(m, ns[k], WARMUP);
            long b0, y0, b1, y1;
            stats(&b0, &y0);
            batch(m, ns[k], ITERS);
            stats(&b1, &y1);
            long db = b1 - b0, dy = y1 - y0;
            int bad = db > BLOCKS_SLACK || db < -BLOCKS_SLACK || dy > BYTES_SLACK || dy < -BYTES_SLACK;
            printf("%s n=%zu %-20s blocks_in_use %+ld size_in_use %+ld over %d iterations\n",
                    bad ? "FAIL" : "ok  ", ns[k], mode_names[m], db, dy, ITERS);
            failures += bad;
        }
    }

    // Real leak bound: resident size must stay flat while shrinking and growing.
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
