#  SPDX-License-Identifier: BSD-3-Clause
#  Copyright (c) 2026 Evariops.
#  All rights reserved.

# Runs in a built SPDK tree, where this directory is test/evariops/unit/nvme_events_faults: see
# images/spdk/unit-tests.sh, which runs every suite of test/unit.
SPDK_ROOT_DIR := $(abspath $(CURDIR)/../../../..)

# The files of nvme/ are found here first, then those of the suite whose bench this one uses
CFLAGS += -I$(CURDIR) -I$(CURDIR)/../nvme_local_faults

TEST_FILE = nvme_events_faults_ut.c

# The initiator and the target around the two transports are the tree's own. Not whole: what the
# suite includes or stubs is not taken from them.
LIBS += -Wl,--start-group $(SPDK_ROOT_DIR)/build/lib/libspdk_nvmf.a \
	$(SPDK_ROOT_DIR)/build/lib/libspdk_nvme.a -Wl,--end-group

include $(SPDK_ROOT_DIR)/mk/spdk.unittest.mk
