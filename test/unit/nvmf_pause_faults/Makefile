#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Runs in a built SPDK tree, where this directory is test/evariops/unit/nvmf_pause_faults: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# The files of nvmf/ are found here first
CFLAGS += -I$(CURDIR)

SPDK_LIB_LIST = json
TEST_FILE = nvmf_pause_faults_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
