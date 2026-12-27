#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.
#

# Runs in a built SPDK tree, where this directory is test/evariops/unit/rpc_socket: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

SPDK_LIB_LIST = json
TEST_FILE = rpc_socket_ut.c

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
