#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.
#

# Runs in a built SPDK tree, where this directory is test/evariops/unit/ublk_faults: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# The files of ublk/ are found here first
CFLAGS += -I$(CURDIR)

TEST_FILE = ublk_faults_ut.c

# liburing's own functions are not linked: the ublk_drv_fake.c of the suite reused stands for them
# and for the driver.
SPDK_LIB_LIST = json dma

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
