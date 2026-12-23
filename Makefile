.DEFAULT_GOAL := all

BUILD ?= build-rx-recorder
PYTHON ?= python3
CROSS ?= arm-none-eabi-
HOST_CC ?= cc
V8_PAGED_DIR := $(BUILD)/paged

.PHONY: all test test-thumb v8-paged v8-paged-test v8-paged-thumb clean

all: v8-paged

test: v8-paged-test

test-thumb: v8-paged-thumb

$(BUILD):
	mkdir -p $@

v8-paged: | $(BUILD)
	$(PYTHON) -I v8/paged/build.py $(V8_PAGED_DIR) --cross $(CROSS) --python $(PYTHON)

v8-paged-test: v8-paged
	$(PYTHON) -I v8/tests/check_paged.py $(V8_PAGED_DIR)/RecorderV8.app --cross $(CROSS)
	$(PYTHON) -I v8/paged/build.py $(V8_PAGED_DIR) --host-only --cc $(HOST_CC) --python $(PYTHON)

v8-paged-thumb: v8-paged
	$(CROSS)gcc -mcpu=cortex-m0plus -mthumb -std=c11 -Iv8/sdk -c v8/tests/paged_abi.c -o $(V8_PAGED_DIR)/abi.o
	$(CROSS)objcopy -O binary -j .abi_offsets $(V8_PAGED_DIR)/abi.o $(V8_PAGED_DIR)/abi.bin
	$(PYTHON) v8/tests/test_paged_thumb.py $(V8_PAGED_DIR)

clean:
	rm -rf $(BUILD)
