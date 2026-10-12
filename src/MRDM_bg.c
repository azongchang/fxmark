// SPDX-License-Identifier: MIT
/**
 * Nanobenchmark: Read shared-directory operation with a background inhibitor
 *   RD. PROCESS = {read entries of the shared directory}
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
	sprintf(test_root, "%s", fx_opt->root);
}

static void set_test_file(struct worker *worker, 
			  uint64_t file_id, char *test_file)
{
	struct fx_opt *fx_opt = fx_opt_worker(worker);
	sprintf(test_file, "%s/n_shdir_rd_bg-%d-%" PRIu64 ".dat",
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
	uint64_t limit = 0;

	/* do nothing if it is a background worker. */
	if (worker->is_bg) goto out;

	rc = fxmark_file_limit(&limit);
	if (rc)
		return rc;
	stop_pre_work = 0;
	/* Fixed input must not depend on preparation speed or duration. */
	if (signal(SIGALRM, sighandler) == SIG_ERR) {
		rc = errno;
		goto err_out;
	}
	if (!limit)
		alarm(bench->duration);

	/* All foreground workers populate the same directory with unique names. */
	set_test_root(worker, path);
	rc = mkdir_p(path);
	if (rc) goto err_out;

	/* Create this worker's files in the shared directory. */
	for (; !stop_pre_work && (!limit || worker->private[0] < limit);
	     ++worker->private[0]) {
		set_test_file(worker, worker->private[0], path);
		if ((fd = open(path, O_CREAT | O_RDWR, S_IRWXU)) == -1) {
			fxmark_resource_failure(worker, "init", "create_file", errno,
						worker->private[0], limit);
			if (errno == ENOSPC) {
				fprintf(stderr, "# CAPACITY_STOP phase=init bench=MRDM_bg worker=%d prepared=%llu target=%llu errno=28\n",
					worker->id, (unsigned long long)worker->private[0],
					(unsigned long long)limit);
				goto out;
			}
			goto err_out;
		}
		if (close(fd))
			goto err_out;
		if ((worker->private[0] + 1) % 4096 == 0)
			fprintf(stderr, "# PREP_PROGRESS bench=MRDM_bg worker=%d prepared=%llu target=%llu\n",
				worker->id, (unsigned long long)(worker->private[0] + 1),
				(unsigned long long)limit);
	}
out:
	alarm(0);
	if (!worker->is_bg)
		fprintf(stderr, "# MRDM_BG_PREP worker=%d prepared=%llu target=%llu\n",
			worker->id, (unsigned long long)worker->private[0],
			(unsigned long long)limit);
	return rc; 
err_out:
	rc = errno;
	goto out;
}

static int fg_work(struct worker *worker)
{
	struct bench *bench = worker->bench;
	char dir_path[PATH_MAX];
	DIR *dir;
	struct dirent *entry;
	uint64_t iter = 0;
	int rc = 0;

	set_test_root(worker, dir_path);
	while (!bench->stop) {
		dir = opendir(dir_path);
		if (!dir) {
			rc = errno;
			break;
		}
		while (!bench->stop) {
			errno = 0;
			entry = readdir(dir);
			if (!entry) {
				rc = errno;
				break;
			}
			++iter;
		}
		/* The measurement alarm is an expected stop, not an I/O failure. */
		if (rc == EINTR && bench->stop)
			rc = 0;
		if (closedir(dir) && !rc)
			rc = errno;
		if (rc)
			break;
	}
	bench->stop = 1;
	worker->works = (double)iter;
	return rc;
}

static int bg_work(struct worker *worker)
{
	struct bench *bench = worker->bench;
	char path[PATH_MAX];
	unsigned int file_ids[bench->ncpu];
	uint64_t iter = 0;
	int fd, rc = 0, i;

	for (i = 0; i < bench->ncpu; ++i) {
		file_ids[i] = (unsigned int)i + 1;
		if (!bench->workers[i].is_bg && !bench->workers[i].private[0]) {
			rc = ENODATA;
			goto out;
		}
	}

	while (!bench->stop) {
		/* delete a randomly selected file in each worker's shared-directory namespace */
		for (i = 0; i < bench->ncpu && !bench->stop; ++i) {
			struct worker *w = &bench->workers[i];
			if (w->is_bg) continue;

			file_ids[i] = pseudo_random(file_ids[i]);
			set_test_file(w, file_ids[i] % w->private[0], path);
			rc = unlink(path);
			if (rc) goto err_out;
			++iter;
		}

		/* create the deleted file of each worker */
		for (i = 0; i < bench->ncpu && !bench->stop; ++i) {
			struct worker *w = &bench->workers[i];
			if (w->is_bg) continue;
			
			set_test_file(w, file_ids[i] % w->private[0], path);
			if ((fd = open(path, O_CREAT | O_RDWR, S_IRWXU)) == -1) {
				goto err_out;
			}
			if (close(fd))
				goto err_out;
			++iter;
		}
	}
out:
	bench->stop = 1;
	worker->works = (double)iter;
	return rc;
err_out:
	rc = errno;
	if (rc == EINTR && bench->stop)
		rc = 0;
	goto out;
}

static int main_work(struct worker *worker)
{
	if (worker->is_bg)
		return bg_work(worker);
	return fg_work(worker);
}

struct bench_operations n_shdir_rd_bg_ops = {
	.parallel_pre_work = 1,
	.pre_work  = pre_work, 
	.main_work = main_work,
};
