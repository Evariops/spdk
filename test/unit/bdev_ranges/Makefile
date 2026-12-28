#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Runs in a built SPDK tree, where this directory is test/evariops/unit/bdev_ranges: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# faulty/ is found first; the bench is in module/bdev/ut
CFLAGS += -I$(CURDIR)/faulty -I$(SPDK_ROOT_DIR)/module

TEST_FILE = bdev_ranges_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
