#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Runs in a built SPDK tree, where this directory is test/evariops/unit/tier_rpc: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# unit/lib/json_mock.c and bdev/tier/vbdev_tier_rpc.c are found here first, the two other files of
# the module in tier_faults
CFLAGS += -I$(CURDIR) -I$(abspath $(CURDIR)/../tier_faults)

TEST_FILE = tier_rpc_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
