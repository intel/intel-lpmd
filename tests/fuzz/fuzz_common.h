/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef LPMD_FUZZ_COMMON_H
#define LPMD_FUZZ_COMMON_H

#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

/*
 * Write one input to a file of its own: the parsers only read files.
 * The directory is $LPMD_FUZZ_DIR, or the current one.
 */
static inline const char *fuzz_write(const char *name, const unsigned char *d,
				     size_t n)
{
	static char path[4096];
	const char *dir = getenv("LPMD_FUZZ_DIR");
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s.%d", dir ? dir : ".", name,
		 (int)getpid());
	f = fopen(path, "w");
	if (!f)
		abort();
	if (n && fwrite(d, 1, n, f) != n)
		abort();
	if (fclose(f))
		abort();
	return path;
}

#endif
