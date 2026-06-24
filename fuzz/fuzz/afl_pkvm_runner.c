// SPDX-License-Identifier: GPL-2.0
#define _GNU_SOURCE
#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern unsigned char *__afl_area_ptr __attribute__((weak));
extern unsigned int __afl_map_size __attribute__((weak));

static uint64_t fnv1a(const char *s)
{
	uint64_t h = 1469598103934665603ULL;

	while (*s) {
		h ^= (unsigned char)*s++;
		h *= 1099511628211ULL;
	}

	return h;
}

static void bump_cov(uint64_t h)
{
	unsigned int map_size = 65536;
	unsigned char *map = NULL;
	unsigned int idx;

	if (&__afl_area_ptr && __afl_area_ptr)
		map = __afl_area_ptr;
	if (&__afl_map_size && __afl_map_size)
		map_size = __afl_map_size;
	if (!map || !map_size)
		return;

	idx = (unsigned int)(h % map_size);
	if (!map[idx])
		map[idx] = 1;
	else
		map[idx]++;
}

static void shell_quote(FILE *f, const char *s)
{
	fputc('\'', f);
	for (; *s; s++) {
		if (*s == '\'')
			fputs("'\\''", f);
		else
			fputc(*s, f);
	}
	fputc('\'', f);
}

static int mkdir_p(const char *path)
{
	char *tmp = strdup(path);
	char *p;

	if (!tmp)
		return -1;

	for (p = tmp + 1; *p; p++) {
		if (*p == '/') {
			*p = '\0';
			if (mkdir(tmp, 0755) && errno != EEXIST) {
				free(tmp);
				return -1;
			}
			*p = '/';
		}
	}

	if (mkdir(tmp, 0755) && errno != EEXIST) {
		free(tmp);
		return -1;
	}
	free(tmp);
	return 0;
}

static int read_first_line(const char *path, char *buf, size_t size)
{
	FILE *f = fopen(path, "r");
	size_t len;

	if (!f)
		return -1;
	if (!fgets(buf, size, f)) {
		fclose(f);
		return -1;
	}
	fclose(f);

	len = strlen(buf);
	while (len && isspace((unsigned char)buf[len - 1]))
		buf[--len] = '\0';
	return 0;
}

static void feed_bitmap_coverage(const char *path)
{
	FILE *f = fopen(path, "rb");
	unsigned char buf[4096];
	unsigned int map_size = 65536;
	unsigned char *map = NULL;
	size_t off = 0;
	size_t n;

	if (!f)
		return;

	if (&__afl_area_ptr && __afl_area_ptr)
		map = __afl_area_ptr;
	if (&__afl_map_size && __afl_map_size)
		map_size = __afl_map_size;
	if (!map || !map_size) {
		fclose(f);
		return;
	}

	while ((n = fread(buf, 1, sizeof(buf), f)) > 0) {
		size_t i;

		for (i = 0; i < n; i++, off++) {
			unsigned int idx = (unsigned int)(off % map_size);
			map[idx] |= buf[i];
		}
	}

	fclose(f);
}

static int status_to_exit(const char *status)
{
	if (!strcmp(status, "ok"))
		return 0;

	if (!strcmp(status, "guest_timeout") ||
	    !strcmp(status, "guest_hang") ||
	    !strcmp(status, "host_timeout") ||
	    !strcmp(status, "host_unreachable")) {
		if (getenv("PKVM_AFL_HANGS_AS_TIMEOUT"))
			sleep(3600);
		return 124;
	}

	return 86;
}

int main(int argc, char **argv)
{
	const char *root;
	const char *input;
	char *out_dir = NULL;
	char *cmd = NULL;
	char *status_path = NULL;
	char *coverage_path = NULL;
	char status[256] = "infrastructure_error";
	FILE *cmdf;
	size_t cmd_size = 16384;
	int rc;

	if (argc != 2) {
		fprintf(stderr, "usage: %s <afl-case-path>\n", argv[0]);
		return 2;
	}

	root = getenv("PKVM_AFL_ROOT");
	if (!root)
		root = ".";
	input = argv[1];

	if (asprintf(&out_dir, "%s/fuzz/afl/work/%ld", root, (long)getpid()) < 0)
		return 2;
	if (mkdir_p(out_dir)) {
		perror("mkdir_p");
		return 2;
	}

	cmd = calloc(1, cmd_size);
	if (!cmd)
		return 2;
	cmdf = fmemopen(cmd, cmd_size, "w");
	if (!cmdf) {
		perror("fmemopen");
		return 2;
	}
	fputs("sh ", cmdf);
	shell_quote(cmdf, root);
	fputs("/fuzz/afl_run_one.sh ", cmdf);
	shell_quote(cmdf, input);
	fputc(' ', cmdf);
	shell_quote(cmdf, out_dir);
	fclose(cmdf);

	rc = system(cmd);
	if (rc == -1) {
		perror("system");
		return 86;
	}
	if (WIFSIGNALED(rc))
		return 128 + WTERMSIG(rc);

	if (asprintf(&status_path, "%s/status", out_dir) < 0)
		return 2;
	if (asprintf(&coverage_path, "%s/coverage_bitmap", out_dir) < 0)
		return 2;

	read_first_line(status_path, status, sizeof(status));
	feed_bitmap_coverage(coverage_path);
	bump_cov(fnv1a(status));

	return status_to_exit(status);
}
