#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Runs in a built SPDK tree, where this directory is test/evariops/unit/raid_ranges_faults: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# the bench of the raid suites, and its unit/lib/json_mock.c
CFLAGS += -I$(abspath $(CURDIR)/../raid_faults)

TEST_FILE = raid_ranges_faults_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
