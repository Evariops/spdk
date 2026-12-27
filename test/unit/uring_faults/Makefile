#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.
#

# Runs in a built SPDK tree, where this directory is test/evariops/unit/uring_faults: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# The files of bdev/ are found here first
CFLAGS += -I$(CURDIR)

TEST_FILE = uring_faults_ut.c

# liburing's own functions are not linked: the suite reused stands for the ring.
SPDK_LIB_LIST = json dma

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
