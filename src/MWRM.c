// SPDX-License-Identifier: MIT
#pragma GCC diagnostic ignored "-Wcomment"
/**
 * Nanobenchmark: ADD
 *   DI. PROCESS = {move files from /test/$PROCESS/* to /test}
 *       - TEST: dir. insert
 */	      
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#define __STDC_FORMAT_MACROS
#include <inttypes.h>
#include "fxmark.h"
#include "util.h"

static int stop_pre_work;

static void set_test_root(struct worker *worker, char *test_root)
{
	struct fx_opt *fx_opt = fx_opt_worker(worker);
	sprintf(test_root, "%s/%d", fx_opt->root, worker->id);
}

static void set_test_file(struct worker *worker, 
			  uint64_t file_id, char *test_file)
{
	struct fx_opt *fx_opt = fx_opt_worker(worker);
	sprintf(test_file, "%s/%d/n_dir_ins-%d-%" PRIu64 ".dat",
		fx_opt->root, worker->id, worker->id, file_id);
}

static void set_renamed_test_file(struct worker *worker, 
				  uint64_t file_id, char *test_file)
{
	struct fx_opt *fx_opt = fx_opt_worker(worker);
	sprintf(test_file, "%s/n_dir_ins-%d-%" PRIu64 ".dat",
		fx_opt->root, worker->id, file_id);
}

static void sighandler(int x)
{
	stop_pre_work = 1;
}

static int pre_work(struct worker *worker)
{
	struct bench *bench = worker->bench;
	char path[PATH_MAX];
	int fd, rc = 0;
	uint64_t total, limit = 0, rm_cnt, i;

	rc = fxmark_file_limit(&total);
	if (rc)
		return rc;
	if (total) {
		rc = fxmark_file_share(total, bench->ncpu, worker->id, &limit);
		if (rc)
			return rc;
		rc = fxmark_file_share(total / 20 + 1, bench->ncpu,
				       worker->id, &rm_cnt);
		if (rc)
			return rc;
		fprintf(stderr, "# INIT_TARGET bench=MWRM worker=%d total=%llu create_target=%llu remove_target=%llu kept_target=%llu\n",
			worker->id, (unsigned long long)total,
			(unsigned long long)limit, (unsigned long long)rm_cnt,
			(unsigned long long)(limit - rm_cnt));
	}
	stop_pre_work = 0;
	/* Fixed total input, independent of worker count, speed and duration. */
	if (signal(SIGALRM, sighandler) == SIG_ERR) {
		rc = errno;
		goto err_out;
	}
	if (!total)
		alarm(bench->duration);

	/* create private directory */
	set_test_root(worker, path);
	rc = mkdir_p(path);
	if (rc) goto err_out;

	/* create files at the private directory */
	for (; !stop_pre_work && (!total || worker->private[0] < limit);
	     ++worker->private[0]) {
		set_test_file(worker, worker->private[0], path);
		if ((fd = open(path, O_CREAT | O_RDWR, S_IRWXU)) == -1) {
			if (errno == ENOSPC) {
				fprintf(stderr, "# CAPACITY_STOP phase=init bench=MWRM worker=%d prepared=%llu target=%llu errno=28\n",
					worker->id, (unsigned long long)worker->private[0],
					(unsigned long long)limit);
				goto end_create;
			}
			goto err_out;
		}
		close(fd);
	}
end_create:

	/* Reserve 5%+1 globally; rounding must not grow with worker count.
	 * Only the explicit zero/timed mode retains a per-worker reserve.
	 */
	if (!total)
		rm_cnt = worker->private[0] / 20 + 1;
	for (i = 0; worker->private[0] > 0 && i < rm_cnt; ++i) {
		--worker->private[0];
		set_test_file(worker, worker->private[0], path);
		rc = unlink(path);
		if (rc) goto err_out;
	}
out:
	alarm(0);
	return rc; 
err_out:
	rc = errno;
	goto out;
}

static int main_work(struct worker *worker)
{
	struct bench *bench = worker->bench;
	char old_path[PATH_MAX], new_path[PATH_MAX];
	uint64_t iter;
	int rc = 0;

	for (iter = 0; iter < worker->private[0] && !bench->stop; ++iter) {
		set_test_file(worker, iter, old_path);
		set_renamed_test_file(worker, iter, new_path);
		rc = rename(old_path, new_path);
		if (rc) goto err_out;
	}
out:
	if (!rc && iter == worker->private[0])
		worker->work_done = 1;
	worker->works = (double)iter;
	return rc;
err_out:
	rc = errno;
	goto out;
}

struct bench_operations n_dir_ins_ops = {
	.parallel_pre_work = 1,
	.pre_work  = pre_work, 
	.main_work = main_work,
};
