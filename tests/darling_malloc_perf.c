/*
 * Correctness tests and microbenchmarks for libsystem_malloc hot paths.
 */

#include <dlfcn.h>
#include <errno.h>
#include <malloc/malloc.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
	if (!(cond)) { \
		fprintf(stderr, "FAIL (%s:%d): " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
		g_failures++; \
	} \
} while (0)

static double now_ms(void) {
	struct timespec ts = { 0, 0 };
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0.0;
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void fill_pattern(void *p, size_t n, uint8_t seed) {
	uint8_t *b = (uint8_t *)p;
	for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(seed ^ (i * 131u + 17u));
}

static int verify_pattern(const void *p, size_t n, uint8_t seed) {
	const uint8_t *b = (const uint8_t *)p;
	for (size_t i = 0; i < n; i++) {
		if (b[i] != (uint8_t)(seed ^ (i * 131u + 17u))) return 0;
	}
	return 1;
}

static void test_size_classes(void) {
	static const size_t sizes[] = {
		0, 1, 8, 16, 24, 32, 48, 64, 96, 128, 256, 512, 1008,
		1024, 2048, 4096, 8192, 15360, 16384, 32768, 65536, 131072, 262144
	};
	const size_t n_sizes = sizeof(sizes) / sizeof(sizes[0]);
	void *ptrs[sizeof(sizes) / sizeof(sizes[0])] = { NULL };

	for (size_t i = 0; i < n_sizes; i++) {
		size_t req = sizes[i];
		size_t good = malloc_good_size(req);
		CHECK(good >= req, "malloc_good_size(%zu) = %zu < req", req, good);
		ptrs[i] = malloc(req);
		CHECK(ptrs[i] != NULL, "malloc(%zu) returned NULL", req);
		if (!ptrs[i]) continue;
		size_t actual = malloc_size(ptrs[i]);
		CHECK(actual >= req, "malloc_size(%zu) = %zu < req", req, actual);
		fill_pattern(ptrs[i], req, (uint8_t)(i + 1));
	}
	for (size_t i = 0; i < n_sizes; i++) {
		if (!ptrs[i]) continue;
		CHECK(verify_pattern(ptrs[i], sizes[i], (uint8_t)(i + 1)),
			"payload corrupted for size %zu", sizes[i]);
		free(ptrs[i]);
	}
}

static void test_calloc_and_overflow(void) {
	void *(*volatile real_calloc)(size_t, size_t) = calloc;
	static const size_t sizes[] = { 16, 64, 256, 1024, 4096, 32768, 131072 };
	for (size_t i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
		size_t sz = sizes[i];
		uint8_t *p = (uint8_t *)real_calloc(1, sz);
		CHECK(p != NULL, "calloc(1, %zu) returned NULL", sz);
		if (!p) continue;
		const volatile uint8_t *vp = p;
		int nonzero = 0;
		for (size_t j = 0; j < sz; j++) {
			if (vp[j] != 0) { nonzero = 1; break; }
		}
		CHECK(!nonzero, "calloc(1, %zu) not zeroed", sz);
		free(p);
	}
	errno = 0;
	void *ov = real_calloc((SIZE_MAX / 2) + 2, 2);
	int saved_errno = errno;
	CHECK(ov == NULL, "calloc overflow unexpectedly succeeded");
	CHECK(saved_errno == ENOMEM, "calloc overflow errno=%d != ENOMEM", saved_errno);
	if (ov) free(ov);
}
static void test_realloc_transitions(void) {
	static const size_t seq[] = { 24, 192, 1536, 12288, 65536, 4096, 96, 16 };
	void *p = realloc(NULL, seq[0]);
	CHECK(p != NULL, "realloc(NULL, %zu) failed", seq[0]);
	if (!p) return;
	fill_pattern(p, seq[0], 0x5A);
	size_t prev_sz = seq[0];
	for (size_t i = 1; i < sizeof(seq) / sizeof(seq[0]); i++) {
		size_t next_sz = seq[i];
		size_t keep = prev_sz < next_sz ? prev_sz : next_sz;
		void *np = realloc(p, next_sz);
		CHECK(np != NULL, "realloc(%zu -> %zu) failed", prev_sz, next_sz);
		if (!np) { free(p); return; }
		CHECK(verify_pattern(np, keep, 0x5A),
			"realloc(%zu -> %zu) corrupted first %zu bytes", prev_sz, next_sz, keep);
		CHECK(malloc_size(np) >= next_sz,
			"realloc(%zu) malloc_size %zu < req", next_sz, malloc_size(np));
		fill_pattern(np, next_sz, 0x5A);
		p = np;
		prev_sz = next_sz;
	}
	void *np = realloc(p, 1);
	CHECK(np != NULL, "realloc(%zu -> 1) failed", prev_sz);
	free(np ? np : p);
}
static void test_aligned_allocations(void) {
	static const size_t aligns[] = { 16, 64, 256, 4096 };
	for (size_t i = 0; i < sizeof(aligns) / sizeof(aligns[0]); i++) {
		void *p = NULL;
		int rc = posix_memalign(&p, aligns[i], 300);
		CHECK(rc == 0 && p != NULL, "posix_memalign(align=%zu) rc=%d", aligns[i], rc);
		if (rc == 0 && p != NULL) {
			CHECK(((uintptr_t)p & (aligns[i] - 1)) == 0, "misaligned %p", p);
			fill_pattern(p, 300, (uint8_t)(0xA0 + i));
			CHECK(verify_pattern(p, 300, (uint8_t)(0xA0 + i)), "aligned payload mismatch");
			free(p);
		}
	}
	void *bad = (void *)0x1234;
	CHECK(posix_memalign(&bad, 24, 64) == EINVAL, "posix_memalign(24) != EINVAL");
	/* an alignment below sizeof(void *) is invalid: 4 on a 64-bit slice, 2 on i386 (where 4 is valid) */
	CHECK(posix_memalign(&bad, sizeof(void *) / 2, 64) == EINVAL, "posix_memalign(sizeof(void *) / 2) != EINVAL");
	long pgsz = sysconf(_SC_PAGESIZE);
	CHECK(pgsz > 0, "sysconf(_SC_PAGESIZE) = %ld", pgsz);
	void *vp = valloc(128);
	CHECK(vp != NULL, "valloc(128) failed");
	if (vp && pgsz > 0) {
		CHECK(((uintptr_t)vp & ((uintptr_t)pgsz - 1)) == 0, "valloc misaligned %p", vp);
		memset(vp, 0x33, 128);
	}
	free(vp);
}
static void test_malloc_type_entrypoints(void) {
	void *(*mt_malloc)(size_t, uint64_t) = dlsym(RTLD_DEFAULT, "malloc_type_malloc");
	void *(*mt_calloc)(size_t, size_t, uint64_t) = dlsym(RTLD_DEFAULT, "malloc_type_calloc");
	void *(*mt_realloc)(void *, size_t, uint64_t) = dlsym(RTLD_DEFAULT, "malloc_type_realloc");
	void (*mt_free)(void *, uint64_t) = dlsym(RTLD_DEFAULT, "malloc_type_free");
	int (*mt_memalign)(void **, size_t, size_t, uint64_t) =
		dlsym(RTLD_DEFAULT, "malloc_type_posix_memalign");

	if (!mt_malloc || !mt_calloc || !mt_realloc || !mt_free || !mt_memalign) {
		CHECK(0, "missing malloc_type_* symbols in runtime");
		return;
	}
	const uint64_t fake_type_id = 0x123456789abcdef0ULL;
	void *p = mt_malloc(48, fake_type_id);
	CHECK(p != NULL, "malloc_type_malloc failed");
	if (p) {
		fill_pattern(p, 48, 0x77);
		void *np = mt_realloc(p, 384, fake_type_id);
		CHECK(np != NULL, "malloc_type_realloc returned NULL");
		if (np) {
			p = np;
			CHECK(verify_pattern(p, 48, 0x77), "malloc_type_realloc payload mismatch");
		}
		mt_free(p, fake_type_id);
	}
	uint8_t *c = (uint8_t *)mt_calloc(4, 32, fake_type_id);
	CHECK(c != NULL && c[0] == 0 && c[127] == 0, "malloc_type_calloc failed");
	mt_free(c, fake_type_id);
	void *ap = NULL;
	int rc = mt_memalign(&ap, 64, 128, fake_type_id);
	CHECK(rc == 0 && ap != NULL && (((uintptr_t)ap & 63) == 0), "malloc_type_posix_memalign failed");
	if (rc == 0) mt_free(ap, fake_type_id);
}
#define MT_HANDOFF_COUNT 512
struct mt_worker_arg { int tid; void **handoff_out; int errs; };

static void *mt_stress_worker(void *raw) {
	struct mt_worker_arg *arg = (struct mt_worker_arg *)raw;
	void *ring[128] = { NULL };
	size_t sizes[128] = { 0 };
	uint8_t seeds[128] = { 0 };

	for (int iter = 0; iter < 4000; iter++) {
		int idx = iter & 127;
		if (ring[idx]) {
			if (!verify_pattern(ring[idx], sizes[idx], seeds[idx])) arg->errs++;
			if ((iter & 3) == 0) {
				size_t ns = (sizes[idx] == 48) ? 512 : 48;
				size_t keep = sizes[idx] < ns ? sizes[idx] : ns;
				void *np = realloc(ring[idx], ns);
				if (!np) {
					arg->errs++;
				} else {
					if (!verify_pattern(np, keep, seeds[idx])) arg->errs++;
					ring[idx] = np;
					sizes[idx] = ns;
					fill_pattern(np, ns, seeds[idx]);
				}
			}
			free(ring[idx]);
		}
		size_t req = (size_t)(16 + ((iter * 37 + arg->tid * 19) % 2400));
		uint8_t seed = (uint8_t)(arg->tid * 53 + iter);
		ring[idx] = malloc(req);
		if (!ring[idx]) { arg->errs++; sizes[idx] = 0; }
		else { sizes[idx] = req; seeds[idx] = seed; fill_pattern(ring[idx], req, seed); }
	}
	for (int i = 0; i < 128; i++) free(ring[i]);
	for (int i = 0; i < MT_HANDOFF_COUNT; i++) {
		arg->handoff_out[i] = malloc(64 + (size_t)(i % 192));
		if (!arg->handoff_out[i]) arg->errs++;
		else fill_pattern(arg->handoff_out[i], 64, (uint8_t)(arg->tid + i));
	}
	return NULL;
}
static void test_multithreaded_stress(void) {
	enum { NTHREADS = 4 };
	void *handoffs[NTHREADS][MT_HANDOFF_COUNT];
	pthread_t th[NTHREADS];
	struct mt_worker_arg args[NTHREADS];
	int started[NTHREADS] = { 0 };

	memset(handoffs, 0, sizeof(handoffs));
	for (int t = 0; t < NTHREADS; t++) {
		args[t].tid = t; args[t].handoff_out = handoffs[t]; args[t].errs = 0;
		int rc = pthread_create(&th[t], NULL, mt_stress_worker, &args[t]);
		CHECK(rc == 0, "pthread_create(%d) failed rc=%d", t, rc);
		started[t] = (rc == 0);
	}
	for (int t = 0; t < NTHREADS; t++) {
		if (!started[t]) continue;
		pthread_join(th[t], NULL);
		CHECK(args[t].errs == 0, "worker %d reported %d errors", t, args[t].errs);
		for (int i = 0; i < MT_HANDOFF_COUNT; i++) {
			void *p = handoffs[t][i];
			CHECK(p != NULL && verify_pattern(p, 64, (uint8_t)(t + i)),
				"cross-thread handoff corrupt t=%d i=%d", t, i);
			free(p);
		}
	}
}

static void test_fork_safety(void) {
	void *pre = malloc(96);
	CHECK(pre != NULL, "pre-fork malloc failed");
	if (!pre) return;
	fill_pattern(pre, 96, 0x3C);

	pid_t pid = fork();
	CHECK(pid >= 0, "fork() failed errno=%d", errno);
	if (pid < 0) { free(pre); return; }
	if (pid == 0) {
		void *c1 = malloc(48);
		void *c2 = malloc(2048);
		if (!c1 || !c2) _exit(10);
		memset(c1, 0x11, 48);
		memset(c2, 0x22, 2048);
		c1 = realloc(c1, 256);
		if (!c1 || !verify_pattern(pre, 96, 0x3C)) _exit(11);
		free(c1);
		free(c2);
		free(pre);
		_exit(0);
	}
	int status = -1;
	CHECK(waitpid(pid, &status, 0) == pid, "waitpid failed");
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0, "child status=0x%x", status);
	CHECK(verify_pattern(pre, 96, 0x3C), "parent pre-fork buffer corrupted");
	free(pre);
}
struct bench_mt_arg { int iters; uintptr_t sink; int errs; };

