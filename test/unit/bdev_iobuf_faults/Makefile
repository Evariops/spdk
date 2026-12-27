#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Runs in a built SPDK tree, where this directory is test/evariops/unit/bdev_iobuf_faults: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# the files of faulty/ are found first
CFLAGS += -I$(CURDIR)/faulty

TEST_FILE = bdev_iobuf_faults_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
