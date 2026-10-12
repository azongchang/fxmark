/* SPDX-License-Identifier: MIT */
#ifndef __UTIL_H__
#define __UTIL_H__

#include <stdint.h>

int mkdir_p(const char *path);
/* Zero retains historical timed input. Invalid limits fail before work. */
int fxmark_file_limit(uint64_t *limit);
/* Balanced disjoint quotas; a zero share is a finite empty assignment. */
int fxmark_file_share(uint64_t total, int workers, int id, uint64_t *share);
struct worker;
/* Preserve the syscall errno; statvfs is context, not proof of which native
 * allocator (blocks, inodes, directory index or quota) exhausted capacity.
 */
void fxmark_resource_failure(struct worker *worker, const char *phase,
			     const char *operation, int error,
			     uint64_t prepared, uint64_t target);

inline static unsigned int pseudo_random(unsigned int x_n)
{
	/* 
	 * NOTE: linear congruential generator 
	 *   http://en.wikipedia.org/wiki/Linear_congruential_generator 
	 */
	return 1103515245 * x_n + 12345;
}

#endif /* __UTIL_H__ */
