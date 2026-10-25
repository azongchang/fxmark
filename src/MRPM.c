// SPDX-License-Identifier: MIT
/**
 * Nanobenchmark: Path resolution
 *   PR. PROCESS = {fstat in pre-constructed path}
 *       - TEST: concurrent access of dentry & inode cache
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

#define PATH_DEPTH 5

static void set_digits(unsigned int len, 
		       unsigned int *digits, const unsigned int *mods, 
		       char sep, char *buf)
{
	unsigned int i; 
	for (i = 0; i < len; ++i)
		buf += sprintf(buf, "%c%d", sep, digits[i] % mods[i]);
}

static void set_test_path(struct worker *worker, 
			  unsigned int len,
			  unsigned int *digits, const unsigned int *mods,
			  char *path)
{
	struct fx_opt *fx_opt = fx_opt_worker(worker);
	path += sprintf(path, "%s", fx_opt->root);
	set_digits(len, digits, mods, '/', path);
}

static void randomize_digits(unsigned int len, unsigned int *digits)
{
	int i;

	digits[0] = pseudo_random(digits[0]);
	for (i = 1; i < len; ++i) {
		digits[i] = pseudo_random(digits[i-1]);
	}
}

static int pre_work(struct worker *worker)
{
	unsigned int fanout = fxmark_path_fanout();
	unsigned int mods[PATH_DEPTH] = {fanout, fanout, fanout, fanout, fanout};
	char path[PATH_MAX];
	unsigned int i, j, k, l, m; 
	int rc = 0;
	int reuse = fxmark_dataset_mode("path-tree-v1");
	unsigned int index = worker - worker->bench->workers;
	unsigned int stride = worker->bench->parallel_init ? worker->bench->ncpu : 1;

	if (!fanout || reuse < 0)
		return EINVAL;
	if (index == 0)
		printf("# PATH_SHAPE bench=MRPM depth=5 branches=%u files=%u\n",
		       fanout, fanout * fanout * fanout * fanout * fanout);

	/* a leader takes over all pre_work() */
	if (!worker->bench->parallel_init && index != 0)
		return 0;

	/* create test files */
	for (i = 0; i < fanout; ++i) {
		for (j = 0; j < fanout; ++j) {
			if (worker->bench->parallel_init &&
			    (i * fanout + j) % stride != index)
				continue;
			for (k = 0; k < fanout; ++k) {
				for (l = 0; l < fanout; ++l) {
					unsigned int test_dir[] = {i, j, k, l};
					set_test_path(worker, 4, test_dir, mods, path);
					rc = reuse ? 0 : mkdir_p(path);
					if (rc) goto err_out;

					for (m = 0; m < fanout; ++m) {
						unsigned int test_file[] = {i, j, k, l, m};
						int fd;
						set_test_path(worker, 5, test_file, mods, path);
						if (reuse) {
							rc = fxmark_dataset_file(path);
							if (rc) return rc;
							continue;
						}
						if ((fd = open(path, 
							       O_CREAT | O_RDWR, 
							       S_IRWXU)) == -1)
							goto err_out;
						close(fd);
					}
				}
			}
		}
	}
out:
	return rc;
err_out:
	rc = errno;
	goto out;
}

static int main_work(struct worker *worker)
{
	unsigned int fanout = fxmark_path_fanout();
	unsigned int mods[PATH_DEPTH] = {fanout, fanout, fanout, fanout, fanout};
	struct bench *bench = worker->bench;
	char path[PATH_MAX];
	unsigned int digits[PATH_DEPTH] = {worker->id, };
	struct stat sb;
	int rc = 0;
	uint64_t iter = 0;

	if (!fanout)
		return EINVAL;

	for (iter = 0; !bench->stop; ++iter) {
		randomize_digits(PATH_DEPTH, digits);
		set_test_path(worker, PATH_DEPTH, digits, mods, path);

		if (stat(path, &sb) == -1)
			goto err_out;
	}
out:
	worker->works = (double)iter;
	return rc;
err_out:
	bench->stop = 1;
	rc = errno;
	goto out;
}

struct bench_operations n_path_rsl_ops = {
	.parallel_pre_work = 1,
	.pre_work  = pre_work, 
	.main_work = main_work,
};
