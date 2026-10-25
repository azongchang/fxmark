// SPDX-License-Identifier: MIT
/**
 * Nanobenchmark: ADD
 *   IA. PROCESS = {create empty files at /test/$PROCESS}
 *      - TEST: inode alloc
 */	      
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>
#include <errno.h>
#define __STDC_FORMAT_MACROS
#include <inttypes.h>
#include "fxmark.h"
#include "util.h"

static void set_test_root(struct worker *worker, char *test_root)
{
	struct fx_opt *fx_opt = fx_opt_worker(worker);
	sprintf(test_root, "%s/%d", fx_opt->root, worker->id);
}

static int pre_work(struct worker *worker)
{
	char test_root[PATH_MAX];
	set_test_root(worker, test_root);
	return mkdir_p(test_root);
}

static int main_work(struct worker *worker)
{
	char test_root[PATH_MAX];
	struct bench *bench = worker->bench;
	uint64_t iter;
	int rc = 0;
	uint64_t limit;
	int reuse = fxmark_dataset_mode("private-files-v1");
	if (reuse < 0) return -reuse;

	rc = fxmark_file_limit(&limit);
	if (rc)
		return rc;

	set_test_root(worker, test_root);
	for (iter = 0; !bench->stop && (!limit || iter < limit); ++iter) {
		char file[PATH_MAX];
		int fd;
		/* create and close */
		snprintf(file, PATH_MAX, "%s/n_inode_alloc-%" PRIu64 ".dat", 
			 test_root, iter);
		if ((fd = open(file, O_CREAT | O_RDWR | (reuse ? O_EXCL : 0), S_IRWXU)) == -1) {
			if (errno == ENOSPC) {
				fprintf(stderr, "# CAPACITY_STOP phase=work bench=MWCL worker=%d created=%llu target=%llu errno=28\n",
					worker->id, (unsigned long long)iter,
					(unsigned long long)limit);
				worker->work_done = 1;
				goto out;
			}
			goto err_out;
		}
		close(fd);
	}
out:
	if (!rc && limit && iter == limit)
		worker->work_done = 1;
	worker->works = (double)iter;
	return rc;
err_out:
	bench->stop = 1;
	rc = errno;
	goto out;
}

struct bench_operations n_inode_alloc_ops = {
	.pre_work  = pre_work, 
	.main_work = main_work,
};
