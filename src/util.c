// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include "util.h"
#include <linux/limits.h>
#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <inttypes.h>
#include "fxmark.h"

int mkdir_p(const char *path)
{
	char buf[PATH_MAX];
	char *p;
	struct stat st;

	if (!path || !*path)
		return errno = EINVAL;
	if (strlen(path) >= sizeof(buf))
		return errno = ENAMETOOLONG;
	strcpy(buf, path);
	for (p = buf + 1; ; p++) {
		if (*p == '/' || !*p) {
			char saved = *p;
			*p = 0;
			/*
			 * An existing directory is already the result we want; do
			 * not re-create it. Besides avoiding a pointless syscall
			 * this lets callers use a tree that was prepared by
			 * another component (a mount mode that rejects mkdir).
			 */
			if (stat(buf, &st) || !S_ISDIR(st.st_mode)) {
				if (mkdir(buf, 0777) &&
				    (errno != EEXIST || stat(buf, &st) ||
				     !S_ISDIR(st.st_mode)))
					return errno = (errno == EEXIST ? ENOTDIR : errno);
			}
			*p = saved;
			if (!saved)
				break;
		}
	}
	return 0;
}

/* Shared bound for private-directory creation/preparation, not a rate cap. */
void fxmark_resource_failure(struct worker *worker, const char *phase,
			     const char *operation, int error,
			     uint64_t prepared, uint64_t target)
{
	struct statvfs space = {0};
	const char *kind;
	int saved_errno = errno, stat_error;

	switch (error) {
	case ENOSPC: kind = "filesystem_capacity"; break;
	case EDQUOT: kind = "quota"; break;
	case ENOMEM: kind = "memory_allocation"; break;
	default: return;
	}
	stat_error = statvfs(fx_opt_worker(worker)->root, &space) ? errno : 0;
	fprintf(stderr, "# RESOURCE_FAILURE phase=%s operation=%s worker=%d "
		"errno=%d kind=%s prepared=%" PRIu64 " target=%" PRIu64
		" statvfs_errno=%d blocks=%ju bfree=%ju bavail=%ju "
		"files=%ju ffree=%ju favail=%ju frsize=%ju\n",
		phase, operation, worker->id, error, kind, prepared, target,
		stat_error, (uintmax_t)space.f_blocks, (uintmax_t)space.f_bfree,
		(uintmax_t)space.f_bavail, (uintmax_t)space.f_files,
		(uintmax_t)space.f_ffree, (uintmax_t)space.f_favail,
		(uintmax_t)space.f_frsize);
	errno = saved_errno;
}

static int env_file_limit(const char *name, uint64_t *limit)
{
	const char *value = getenv(name);
	char *end;
	unsigned long long count;

	*limit = 0;
	if (!value || !*value)
		return 0;
	if (*value < '0' || *value > '9')
		return EINVAL;
	errno = 0;
	count = strtoull(value, &end, 10);
	if (errno || *end)
		return EINVAL;
	*limit = count;
	return 0;
}

int fxmark_file_limit(uint64_t *limit)
{
	return env_file_limit("FXMARK_FILE_LIMIT", limit);
}

int fxmark_create_share(struct worker *worker, uint64_t *total,
			uint64_t *share)
{
	int ret = env_file_limit("FXMARK_CREATE_TOTAL", total);

	*share = 0;
	if (ret || !*total)
		return ret;
	if (worker->bench->nbg || getenv("FXMARK_DATASET_PROTOCOL"))
		return EINVAL;
	/* worker->id is a CPU number, which need not be a dense ordinal. */
	return fxmark_file_share(*total, worker->bench->ncpu,
				worker - worker->bench->workers, share);
}

int fxmark_file_share(uint64_t total, int workers, int id, uint64_t *share)
{
	if (workers <= 0 || id < 0 || id >= workers)
		return EINVAL;
	*share = total / workers + ((uint64_t)id < total % workers);
	return 0;
}

unsigned int fxmark_path_fanout(void)
{
	const char *value = getenv("FXMARK_PATH_BRANCHES");

	if (!value)
		return 8;
	if (value[0] < '2' || value[0] > '8' || value[1])
		return 0;
	return value[0] - '0';
}

/* The runner verifies the complete name/inode set between phases. Each real
 * pre_work still checks its partition; a reuse request never creates inputs. */
int fxmark_dataset_mode(const char *protocol)
{
    const char *value = getenv("FXMARK_DATASET_PROTOCOL");
    if (!value)
        return 0;
    return !strcmp(value, protocol) ? 1 : -EINVAL;
}

int fxmark_dataset_file(const char *path)
{
    struct stat st;
    if (lstat(path, &st))
        return errno;
    return S_ISREG(st.st_mode) && st.st_size == 0 && st.st_nlink == 1 ? 0 : EINVAL;
}