static void *bench_mt_worker(void *raw) {
	struct bench_mt_arg *arg = (struct bench_mt_arg *)raw;
	void *batch[64];
	uintptr_t sink = 0;
	for (int i = 0; i < arg->iters; i += 64) {
		for (int j = 0; j < 64; j++) {
			batch[j] = malloc((size_t)(16 + ((j & 7) * 24)));
			if (!batch[j]) { arg->errs++; continue; }
			((volatile uint8_t *)batch[j])[0] = (uint8_t)j;
		}
		for (int j = 0; j < 64; j++) {
			sink ^= (uintptr_t)batch[j];
			free(batch[j]);
		}
	}
	arg->sink = sink;
	return NULL;
}

static void run_benchmarks(void) {
	void *(*volatile real_malloc)(size_t) = malloc;
	void *(*volatile real_calloc)(size_t, size_t) = calloc;
	void *batch[256];
	uintptr_t sink = 0;
	for (int j = 0; j < 256; j++) {
		void *w = real_malloc(64);
		if (w) ((volatile uint8_t *)w)[0] = 1;
		free(w);
	}

	double t0 = now_ms();
	for (int i = 0; i < 1999872; i += 256) {
		for (int j = 0; j < 256; j++) {
			batch[j] = real_malloc((size_t)(16 + ((j & 15) << 4)));
			CHECK(batch[j] != NULL, "bench tiny_churn malloc NULL");
			if (batch[j]) ((volatile uint8_t *)batch[j])[0] = (uint8_t)j;
		}
		for (int j = 255; j >= 0; j--) { sink ^= (uintptr_t)batch[j]; free(batch[j]); }
	}
	double t_tiny_churn = now_ms() - t0;

	t0 = now_ms();
	for (int i = 0; i < 499968; i += 128) {
		for (int j = 0; j < 128; j++) {
			batch[j] = real_calloc(1, 64);
			CHECK(batch[j] != NULL, "bench tiny_calloc NULL");
			if (batch[j]) ((volatile uint8_t *)batch[j])[0] = (uint8_t)j;
		}
		for (int j = 0; j < 128; j++) { sink ^= (uintptr_t)batch[j]; free(batch[j]); }
	}
	double t_tiny_calloc = now_ms() - t0;

	t0 = now_ms();
	for (int i = 0; i < 200000; i++) {
		void *p = real_malloc(32);
		CHECK(p != NULL, "bench realloc(32) NULL");
		if (!p) break;
		((volatile uint8_t *)p)[0] = 1;
		static const size_t rs[] = { 128, 2048, 64 };
		for (int k = 0; k < 3; k++) {
			void *np = realloc(p, rs[k]);
			CHECK(np != NULL, "bench realloc(%zu) NULL", rs[k]);
			if (!np) break;
			p = np;
			((volatile uint8_t *)p)[rs[k] - 1] = (uint8_t)(k + 2);
		}
		sink ^= (uintptr_t)p;
		free(p);
	}
	double t_mixed_realloc = now_ms() - t0;

	pthread_t th[4];
	struct bench_mt_arg bargs[4];
	int started[4] = { 0 };
	t0 = now_ms();
	for (int t = 0; t < 4; t++) {
		bargs[t].iters = 499968; bargs[t].sink = 0; bargs[t].errs = 0;
		int rc = pthread_create(&th[t], NULL, bench_mt_worker, &bargs[t]);
		CHECK(rc == 0, "bench pthread_create(%d) failed rc=%d", t, rc);
		started[t] = (rc == 0);
	}
	for (int t = 0; t < 4; t++) {
		if (!started[t]) continue;
		pthread_join(th[t], NULL);
		CHECK(bargs[t].errs == 0, "bench worker %d had %d errs", t, bargs[t].errs);
		sink ^= bargs[t].sink;
	}
	double t_mt_churn = now_ms() - t0;

	printf("BENCH tiny_churn_ms=%.2f tiny_calloc_ms=%.2f mixed_realloc_ms=%.2f mt_tiny_churn_ms=%.2f sink=%lu\n",
		t_tiny_churn, t_tiny_calloc, t_mixed_realloc, t_mt_churn, (unsigned long)sink);
}

int main(int argc, char **argv) {
	int do_bench = 0;
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--bench") == 0) do_bench = 1;
	}
	test_size_classes();
	test_calloc_and_overflow();
	test_realloc_transitions();
	test_aligned_allocations();
	test_malloc_type_entrypoints();
	test_multithreaded_stress();
	test_fork_safety();
	if (do_bench && g_failures == 0) run_benchmarks();
	if (g_failures != 0) {
		fprintf(stderr, "MALLOC_TESTS_FAILED count=%d\n", g_failures);
		return 1;
	}
	printf("ALL_MALLOC_TESTS_PASS\n");
	return 0;
}
