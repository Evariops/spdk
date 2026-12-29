/*   SPDX-License-Identifier: BSD-3-Clause
 *   Copyright (c) 2026 Evariops.
 *   All rights reserved.
 */

/* Found before the real one, which it includes with every allocation a fault point, and with a
 * device, and its files in /sys, that are the suite's to say. */
#include "../../../ut_faults.h"
#include <liburing.h>

static int dev_stat(struct stat *st);
static int dev_ioctl(unsigned long request, void *arg);
static FILE *dev_fopen(const char *path);
static int dev_fallocate(int mode, uint64_t offset, uint64_t len);
static int dev_sysfs(char **value, const char *fmt, ...);
static int dev_sysfs_uint32(uint32_t *value, const char *fmt, ...);

#define stat(path, st)			dev_stat(st)
#define fstat(fd, st)			dev_stat(st)
#define ioctl(fd, request, arg)		dev_ioctl(request, arg)
#define fopen(path, mode)		dev_fopen(path)
#define fallocate(fd, mode, offset, len)	dev_fallocate(mode, offset, len)
#undef spdk_read_sysfs_attribute
#define spdk_read_sysfs_attribute	dev_sysfs
#define spdk_read_sysfs_attribute_uint32	dev_sysfs_uint32
#include_next "bdev/uring/bdev_uring.c"
#undef stat
#undef fstat
#undef ioctl
#undef fopen
#undef fallocate
#undef spdk_read_sysfs_attribute
#undef spdk_read_sysfs_attribute_uint32

#include "../../../ut_faults_end.h"
