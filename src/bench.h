/* SPDX-License-Identifier: MIT */
#ifndef __BENCH_H__
#define __BENCH_H__
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <linux/limits.h>

/* architecture dependent configuration */ 
#define PAGE_SIZE 4096
#define CACHELINE_SIZE 64
#define CACHELINE_ALIGNED __attribute__((aligned(CACHELINE_SIZE)))

/* benchmark control structures */ 
#define BENCH_ARG_BYTES (PATH_MAX * 4)
#define BENCH_PROFILE_CMD_BYTES (PATH_MAX * 2)
#define WORKER_MAX_PRIVATE 4

struct bench;
struct worker;

struct bench_operations {
	/* Workers prepare disjoint data or explicitly partition a shared tree. */
	int parallel_pre_work;
	void (*report_bench)(struct bench *bench, FILE *out);
	int (*pre_work)(struct worker*);
	int (*main_work)(struct worker*);
	int (*post_work)(struct worker*);
};

struct bench {
	int parallel_init;
	volatile int start;
	volatile int stop;

	int ncpu;
	int nbg;
	unsigned int duration;
	int	directio;
	struct worker *workers; 
	struct bench_operations ops;
	char profile_start_cmd[BENCH_PROFILE_CMD_BYTES];
	char profile_stop_cmd[BENCH_PROFILE_CMD_BYTES];
	char profile_stat_file[PATH_MAX];
	char args[BENCH_ARG_BYTES];
	int cutoff;
	uint64_t start_ns, end_ns;
} CACHELINE_ALIGNED;

struct worker {
	struct bench *bench;
	int id;
	int is_bg;

	volatile int ready;
	volatile int ret;

	volatile uint64_t clocks; 
	volatile uint64_t usecs;
	volatile double   works;
	/* Benchmarks whose main_work is bounded by an input list (MWUL: unlink
	 * every file it prepared) set this when that list is exhausted before
	 * the duration alarm; a short run is then complete, not truncated. */
	volatile int work_done;

	uint64_t private[WORKER_MAX_PRIVATE];
	char *page;		/*private data buffer*/
	/* Preserve the existing main_work timestamps, before post_work. */
	volatile uint64_t core_start_us;
	volatile uint64_t core_end_us;
	int tid;
	uint64_t prepared;
	uint64_t completed;
	int error;
	int exhausted;
} CACHELINE_ALIGNED;

static inline uint64_t bench_monotonic_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static inline int worker_can_submit(struct worker *worker)
{
	struct bench *bench = worker->bench;

	return !bench->stop && (!bench->cutoff || bench_monotonic_ns() < bench->end_ns);
}

static inline void worker_completed(struct worker *worker)
{
	if (worker->bench->cutoff && bench_monotonic_ns() < worker->bench->end_ns) {
		uint64_t completed = __atomic_load_n(&worker->completed, __ATOMIC_RELAXED);

		/* This worker is the only writer. The supervisor takes a snapshot. */
		__atomic_store_n(&worker->completed, completed + 1, __ATOMIC_RELAXED);
	}
}

struct bench *alloc_bench(int ncpu, int nbg);
void run_bench(struct bench *bench);
void report_bench(struct bench *bench, FILE *out);
int bench_error(struct bench *bench);

/* cpuinfo */
extern const unsigned int PHYSICAL_CHIPS;
extern const unsigned int CORE_PER_CHIP;
extern const unsigned int SMT_LEVEL;
extern const unsigned int CACHE_PER_CORE;
extern const unsigned int seq_cores[];
extern const unsigned int rr_cores[];

/* debug stuff */
#include <stdio.h>
#define HERE() printf("%s:%d\n", __func__, __LINE__)

#endif /* __BENCH_H__ */
