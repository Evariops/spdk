#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Runs in a built SPDK tree, where this directory is test/evariops/unit/nvme_tcp_disconnect: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# The files of nvme/ are found here first
CFLAGS += -I$(CURDIR)

TEST_FILE = nvme_tcp_disconnect_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
