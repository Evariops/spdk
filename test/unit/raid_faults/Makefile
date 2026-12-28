#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Runs in a built SPDK tree, where this directory is test/evariops/unit/raid_faults: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# unit/lib/json_mock.c is found here first
CFLAGS += -I$(CURDIR)

TEST_FILE = raid_faults_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
