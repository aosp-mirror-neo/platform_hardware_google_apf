# Copyright (C) 2026 The Android Open Source Project
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Builds apf_fw_test on a Linux host from the APF sources in this tree.
#   make          # build
#   make test     # unit test: selftest with example.conf
#   make asan     # unit test with AddressSanitizer + UBSan
# Outside this tree: make APF_SRC=/path/to/hardware/google/apf ...
APF_SRC ?= ../..
CC ?= cc
CFLAGS ?= -O2 -g
WARN = -Wall -Wextra
ASAN_FLAGS = -fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer

APF_SRCS = $(APF_SRC)/generator/apf_generator.c \
           $(APF_SRC)/next/apf_interpreter.c \
           $(APF_SRC)/disassembler.c
INCS = $(addprefix -I,$(abspath $(APF_SRC)/generator $(APF_SRC)/next $(APF_SRC)))
# The reference interpreter's default state memory limit (16 KiB) is too small for big RAM sizes.
DEFS = -DAPF_STATE_MEMORY_TOTAL_LIMIT=1048576

# $(call build,output,extra flags): our files with warnings, the APF sources as they are.
define build
	rm -rf $(1).objs && mkdir -p $(1).objs
	cd $(1).objs && $(CC) $(CFLAGS) $(2) $(WARN) -std=gnu11 $(DEFS) $(INCS) \
	    -c $(abspath apf_fw_test.c refsim.c)
	cd $(1).objs && $(CC) $(CFLAGS) $(2) -std=gnu11 $(DEFS) $(INCS) \
	    -c $(abspath $(APF_SRCS))
	$(CC) $(CFLAGS) $(2) -o $(1) $(1).objs/*.o
	rm -rf $(1).objs
endef

all: apf_fw_test

apf_fw_test: apf_fw_test.c refsim.c refsim.h $(APF_SRCS)
	$(call build,$@,)

apf_fw_test_asan: apf_fw_test.c refsim.c refsim.h $(APF_SRCS)
	$(call build,$@,$(ASAN_FLAGS))

test: apf_fw_test
	./apf_fw_test -c example.conf selftest

asan: apf_fw_test_asan
	./apf_fw_test_asan -c example.conf selftest

clean:
	rm -rf apf_fw_test apf_fw_test_asan *.objs

.PHONY: all test asan clean
