// SPDX-License-Identifier: MIT
#include <sys/time.h>
#include <time.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include <fcntl.h>

#include <execinfo.h>
#include <sys/wait.h>

#include "bench.h"
#include "fxmark.h"
#include "cpupol.h"
#include "rdtsc.h"

static struct bench *running_bench;

static uint64_t usec(void)
{
        struct timespec ts;
        clock_gettime(CLOCK_MONOTONIC, &ts);
        return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static uint64_t monotonic_usec(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

static inline void nop_pause(void)
{
        __asm __volatile("pause");
}

static inline void wmb(void)
{
        __asm__ __volatile__("sfence":::"memory");
}

/*
 * Ensure forked workers terminate if the coordinating parent dies.
 * The double-ppid check closes the race where parent exits between fork()
 * and PR_SET_PDEATHSIG setup in the child.
 */
static void arm_parent_death_signal_or_exit(void)
{
        pid_t parent = getppid();

        if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0)
                return;

        if (getppid() != parent)
                _exit(1);
}

static int setaffinity(int c)
{
        cpu_set_t cpuset, observed;
        if (c < 0 || c >= CPU_SETSIZE)
                return EINVAL;
        CPU_ZERO(&cpuset);
        CPU_SET(c, &cpuset);
        if (sched_setaffinity(0, sizeof(cpuset), &cpuset) ||
            sched_getaffinity(0, sizeof(observed), &observed))
                return errno;
        return CPU_COUNT(&observed) == 1 && CPU_EQUAL(&cpuset, &observed) ? 0 : EINVAL;
}

struct bench *alloc_bench(int ncpu, int nbg)
{
        struct bench *bench; 
        struct worker *worker;
        void *shmem;
        int shmem_size = sizeof(*bench) + sizeof(*worker) * ncpu;
        int i;
        
        /* alloc shared memory using mmap */
        shmem = mmap(0, shmem_size, PROT_READ | PROT_WRITE, 
                     MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (shmem == MAP_FAILED)
                return NULL;
        memset(shmem, 0, shmem_size);

        /* init. */ 
        bench = (struct bench *)shmem;
        bench->ncpu = ncpu; 
        bench->nbg  = nbg;
        bench->workers = (struct worker*)(shmem + sizeof(*bench));
        for (i = 0; i < ncpu; ++i) {
                worker = &bench->workers[i];
                worker->bench = bench;
                worker->id = seq_cores[i];
		worker->is_bg = i >= (ncpu - nbg);
        }

        return bench;
}

static void sighandler(int x)
{
        running_bench->stop = 1;
}

#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-result"

static void print_backtrace(void)
{
	void *buffer[128];
	int nptrs = backtrace(buffer, 128);

	fprintf(stderr,
		"# ERROR: worker init failed -- backtrace (%d frames):\n",
		nptrs);
	backtrace_symbols_fd(buffer, nptrs, STDERR_FILENO);
}

static void cutoff_sleep(uint64_t ns)
{
	struct timespec when = {ns / 1000000000, ns % 1000000000};
	int error;

	do {
		error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &when, NULL);
	} while (error == EINTR);
	if (error)
		exit(1);
}

static void cutoff_worker(struct worker *worker)
{
	struct bench *bench = worker->bench;
	int rc;

	while (!__atomic_load_n(&bench->start, __ATOMIC_ACQUIRE))
		usleep(1000);
	cutoff_sleep(bench->start_ns);
	rc = bench->ops.main_work(worker);
	__atomic_store_n(&worker->error, rc, __ATOMIC_RELEASE);
	if (!rc && bench_monotonic_ns() < bench->end_ns)
		__atomic_store_n(&worker->exhausted, 1, __ATOMIC_RELAXED);
	for (;;)
		pause();
}

static void worker_main(void *arg)
{
	struct worker *worker = (struct worker*)arg;
	struct bench *bench = worker->bench;
	int worker_index = worker - bench->workers;
	uint64_t s_clk = 1, s_us = 1;
	uint64_t e_clk = 1, e_us = 1;
	int err = 0;

	/* set affinity */
	err = setaffinity(worker->id);
	if (err)
		fprintf(stderr, "# ERROR: worker CPU binding/readback failed: cpu=%d ret=%d\n",
			worker->id, err);
	else {
		fprintf(stdout, "# CPU_BIND worker=%d cpu=%d affinity=single\n", worker_index, worker->id);
		fflush(stdout);
	}

	/* pre-work */
	if (!err && bench->ops.pre_work) {
		err = bench->ops.pre_work(worker);
		if (err)
			print_backtrace();
	}

	/*
	 * Signal init completion BEFORE jumping to err_out.
	 * This is the core deadlock fix: even on pre_work failure, the parent
	 * sees ready == 1 and can check ret rather than spinning forever.
	 * ret is written before ready (ordering enforced by wmb) so the parent
	 * sees a consistent snapshot.
	 */
	worker->ret = err;
	worker->tid = getpid();
	worker->prepared = worker->private[0];
	__atomic_store_n(&worker->ready, 1, __ATOMIC_RELEASE);

	/* skip barrier and main_work when init failed */
	if (err) {
		/*
		 * Worker 0 runs in the master process.  If its init fails
		 * it must still release the sibling workers from the start
		 * spin: without this, run_bench spins in wait_workers while
		 * every child spins on !bench->start forever (observed:
		 * DWTL hanging 40+ min with the master in wait_workers and
		 * the children in the bench.c:150 spin — indistinguishable
		 * from a kernel hang, and no init-failure message is ever
		 * printed for worker 0).  The children then run main_work
		 * against an unprepared tree and the case fails with the
		 * real error visible in worker 0's ret.
		 */
		if (!worker_index && !bench->parallel_init && !bench->cutoff) {
			fprintf(stderr,
				"# ERROR: worker 0 init failed: ret=%d (%s)\n",
				err, strerror(err));
			bench->start = 1;
			wmb();
		}
		worker->clocks = 1;
		return;
	}

	if (bench->cutoff) {
		cutoff_worker(worker);
		return;
	}

	/* wait for start signal */
	if (worker_index || bench->parallel_init) {
		while (!bench->start)
			usleep(1000);
	} else {
		/* are all workers ready? */
		int i;
		for (i = 1; i < bench->ncpu; i++) {
			struct worker *w = &bench->workers[i];
			while (!w->ready)
				nop_pause();
		}
		/*
		 * run-fxmark already syncs and drops caches before invoking
		 * fxmark. Avoid a global sync() here to prevent long stalls.
		 */

		/* start performance profiling */
		if (bench->profile_start_cmd[0])
			system(bench->profile_start_cmd);

		/* ok, before running, set timer */
		if (signal(SIGALRM, sighandler) == SIG_ERR) {
			err = errno;
			goto err_out;
		}
		running_bench = bench;
		alarm(bench->duration);
		bench->start = 1;
		wmb();
	}

	/* start time */
	if (bench->parallel_init && bench->stop) {
		worker->clocks = 1;
		return;
	}
	s_clk = rdtsc_beg();
	s_us = usec();

	/* main work */
	if (bench->ops.main_work) {
		err = bench->ops.main_work(worker);
		if (err)
			bench->stop = 1;
	}

	/* end time */
	e_clk = rdtsc_end();
	e_us = usec();

	/* stop performance profiling */
	if (!bench->parallel_init && !worker_index && bench->profile_stop_cmd[0])
		system(bench->profile_stop_cmd);

	/* post-work */
	if (bench->ops.post_work) {
		int cleanup_err = bench->ops.post_work(worker);
		if (!err)
			err = cleanup_err;
	}
err_out:
	worker->ret = err;
	worker->core_start_us = s_us;
	worker->core_end_us = e_us;
	worker->usecs = e_us - s_us;
	wmb();
	worker->clocks = e_clk - s_clk;
}

static void wait_workers(struct bench *bench)
{
	int i;

	for (i = 0; i < bench->ncpu; i++) {
		struct worker *w = &bench->workers[i];
		while (!w->clocks)
			nop_pause();
	}
}

/* Parent coordinates all workers, including worker 0. No measured work may
 * start until every initializer succeeds. Sleeping barriers avoid consuming
 * the CPUs and memory bandwidth needed by workers still preparing data. */
static void run_bench_parallel(struct bench *bench)
{
	pid_t children[bench->ncpu];
	int i, left = 0, failed = 0;
	uint64_t begin = monotonic_usec();
	uint64_t limit = (3ULL * bench->duration + 30) * 1000000;
	const char *init_limit = getenv("FXMARK_INIT_TIMEOUT_SEC");

	if (init_limit && *init_limit) {
		char *end;
		unsigned long long seconds = strtoull(init_limit, &end, 10);

		if (!*end && seconds > 0 && seconds <= 3600)
			limit = seconds * 1000000;
	}

	for (i = 0; i < bench->ncpu; i++)
		children[i] = -1;
	for (i = 0; i < bench->ncpu; i++) {
		pid_t pid = fork();
		if (pid < 0) {
			bench->workers[i].ret = errno;
			failed = 1;
			break;
		}
		if (!pid) {
			arm_parent_death_signal_or_exit();
			worker_main(&bench->workers[i]);
			_exit(0);
		}
		children[i] = pid;
		left++;
	}
	while (!failed) {
		int ready = 0;
		for (i = 0; i < bench->ncpu; i++) {
			struct worker *w = &bench->workers[i];
			int status;
			pid_t ret = waitpid(children[i], &status, WNOHANG);
			if (ret == children[i]) {
				children[i] = -1;
				left--;
				if (!w->ret)
					w->ret = ECHILD;
			}
			if (w->ret) {
				failed = 1;
				break;
			}
			ready += !!w->ready;
		}
		if (failed || ready == bench->ncpu)
			break;
		if (monotonic_usec() - begin > limit) {
			for (i = 0; i < bench->ncpu; i++)
				if (!bench->workers[i].ready)
					bench->workers[i].ret = ETIMEDOUT;
			failed = 1;
			break;
		}
		usleep(1000);
	}
	fprintf(stderr, "# INIT parallel workers=%d seconds=%.6f status=%s\n",
		bench->ncpu, (monotonic_usec() - begin) / 1000000.0,
		failed ? "failed" : "ready");
	if (!failed) {
		uint64_t units = 0, minimum = UINT64_MAX, maximum = 0;
		for (i = 0; i < bench->ncpu; i++) {
			uint64_t n = bench->workers[i].private[0];
			units += n;
			if (n < minimum) minimum = n;
			if (n > maximum) maximum = n;
		}
		fprintf(stderr, "# PREPARED private0_total=%llu min=%llu max=%llu\n",
			(unsigned long long)units, (unsigned long long)minimum,
			(unsigned long long)maximum);
	}
	if (!failed) {
		if (bench->profile_start_cmd[0])
			system(bench->profile_start_cmd);
		running_bench = bench;
		if (signal(SIGALRM, sighandler) == SIG_ERR) {
			bench->workers[0].ret = errno;
			failed = 1;
		} else {
			alarm(bench->duration);
		}
	}
	if (failed)
		bench->stop = 1;
	wmb();
	bench->start = 1;
	while (left) {
		for (i = 0; i < bench->ncpu; i++) {
			int status;
			pid_t ret;
			if (children[i] <= 0)
				continue;
			if (failed)
				kill(children[i], SIGKILL);
			ret = waitpid(children[i], &status, WNOHANG);
			if (ret != children[i])
				continue;
			children[i] = -1;
			left--;
			if (!WIFEXITED(status) || WEXITSTATUS(status)) {
				if (!bench->workers[i].ret)
					bench->workers[i].ret = ECHILD;
				bench->stop = 1;
			}
		}
		if (left)
			usleep(1000);
	}
	alarm(0);
	if (!failed && bench->profile_stop_cmd[0])
		system(bench->profile_stop_cmd);
}

static void cutoff_ready(struct bench *bench, int index, pid_t child, uint64_t limit)
{
	struct worker *worker = &bench->workers[index];
	cpu_set_t cpus;
	int status;

	while (bench_monotonic_ns() < limit) {
		if (waitpid(child, &status, WNOHANG) != 0)
			break;
		if (__atomic_load_n(&worker->ready, __ATOMIC_ACQUIRE)) {
			if (!worker->ret && worker->tid == child &&
			    !sched_getaffinity(child, sizeof(cpus), &cpus) &&
			    CPU_COUNT(&cpus) == 1 && CPU_ISSET(worker->id, &cpus))
				return;
			break;
		}
		usleep(1000);
	}
	fprintf(stderr, "# ERROR: cutoff worker %d failed preparation or CPU verification (rc=%d)\n",
		index, worker->ret);
	exit(1);
}

/* The supervisor remains independent of every foreground syscall. */
static void run_bench_cutoff(struct bench *bench, int receipt)
{
	const char *root = fx_opt_bench(bench)->root;
	const char *limit_text = getenv("FXMARK_INIT_TIMEOUT_SEC");
	uint64_t units = 0, errors = 0, ready_ns, sampled_ns;
	uint64_t completed[bench->ncpu];
	int faults[bench->ncpu], exhausted[bench->ncpu];
	pid_t children[bench->ncpu];
	unsigned long limit = limit_text ? strtoul(limit_text, NULL, 10) : 3600;
	uint64_t ready_limit = bench_monotonic_ns() + limit * 1000000000ULL;
	int fd;

	if (bench->nbg || bench->profile_start_cmd[0] || !limit || receipt < 3)
		exit(1);
	bench->cutoff = 1;
	for (int i = 0; i < bench->ncpu; i++) {
		/* Keep the serial initialization order used by run_bench(). */
		int index = bench->parallel_init ? i : (i + 1) % bench->ncpu;
		pid_t child = fork();

		if (child < 0)
			exit(1);
		if (!child) {
			close(receipt);
			arm_parent_death_signal_or_exit();
			worker_main(&bench->workers[index]);
			_exit(1);
		}
		children[index] = child;
		if (!bench->parallel_init)
			cutoff_ready(bench, index, child, ready_limit);
	}
	if (bench->parallel_init)
		for (int i = 0; i < bench->ncpu; i++)
			cutoff_ready(bench, i, children[i], ready_limit);

	fd = open(root, O_RDONLY | O_DIRECTORY);
	if (fd < 0 || syncfs(fd) || close(fd)) {
		perror("FxMark preparation sync");
		exit(1);
	}
	ready_ns = bench_monotonic_ns();
	bench->start_ns = ready_ns + 100000000;
	bench->end_ns = bench->start_ns + (uint64_t)bench->duration * 1000000000;
	__atomic_store_n(&bench->start, 1, __ATOMIC_RELEASE);
	cutoff_sleep(bench->end_ns);
	sampled_ns = bench_monotonic_ns();
	for (int i = 0; i < bench->ncpu; i++) {
		struct worker *w = &bench->workers[i];
		int status;

		completed[i] = __atomic_load_n(&w->completed, __ATOMIC_RELAXED);
		exhausted[i] = __atomic_load_n(&w->exhausted, __ATOMIC_RELAXED);
		faults[i] = __atomic_load_n(&w->error, __ATOMIC_ACQUIRE);
		if (!faults[i] && waitpid(children[i], &status, WNOHANG) != 0)
			faults[i] = ECHILD;
		units += completed[i];
		errors += faults[i] != 0;
	}

	if (dprintf(receipt, "{\"event\":\"window\",\"protocol\":\"fxmark-cutoff-v1\","
		    "\"receipt_ns\":%" PRIu64 ",\"result\":{\"ready_ns\":%" PRIu64
		    ",\"start_ns\":%" PRIu64 ",\"end_ns\":%" PRIu64 ",\"completed\":%" PRIu64
		    ",\"errors\":%" PRIu64 ",\"workers\":[",
		    sampled_ns, ready_ns, bench->start_ns, bench->end_ns, units, errors) < 0)
		exit(1);
	for (int i = 0; i < bench->ncpu; i++) {
		struct worker *w = &bench->workers[i];

		if (dprintf(receipt, "%s{\"tid\":%d,\"cpu\":%d,\"prepared\":%" PRIu64
			    ",\"completed\":%" PRIu64 ",\"exhausted\":%d,\"error\":%d}",
			    i ? "," : "", w->tid, w->id, w->prepared, completed[i],
			    exhausted[i], faults[i]) < 0)
			exit(1);
	}
	if (dprintf(receipt, "]}}\n") < 0)
		exit(1);
	close(receipt);
	for (;;)
		pause();
}

void run_bench(struct bench *bench)
{
	pid_t children[bench->ncpu];
	int i;
	const char *parallel = getenv("FXMARK_PARALLEL_INIT");
	const char *receipt = getenv("FXMARK_CUTOFF_FD");

	bench->parallel_init = bench->ops.parallel_pre_work &&
		parallel && !strcmp(parallel, "1");
	if (receipt) {
		run_bench_cutoff(bench, atoi(receipt));
		return;
	}
	if (bench->parallel_init) {
		run_bench_parallel(bench);
		return;
	}

	for (i = 0; i < bench->ncpu; i++)
		children[i] = -1;

	/*
	 * Fork and initialize workers one at a time (serialized init).
	 * This avoids the fork storm that caused transient system()
	 * failures in mkdir_p, and allows individual init-failure
	 * reporting with backtraces.
	 */
	for (i = 1; i < bench->ncpu; ++i) {
		struct worker *w = &bench->workers[i];
		pid_t p;

		p = fork();
		if (p < 0) {
			w->ret = errno;
			fprintf(stderr,
				"# ERROR: fork failed for worker %d: %s\n",
				i, strerror(errno));
			continue;
		}

		if (!p) {
			/* child */
			arm_parent_death_signal_or_exit();
			worker_main(w);
			exit(0);
		}

		/* parent: record PID and wait for init to complete */
		children[i] = p;

		{
			int timeout_ms = 30000;
			int crashed = 0;

			while (timeout_ms > 0 && !w->ready) {
				int status;
				pid_t ret = waitpid(p, &status, WNOHANG);

				if (ret == p) {
					/* child terminated during init */
					if (WIFEXITED(status))
						fprintf(stderr,
							"# ERROR: worker %d "
							"exited with status %d "
							"during init\n",
							i, WEXITSTATUS(status));
					else if (WIFSIGNALED(status))
						fprintf(stderr,
							"# ERROR: worker %d "
							"killed by signal %d "
							"during init\n",
							i, WTERMSIG(status));
					w->ret = -ECHILD;
					w->clocks = 1;
					crashed = 1;
					break;
				} else if (ret < 0) {
					/* unexpected waitpid error */
					break;
				}
				/* child still alive, keep polling */
				usleep(10000); /* 10 ms */
				timeout_ms -= 10;
			}

			if (!crashed && !w->ready) {
				fprintf(stderr,
					"# ERROR: worker %d init timed out "
					"after 30s\n", i);
				kill(p, SIGKILL);
				waitpid(p, NULL, 0);
				w->ret = -ETIMEDOUT;
				w->clocks = 1;
				children[i] = -1; /* already reaped */
			}
		}

		/* Report init result */
		if (w->ret) {
			fprintf(stderr,
				"# ERROR: worker %d init failed: ret=%d (%s)\n",
				i, w->ret, strerror(abs(w->ret)));
		}
	}

	/* Run worker 0 in the parent process */
	worker_main(&bench->workers[0]);

	/* Wait for all workers to complete main_work (spin on clocks) */
	wait_workers(bench);

	/* Reap remaining child processes */
	for (i = 1; i < bench->ncpu; ++i) {
		if (children[i] > 0) {
			int status;
			pid_t ret;

			do {
				ret = waitpid(children[i], &status, 0);
			} while (ret < 0 && errno == EINTR);
		}
	}
}

/* Report after every worker has returned. These are the timestamps already
 * taken around main_work, so preparation/profiling/cleanup add no core time.
 * Keep the legacy average/rate row; the explicit spans qualify strict limits.
 */
static void report_core_window(struct bench *bench, FILE *out)
{
	uint64_t first = UINT64_MAX, last = 0, longest = 0;
	uint64_t fg_first = UINT64_MAX, fg_last = 0, fg_longest = 0;
	int i, foreground = 0;

	for (i = 0; i < bench->ncpu; i++) {
		struct worker *w = &bench->workers[i];

		if (!w->core_start_us || w->core_end_us < w->core_start_us ||
		    w->usecs != w->core_end_us - w->core_start_us) {
			fprintf(out, "# CORE_WINDOW_INVALID worker=%d\n", i);
			return;
		}
		if (w->core_start_us < first)
			first = w->core_start_us;
		if (w->core_end_us > last)
			last = w->core_end_us;
		if (w->usecs > longest)
			longest = w->usecs;
		if (!w->is_bg) {
			foreground++;
			if (w->core_start_us < fg_first)
				fg_first = w->core_start_us;
			if (w->core_end_us > fg_last)
				fg_last = w->core_end_us;
			if (w->usecs > fg_longest)
				fg_longest = w->usecs;
		}
	}
	if (!foreground || foreground != bench->ncpu - bench->nbg) {
		fprintf(out, "# CORE_WINDOW_INVALID foreground=%d\n", foreground);
		return;
	}
	for (i = 0; i < bench->ncpu; i++) {
		struct worker *w = &bench->workers[i];

		fprintf(out, "# CORE_WORKER index=%d cpu=%d bg=%d start_us=%llu "
			"end_us=%llu elapsed_us=%llu works=%.17g done=%d\n",
			i, w->id, !!w->is_bg,
			(unsigned long long)w->core_start_us,
			(unsigned long long)w->core_end_us,
			(unsigned long long)w->usecs, w->works, !!w->work_done);
	}
	fprintf(out, "# CORE_WINDOW version=1 clock=monotonic workers=%d "
		"foreground=%d requested_secs=%u span_us=%llu max_worker_us=%llu "
		"fg_span_us=%llu fg_max_worker_us=%llu\n",
		bench->ncpu, foreground, bench->duration,
		(unsigned long long)(last - first), (unsigned long long)longest,
		(unsigned long long)(fg_last - fg_first),
		(unsigned long long)fg_longest);
}

void report_bench(struct bench *bench, FILE *out)
{
	static char *empty_str = "";
        uint64_t total_usecs = 0;
        double   total_works = 0.0;
        double   avg_secs;
	char *profile_name, *profile_data;
        int i, n_fg_cpu, failed = 0;

        for (i = 0; i < bench->ncpu; ++i) {
                struct worker *w = &bench->workers[i];

                /* A worker that exhausted its own work is complete even when
                 * that ends the measured window early; only a worker that
                 * stopped without finishing and without an error is suspect. */
                if (!w->ret && !w->is_bg && bench->duration && !w->work_done &&
                    w->usecs < (uint64_t)bench->duration * 900000) {
                        w->ret = ETIMEDOUT;
                        fprintf(out, "# INVALID worker=%d usecs=%llu requested_secs=%u\n",
                                i, (unsigned long long)w->usecs, bench->duration);
                }
                if (!w->ret)
                        continue;
                fprintf(out, "# ERROR worker=%d cpu=%d ret=%d (%s)\n",
                        i, w->id, w->ret, strerror(w->ret));
                failed = 1;
        }
        if (failed)
                return;

	report_core_window(bench, out);

        /* if report_bench is overloaded */ 
        if (bench->ops.report_bench) {
                bench->ops.report_bench(bench, out);
                return;
        }

        /* default report_bench impl. */
        for (i = 0; i < bench->ncpu; ++i) {
                struct worker *w = &bench->workers[i];
		if (w->is_bg) continue;
                total_usecs += w->usecs;
                total_works += w->works;
        }
	n_fg_cpu = bench->ncpu - bench->nbg;
        avg_secs = (double)total_usecs/(double)n_fg_cpu/1000000.0;

	/* get profiling result */ 
	profile_name = profile_data = empty_str;
	if (bench->profile_stat_file[0]) {
		FILE *fp = fopen(bench->profile_stat_file, "r");
		size_t len;
		
		if (fp) {
			profile_name = profile_data = NULL;
			getline(&profile_name, &len, fp);
			getline(&profile_data, &len, fp);
			fclose(fp);
		}
	}

        fprintf(out, "# ncpu secs works works/sec %s\n", profile_name);
        fprintf(out, "%d %f %f %f %s\n", 
                n_fg_cpu, avg_secs, total_works, total_works/avg_secs, profile_data);

	if (profile_name != empty_str)
		free(profile_name);
	if (profile_data != empty_str)
		free(profile_data);
}

int bench_error(struct bench *bench)
{
        int i;

        for (i = 0; i < bench->ncpu; ++i) {
                struct worker *w = &bench->workers[i];

                if (w->ret)
                        return w->ret;
        }
        return 0;
}

#pragma GCC diagnostic pop
