#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Unit tests of the PRODUCTION tier module (../vbdev_tier.c, ../vbdev_tier_sb.c), over the bench of
# ../../ut. They need a built SPDK tree with the module in it: see
# images/spdk/unit-tests.sh, which runs every module/bdev/*/ut of the image's tree.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

TEST_FILE = vbdev_tier_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
