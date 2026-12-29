#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.
#

# Runs in a built SPDK tree, where this directory is test/evariops/unit/aio_ranges: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# The bench is in module/bdev/ut
CFLAGS += -I$(SPDK_ROOT_DIR)/module

TEST_FILE = aio_ranges_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk

SYS_LIBS += -laio
