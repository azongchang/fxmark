// SPDX-License-Identifier: MIT
/**
 * Microbenchmark
 *   FC. PROCESS = {create/delete files in 4KB at /test}
 *       - TEST: inode alloc/dealloc, block alloc/dealloc, 
 *	        dentry insert/delete, block map insert/delete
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

static int pre_work(struct worker *worker)
{
	struct fx_opt *fx_opt = fx_opt_worker(worker);
	uint64_t total, limit;
	int ret = fxmark_create_share(worker, &total, &limit);

	if (ret)
		return ret;
	worker->private[0] = limit;
	worker->private[1] = !!total;
	if (total)
		printf("# CREATE_TARGET bench=MWCM worker=%td cpu=%d total=%" PRIu64
		       " target=%" PRIu64 "\n", worker - worker->bench->workers,
		       worker->id, total, limit);
	return mkdir_p(fx_opt->root);
}

static int main_work(struct worker *worker)
{
	static char page[PAGE_SIZE];
	struct bench *bench = worker->bench;
	struct fx_opt *fx_opt = fx_opt_bench(bench);
	uint64_t iter;
	uint64_t limit = worker->private[0];
	int bounded = worker->private[1];
	int rc = 0;

	for (iter = 0; worker_can_submit(worker) && (!bounded || iter < limit); ++iter) {
		char file[PATH_MAX];
		int fd;
		/* create and close */
		snprintf(file, PATH_MAX, "%s/m_file_cr-%d-%" PRIu64 ".dat", 
			 fx_opt->root, worker->id, iter);
		if ((fd = open(file, O_CREAT | O_RDWR, S_IRWXU)) == -1)
			goto err_out;
		if (close(fd) && bench->cutoff)
			goto err_out;
		worker_completed(worker);
	}
out:
	if (!rc && bounded && iter == limit)
		worker->work_done = 1;
	worker->works = (double)iter;
	return rc;
err_out:
	bench->stop = 1;
	rc = errno;
	goto out;
}

struct bench_operations u_file_cr_ops = {
	.pre_work  = pre_work, 
	.main_work = main_work,
};
