# SPDX-License-Identifier: GPL-2.0 OR BSD-2-Clause
# Copyright 2020-2026 Amazon.com, Inc. or its affiliates. All rights reserved.

DRIVER_NAME = conftest
ccflags-y += -Werror -Wno-unused-variable -Wno-uninitialized -Wno-unused-value
ifdef CONFIG_CC_IS_GCC
ccflags-y += -Wno-maybe-uninitialized
endif

obj-m += $(DRIVER_NAME).o
$(DRIVER_NAME)-objs := main.o

KERNEL_DIR ?= /lib/modules/$(shell uname -r)/build

modules:
	$(MAKE) -C $(KERNEL_DIR) M=$(CURDIR) modules
