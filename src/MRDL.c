// SPDX-License-Identifier: MIT
/**
 * Nanobenchmark: Read operation
 *   RD. PROCESS = {read entries of its private directory}
 */	      
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <dirent.h>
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
	if (worker->private[1]) {
		sprintf(test_file, "%s/%d/n_inode_alloc-%" PRIu64 ".dat",
			fx_opt->root, worker->id, file_id);
		return;
	}
	sprintf(test_file, "%s/%d/n_dir_rd-%d-%" PRIu64 ".dat",
		fx_opt->root, worker->id, worker->id, file_id);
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
	uint64_t limit;

	rc = fxmark_file_limit(&limit);
	if (rc)
		return rc;
	int reuse = fxmark_dataset_mode("private-files-v1");
	if (reuse < 0 || (reuse && !limit)) return EINVAL;
	worker->private[1] = reuse;
	if (reuse) {
		for (; worker->private[0] < limit; ++worker->private[0]) {
			set_test_file(worker, worker->private[0], path);
			rc = fxmark_dataset_file(path);
			if (rc) return rc;
		}
		return 0;
	}
	stop_pre_work = 0;
	/* A fixed input is independent of worker speed and duration. */
	if (signal(SIGALRM, sighandler) == SIG_ERR) {
		rc = errno;
		goto err_out;
	}
	if (!limit)
		alarm(bench->duration);

	/* create private directory */
	set_test_root(worker, path);
	rc = mkdir_p(path);
	if (rc) goto err_out;

	/* create files at the private directory */
	for (; !stop_pre_work && (!limit || worker->private[0] < limit);
	     ++worker->private[0]) {
		set_test_file(worker, worker->private[0], path);
		if ((fd = open(path, O_CREAT | O_RDWR, S_IRWXU)) == -1) {
			if (errno == ENOSPC) {
				fprintf(stderr, "# CAPACITY_STOP phase=init bench=MRDL worker=%d prepared=%llu target=%llu errno=28\n",
					worker->id, (unsigned long long)worker->private[0],
					(unsigned long long)limit);
				goto out;
			}
			goto err_out;
		}
		close(fd);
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
	char dir_path[PATH_MAX];
	DIR *dir;
	struct dirent *entry;
	uint64_t iter = 0;
	int rc = 0;

	set_test_root(worker, dir_path);
	while (worker_can_submit(worker)) {
		dir = opendir(dir_path);
		if (!dir) {
			rc = errno;
			break;
		}
		while (worker_can_submit(worker)) {
			errno = 0;
			entry = readdir(dir);
			if (!entry) {
				rc = errno;
				break;
			}
			++iter;
			worker_completed(worker);
		}
		if (bench->cutoff && !worker_can_submit(worker))
			break;
		if (closedir(dir) && !rc)
			rc = errno;
		if (rc)
			break;
	}
	bench->stop = 1;
	worker->works = (double)iter;
	return rc;
}

struct bench_operations n_dir_rd_ops = {
	.parallel_pre_work = 1,
	.pre_work  = pre_work, 
	.main_work = main_work,
};
