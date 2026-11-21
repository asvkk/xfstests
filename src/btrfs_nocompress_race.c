// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Karthick Kumaran
 *
 * Race FS_IOC_FSSETXATTR against compressed writeback that marks the inode
 * NOCOMPRESS, and check that neither update of the inode flags is lost.
 *
 * usage: btrfs_nocompress_race <dir> [iterations] [file_kb]
 * exit: 0 no lost update, 1 lost update detected, 2 setup error
 */
#include <errno.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/*
 * Random data alone is rejected by btrfs_compress_heuristic() and never
 * reaches mark_incompressible.  The heuristic samples 16 bytes every 256
 * bytes of each 128K chunk and says "compress" if the second half of the
 * sample equals the first half.  So copy each sampled 16-byte block of the
 * first 64K into the matching position of the second 64K: the heuristic
 * passes, but zstd can save only ~3K per 128K (less than one 4K block),
 * so compress_file_range() takes the mark_incompressible path.
 */
#define CHUNK (128 * 1024)
static void make_heuristic_bait(char *buf, size_t size)
{
	for (size_t c = 0; c + CHUNK <= size; c += CHUNK)
		for (size_t off = 0; off < CHUNK / 2; off += 256)
			memcpy(buf + c + CHUNK / 2 + off, buf + c + off, 16);
}

static atomic_int stop;
static int cur_fd;
static int last_nodump;		/* last NODUMP value successfully set */
static unsigned long toggles;

static void *attr_thread(void *arg)
{
	(void)arg;
	while (!atomic_load(&stop)) {
		struct fsxattr fa;

		if (ioctl(cur_fd, FS_IOC_FSGETXATTR, &fa)) {
			perror("FSGETXATTR");
			exit(2);
		}
		fa.fsx_xflags ^= FS_XFLAG_NODUMP;
		if (ioctl(cur_fd, FS_IOC_FSSETXATTR, &fa)) {
			perror("FSSETXATTR");
			exit(2);
		}
		last_nodump = !!(fa.fsx_xflags & FS_XFLAG_NODUMP);
		toggles++;
	}
	return NULL;
}

int main(int argc, char **argv)
{
	if (argc < 2) {
		fprintf(stderr, "usage: %s <dir> [iterations] [file_kb]\n", argv[0]);
		return 2;
	}
	const char *dir = argv[1];
	int iters = argc > 2 ? atoi(argv[2]) : 1000;
	size_t size = (argc > 3 ? atoi(argv[3]) : 256) * 1024UL;
	char *buf = malloc(size), path[4096];
	int lost_nocomp = 0, lost_user = 0;

	int ur = open("/dev/urandom", O_RDONLY);

	if (ur < 0 || read(ur, buf, size) != (ssize_t)size) {
		perror("urandom");
		return 2;
	}
	close(ur);
	make_heuristic_bait(buf, size);

	for (int i = 0; i < iters; i++) {
		pthread_t t;
		unsigned int flags;

		snprintf(path, sizeof(path), "%s/f%06d", dir, i);
		cur_fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);
		if (cur_fd < 0) {
			perror(path);
			return 2;
		}
		/* different data per file (not a sampled byte) */
		memcpy(buf + 32, &i, sizeof(i));
		if (pwrite(cur_fd, buf, size, 0) != (ssize_t)size) {
			perror("pwrite");
			return 2;
		}

		last_nodump = 0;
		atomic_store(&stop, 0);
		pthread_create(&t, NULL, attr_thread, NULL);
		/* compress + mark NOCOMPRESS */
		if (fsync(cur_fd)) {
			perror("fsync");
			return 2;
		}
		atomic_store(&stop, 1);
		pthread_join(t, NULL);

		if (ioctl(cur_fd, FS_IOC_GETFLAGS, &flags)) {
			perror("GETFLAGS");
			return 2;
		}
		if (!(flags & FS_NOCOMP_FL)) {
			if (lost_nocomp++ < 5)
				printf("iter %d: NOCOMPRESS lost (flags=0x%x)  <- ioctl overwrote writeback's update\n",
				       i, flags);
		}
		if (!!(flags & FS_NODUMP_FL) != last_nodump) {
			if (lost_user++ < 5)
				printf("iter %d: NODUMP=%d but user last set %d  <- writeback overwrote the ioctl's update\n",
				       i, !!(flags & FS_NODUMP_FL), last_nodump);
		}
		close(cur_fd);
		unlink(path);
	}
	printf("nocomp_race: iterations=%d ioctl_toggles=%lu lost_NOCOMPRESS=%d lost_user_update=%d => %s\n",
	       iters, toggles, lost_nocomp, lost_user,
	       (lost_nocomp || lost_user) ? "RACE REPRODUCED" : "no lost updates");
	return (lost_nocomp || lost_user) ? 1 : 0;
}
