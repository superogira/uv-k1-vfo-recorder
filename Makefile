STAGE ?= 5
BUILD ?= build-test$(STAGE)
PYTHON ?= python3
CROSS ?= arm-none-eabi-
HOST_CC ?= cc
VERSION := 0.1.1-test.$(STAGE)
TARGET := VfoRecorder-test$(STAGE)
APP = $(BUILD)/$(TARGET).app
ifeq ($(STAGE),1)
SOURCE := src/diagnostic.c
NATIVE_TEST := tests/test_diagnostic.c
else ifeq ($(STAGE),2)
SOURCE := src/diagnostic_rx.c
NATIVE_TEST := tests/test_diagnostic_rx.c
else ifeq ($(STAGE),3)
SOURCE := src/diagnostic_ram.c src/adpcm.c
NATIVE_TEST := tests/test_diagnostic_ram.c
HOST_EXTRA := -DHOST_TEST -Isrc
STAGE_HEADERS := src/adpcm.h
else ifeq ($(STAGE),4)
SOURCE := src/diagnostic_slots.c
NATIVE_TEST := tests/test_diagnostic_slots.c
else ifeq ($(STAGE),4a)
SOURCE := src/diagnostic_slots.c src/t5_record.c
NATIVE_TEST := tests/test_diagnostic_slots.c
STAGE_FLAGS := -DSTAGE_T4A
HOST_EXTRA := -Isrc
STAGE_HEADERS := src/t5_record.h
else ifeq ($(STAGE),5)
SOURCE := src/diagnostic_preflight.c src/t5_probe.c src/t5_record.c
NATIVE_TEST := tests/test_t5_probe.c
HOST_EXTRA := -DHOST_TEST -Isrc
STAGE_HEADERS := src/t5_probe.h src/t5_record.h
else ifeq ($(STAGE),5a)
SOURCE := src/diagnostic_save.c src/t5_probe.c src/t5_record.c src/adpcm.c
NATIVE_TEST := tests/test_t5a.c
WRITER_FLAGS := -DT5_WRITE_ENABLED
ARM_EXTRA := -Oz -flto -fno-jump-tables
HOST_EXTRA := -DHOST_TEST -Isrc
STAGE_HEADERS := src/t5_probe.h src/t5_program.h src/t5_record.h src/adpcm.h
else ifeq ($(STAGE),5b)
SOURCE := src/diagnostic_replay.c src/t5_record.c src/adpcm.c
NATIVE_TEST := tests/test_t5b.c
HOST_EXTRA := -DHOST_TEST -Isrc
STAGE_HEADERS := src/t5_record.h src/adpcm.h
else ifeq ($(STAGE),loud)
VERSION := 0.1.1-loud.1
SOURCE := src/recorder_library.c src/t5_record.c src/adpcm.c
NATIVE_TEST := tests/test_recorder_library.c
HOST_EXTRA := -DHOST_TEST -Isrc
STAGE_HEADERS := src/t5_record.h src/adpcm.h
# The native fixture includes the library source to test the entire curve.
NATIVE_SOURCE := src/t5_record.c src/adpcm.c
else
$(error STAGE must be 1, 2, 3, 4, 4a, 5, 5a, 5b or loud)
endif
APP_NAME := VFO Rec T$(STAGE)
ABI_STAGE := -DSTAGE=$(STAGE)
ifeq ($(STAGE),4a)
APP_NAME := VFO Rec T4A
ABI_STAGE := -DSTAGE=4 -DSTAGE_T4A
else ifeq ($(STAGE),5a)
APP_NAME := VFO Rec T5A
ABI_STAGE := -DSTAGE=0 -DSTAGE_T5A
else ifeq ($(STAGE),5b)
APP_NAME := VFO Rec T5B
ABI_STAGE := -DSTAGE=0 -DSTAGE_T5B
else ifeq ($(STAGE),loud)
APP_NAME := VFO S3 LOUD
TARGET := VfoRecorder-loud
ABI_STAGE := -DSTAGE=0 -DSTAGE_T5B -DSTAGE_LOUD
endif
ifneq ($(filter $(STAGE),4 4a 5 5b loud),)
CAPS := --require sysinfo
else
CAPS := --require beam2
ifneq ($(filter $(STAGE),3 5a),)
CAPS += --require sysinfo
endif
endif
CFLAGS_ARM := -mcpu=cortex-m0plus -mthumb -Os -std=c11 -ffreestanding \
              -fno-builtin -fno-common -ffunction-sections -fdata-sections \
              -Wall -Wextra -Werror -fstack-usage
CFLAGS_HOST := -O2 -std=c11 -Wall -Wextra -Werror

# v0.1.0 is withdrawn. The old recorder sources and binaries are retained for
# analysis only; do not link any of them into this diagnostic.
.PHONY: all test test-arm clean
all: $(APP)

$(BUILD):
	mkdir -p $@

$(BUILD)/$(TARGET).elf: $(SOURCE) $(STAGE_HEADERS) src/app.ld sdk/app_api.h Makefile | $(BUILD)
	$(CROSS)gcc $(CFLAGS_ARM) $(ARM_EXTRA) $(WRITER_FLAGS) $(STAGE_FLAGS) -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(BUILD)/$(TARGET).map $(SOURCE) -o $@

$(BUILD)/$(TARGET).bin: $(BUILD)/$(TARGET).elf
	$(CROSS)objcopy -O binary $< $@

$(APP): $(BUILD)/$(TARGET).bin sdk/pack_app.py sdk/app_api.h sdk/app_overlay.h Makefile
	$(PYTHON) -I sdk/pack_app.py $< $@ --name '$(APP_NAME)' --ver $(VERSION) \
	    --api-min 3 --vma 0x20000280 $(CAPS) --exit-main

$(BUILD)/host-sdk/app_api.h: tests/host_sdk.py sdk/app_api.h | $(BUILD)
	$(PYTHON) -I $< sdk/app_api.h $@

$(BUILD)/test_diagnostic: $(NATIVE_TEST) $(SOURCE) $(STAGE_HEADERS) $(BUILD)/host-sdk/app_api.h Makefile
	$(HOST_CC) $(CFLAGS_HOST) $(HOST_EXTRA) $(WRITER_FLAGS) $(STAGE_FLAGS) -I$(BUILD)/host-sdk $(NATIVE_TEST) $(or $(NATIVE_SOURCE),$(SOURCE)) -o $@

$(BUILD)/abi_offsets.bin: tests/abi_offsets.c sdk/app_api.h Makefile | $(BUILD)
	$(CROSS)gcc -mcpu=cortex-m0plus -mthumb -std=c11 -Isdk $(ABI_STAGE) -c $< -o $(BUILD)/abi_offsets.o
	$(CROSS)objcopy -O binary -j .abi_offsets $(BUILD)/abi_offsets.o $@

test: $(APP) $(BUILD)/test_diagnostic
	$(BUILD)/test_diagnostic
	$(PYTHON) -I tests/check_diagnostic.py $(APP) $(BUILD)/$(TARGET).elf $(CROSS) $(STAGE)

ifneq ($(filter $(STAGE),5 5a 5b),)
test: test-record
.PHONY: test-record
test-record: $(BUILD)/test_t5_record
	$(BUILD)/test_t5_record
$(BUILD)/test_t5_record: tests/test_t5_record.c src/t5_record.c src/t5_record.h $(BUILD)/host-sdk/app_api.h
	$(HOST_CC) $(CFLAGS_HOST) -Isrc -I$(BUILD)/host-sdk tests/test_t5_record.c src/t5_record.c -o $@
endif

test-arm: test $(BUILD)/abi_offsets.bin
ifeq ($(STAGE),5)
	$(PYTHON) tests/test_arm_preflight.py $(APP) $(BUILD)/abi_offsets.bin
else ifeq ($(STAGE),5a)
	$(PYTHON) tests/test_arm_t5a.py $(APP) $(BUILD)/abi_offsets.bin
else ifeq ($(STAGE),5b)
	$(PYTHON) tests/test_arm_t5b.py $(APP) $(BUILD)/abi_offsets.bin
else ifeq ($(STAGE),loud)
	$(PYTHON) tests/test_arm_loud.py $(APP) $(BUILD)/abi_offsets.bin
else ifeq ($(STAGE),3)
	$(PYTHON) tests/test_arm_ram.py $(APP) $(BUILD)/abi_offsets.bin
else ifneq ($(filter $(STAGE),4 4a),)
	$(PYTHON) tests/test_arm_slots.py $(APP) $(BUILD)/abi_offsets.bin
else
	$(PYTHON) tests/test_arm.py $(APP) $(BUILD)/abi_offsets.bin $(STAGE)
endif

# Recorder qualification runs on the host only; this target cannot emit an app.
REC_TEST_DIR := $(BUILD)/recorder-host
REC_HEADERS := $(wildcard src/recorder_*.h) src/adpcm.h src/t5_record.h
REC_HOST = $(HOST_CC) $(CFLAGS_HOST) -DHOST_TEST -Isrc -I$(BUILD)/host-sdk

.PHONY: test-recorder-models
REC_TESTS := $(addprefix $(REC_TEST_DIR)/,store wire capture control library dma-capture page)
test-recorder-models: $(REC_TESTS)
	@set -e; for test in $(REC_TESTS); do "$$test"; done

$(REC_TEST_DIR): | $(BUILD)
	mkdir -p $@

$(REC_TEST_DIR)/store: tests/test_recorder_store.c src/recorder_store.c
$(REC_TEST_DIR)/wire: tests/test_recorder_wire.c src/recorder_wire.c
$(REC_TEST_DIR)/capture: tests/test_recorder_capture.c src/recorder_capture.c src/adpcm.c
$(REC_TEST_DIR)/control: tests/test_recorder_control.c src/recorder_record.c src/recorder_store.c src/recorder_wire.c tests/test_recorder_wire.c
$(REC_TEST_DIR)/control: REC_MODEL_FLAGS := -DRECORDER_RECORD_HOST_MODEL
$(REC_TEST_DIR)/control: REC_TEST_DEPS := tests/test_recorder_wire.c
$(REC_TEST_DIR)/library: tests/test_recorder_library.c src/t5_record.c src/recorder_store.c src/adpcm.c src/recorder_library.c
$(REC_TEST_DIR)/library: REC_MODEL_FLAGS := -DLIBRARY_FULL_DRAFT
$(REC_TEST_DIR)/library: REC_TEST_DEPS := src/recorder_library.c
$(REC_TEST_DIR)/dma-capture: tests/test_recorder_dma_capture.c src/recorder_dma_capture.c
$(REC_TEST_DIR)/page: tests/test_recorder_page.c src/recorder_page.c
$(REC_TESTS): $(REC_HEADERS) $(BUILD)/host-sdk/app_api.h Makefile | $(REC_TEST_DIR)
	$(REC_HOST) $(REC_MODEL_FLAGS) $(filter %.c,$(filter-out $(REC_TEST_DEPS),$^)) -o $@

# Stock-size and CPU checks for the read-only Library draft. Deliberately no
# FAP1 packaging rule: the raw image is for the Thumb emulator only.
LIB_DRAFT := $(BUILD)/library-draft
LIB_DRAFT_SOURCE := src/recorder_library.c src/t5_record.c src/adpcm.c src/recorder_store.c

.PHONY: test-library-draft-arm
test-library-draft-arm: $(LIB_DRAFT)/library.bin $(LIB_DRAFT)/abi.bin $(REC_TEST_DIR)/library
	$(REC_TEST_DIR)/library
	$(PYTHON) tests/test_arm_library_draft.py $(LIB_DRAFT)/library.bin $(LIB_DRAFT)/abi.bin

$(LIB_DRAFT): | $(BUILD)
	mkdir -p $@

$(LIB_DRAFT)/library.elf: $(LIB_DRAFT_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(LIB_DRAFT)
	$(CROSS)gcc $(CFLAGS_ARM) -Oz -flto -fno-jump-tables -fno-guess-branch-probability \
	    -DLIBRARY_FULL_DRAFT -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(LIB_DRAFT)/library.map \
	    $(LIB_DRAFT_SOURCE) -o $@

$(LIB_DRAFT)/library.bin: $(LIB_DRAFT)/library.elf
	$(CROSS)objcopy -O binary $< $@

$(LIB_DRAFT)/abi.bin: tests/abi_offsets.c sdk/app_api.h Makefile | $(LIB_DRAFT)
	$(CROSS)gcc -mcpu=cortex-m0plus -mthumb -std=c11 -Isdk \
	    -DSTAGE=0 -DSTAGE_T5B -DSTAGE_LOUD -c $< -o $(LIB_DRAFT)/abi.o
	$(CROSS)objcopy -O binary -j .abi_offsets $(LIB_DRAFT)/abi.o $@

# Buffered S1-S4 trial. Keep separate from previously distributed apps.
SHORT_VERSION := 0.1.2-beta.3
SHORT_RECORD_APP = $(SHORT_DIR)/VfoRecord-beta.app
SHORT_LIBRARY_APP = $(SHORT_DIR)/VfoLibrary-beta.app
SHORT_OPT := -Oz -flto -fno-jump-tables -fno-guess-branch-probability
SHORT_DIR := $(BUILD)/short-candidates
SHORT_RECORD_SOURCE := src/recorder_short.c src/adpcm.c
SHORT_LIBRARY_SOURCE := src/recorder_library_fixed.c src/t5_record.c src/recorder_store.c

.PHONY: check-short-record-size check-short-library-size test-short-library-arm
check-short-record-size: $(SHORT_DIR)/record.elf
	$(CROSS)size $<

check-short-library-size: $(SHORT_DIR)/library.elf
	$(CROSS)size $<

test-short-library-arm: $(SHORT_DIR)/library.bin $(SHORT_DIR)/library-abi.bin
	$(PYTHON) tests/test_arm_library_fixed.py $^

$(SHORT_DIR): | $(BUILD)
	mkdir -p $@

$(SHORT_DIR)/record.elf: $(SHORT_RECORD_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(SHORT_DIR)
	$(CROSS)gcc $(CFLAGS_ARM) $(SHORT_OPT) -fno-inline-functions-called-once \
	    -fno-tree-loop-optimize -fno-tree-tail-merge -fipa-pta \
	    -DRECORDER_SHORT_PRIVATE -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(SHORT_DIR)/record.map \
	    $(SHORT_RECORD_SOURCE) -o $@

$(SHORT_DIR)/library.elf: $(SHORT_LIBRARY_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(SHORT_DIR)
	$(CROSS)gcc $(CFLAGS_ARM) $(SHORT_OPT) -DLIBRARY_FIXED -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(SHORT_DIR)/library.map \
	    $(SHORT_LIBRARY_SOURCE) -o $@

$(SHORT_RECORD_APP): $(SHORT_DIR)/record.bin sdk/pack_app.py sdk/app_overlay.h sdk/app_api.h Makefile
	$(PYTHON) -I sdk/pack_app.py $< $@ --name 'VFO Record' --ver $(SHORT_VERSION) \
	    --api-min 3 --vma 0x20000280 --require sysinfo --require beam2 --exit-main

$(SHORT_LIBRARY_APP): $(SHORT_DIR)/library.bin sdk/pack_app.py sdk/app_overlay.h sdk/app_api.h Makefile
	$(PYTHON) -I sdk/pack_app.py $< $@ --name 'VFO Library' --ver $(SHORT_VERSION) \
	    --api-min 3 --vma 0x20000280 --require sysinfo --exit-main

.PHONY: test-short-apps
test-short-apps: $(SHORT_RECORD_APP) $(SHORT_LIBRARY_APP) $(SHORT_DIR)/record-abi.bin test-short-library-arm
	$(PYTHON) -I tests/check_diagnostic.py $(SHORT_RECORD_APP) $(SHORT_DIR)/record.elf $(CROSS) short-record
	$(PYTHON) -I tests/check_diagnostic.py $(SHORT_LIBRARY_APP) $(SHORT_DIR)/library.elf $(CROSS) short-library
	$(PYTHON) tests/test_arm_recorder_short.py $(SHORT_RECORD_APP) $(SHORT_DIR)/record-abi.bin

$(SHORT_DIR)/%.bin: $(SHORT_DIR)/%.elf
	$(CROSS)objcopy -O binary $< $@

$(SHORT_DIR)/library-abi.bin: tests/abi_offsets.c sdk/app_api.h Makefile | $(SHORT_DIR)
	$(CROSS)gcc -mcpu=cortex-m0plus -mthumb -std=c11 -Isdk \
	    -DSTAGE=0 -DSTAGE_T5B -DSTAGE_LOUD -DSTAGE_SHORT_LIBRARY -c $< -o $(SHORT_DIR)/library-abi.o
	$(CROSS)objcopy -O binary -j .abi_offsets $(SHORT_DIR)/library-abi.o $@

$(SHORT_DIR)/record-abi.bin: tests/abi_offsets.c sdk/app_api.h Makefile | $(SHORT_DIR)
	$(CROSS)gcc -mcpu=cortex-m0plus -mthumb -std=c11 -Isdk \
	    -DSTAGE_SHORT_RECORD -c $< -o $(SHORT_DIR)/record-abi.o
	$(CROSS)objcopy -O binary -j .abi_offsets $(SHORT_DIR)/record-abi.o $@

# Link long capture and reclaim independently against the stock overlay limit.
LONG_DIR := $(BUILD)/long-candidates
LONG_RECORD_SOURCE := src/recorder_long.c src/adpcm.c
LONG_LIBRARY_SOURCE := src/recorder_long_library.c

.PHONY: check-long-record-size check-long-library-size check-long-clear-size
check-long-record-size: $(LONG_DIR)/record.elf
	$(CROSS)size $<

check-long-library-size: $(LONG_DIR)/library.elf
	$(CROSS)size $<

check-long-clear-size: $(LONG_DIR)/clear.elf
	$(CROSS)size $<

$(LONG_DIR): | $(BUILD)
	mkdir -p $@

$(LONG_DIR)/record.elf: $(LONG_RECORD_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(LONG_DIR)
	$(CROSS)gcc $(CFLAGS_ARM) $(SHORT_OPT) -fno-inline-functions-called-once \
	    -fno-tree-loop-optimize -fno-tree-tail-merge -fipa-pta \
	    -DRECORDER_LONG_PRIVATE -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(LONG_DIR)/record.map \
	    $(LONG_RECORD_SOURCE) -o $@

$(LONG_DIR)/library.elf: $(LONG_LIBRARY_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(LONG_DIR)
	$(CROSS)gcc $(CFLAGS_ARM) $(SHORT_OPT) -DRECORDER_LONG_LIBRARY_PRIVATE \
	    -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(LONG_DIR)/library.map \
	    $(LONG_LIBRARY_SOURCE) -o $@

$(LONG_DIR)/clear.elf: $(LONG_LIBRARY_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(LONG_DIR)
	$(CROSS)gcc $(CFLAGS_ARM) $(SHORT_OPT) -DRECORDER_LONG_LIBRARY_PRIVATE -DLONG_LIBRARY_CLEAR_ONLY \
	    -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(LONG_DIR)/clear.map \
	    $(LONG_LIBRARY_SOURCE) -o $@

test-long-library-model: $(LONG_DIR)/test-library
	$<

test-long-record-model: $(LONG_DIR)/test-record
	$<

test-long-clear-arm: $(LONG_DIR)/clear.bin $(SHORT_DIR)/library-abi.bin
	$(PYTHON) tests/test_arm_recorder_long_clear.py $^

$(LONG_DIR)/clear.bin: $(LONG_DIR)/clear.elf
	$(CROSS)objcopy -O binary $< $@

$(LONG_DIR)/VfoClear.app: $(LONG_DIR)/clear.bin sdk/pack_app.py sdk/app_overlay.h sdk/app_api.h Makefile
	$(PYTHON) -I sdk/pack_app.py $< $@ --name 'VFO Clear' --ver 0.1.3-clear.1 \
	    --api-min 3 --vma 0x20000280 --require sysinfo --exit-main

.PHONY: test-long-library-model test-long-record-model test-long-clear-arm
$(LONG_DIR)/test-record: tests/test_recorder_long.c $(LONG_RECORD_SOURCE) $(REC_HEADERS) $(BUILD)/host-sdk/app_api.h Makefile | $(LONG_DIR)
	$(HOST_CC) $(CFLAGS_HOST) -Isrc -I$(BUILD)/host-sdk tests/test_recorder_long.c src/adpcm.c -o $@

$(LONG_DIR)/test-library: tests/test_recorder_long_library.c $(LONG_LIBRARY_SOURCE) $(REC_HEADERS) src/adpcm.c $(BUILD)/host-sdk/app_api.h Makefile | $(LONG_DIR)
	$(HOST_CC) $(CFLAGS_HOST) -Isrc -I$(BUILD)/host-sdk tests/test_recorder_long_library.c src/adpcm.c -o $@

# Repeated buffered 4 kHz chunks, separate from the radio-tested beta.3.
BURST_DIR := $(BUILD)/burst
BURST_VERSION := 0.1.4-beta.8
BURST_SOURCE := src/recorder_burst.c src/adpcm.c
BURST_LIBRARY_SOURCE := src/recorder_burst_library.c

.PHONY: check-burst-record-size check-burst-library-size test-burst-record-arm test-burst-library-arm
check-burst-record-size: $(BURST_DIR)/record.elf
	$(CROSS)size $<
check-burst-library-size: $(BURST_DIR)/library.elf
	$(CROSS)size $<

test-burst-record-arm: $(BURST_DIR)/record.bin $(SHORT_DIR)/record-abi.bin
	$(PYTHON) tests/test_arm_recorder_burst.py $^

test-burst-library-arm: $(BURST_DIR)/library.bin $(SHORT_DIR)/library-abi.bin
	$(PYTHON) tests/test_arm_recorder_burst_library.py $^

test-burst-clear-arm: $(BURST_DIR)/clear.bin $(SHORT_DIR)/library-abi.bin
	$(PYTHON) tests/test_arm_recorder_long_clear.py $^ --burst

.PHONY: test-burst-clear-arm test-burst-apps
test-burst-apps: $(BURST_DIR)/VfoRecord4k.app $(BURST_DIR)/VfoLibrary4k.app $(BURST_DIR)/VfoClear.app test-burst-record-arm test-burst-library-arm test-burst-clear-arm
	$(PYTHON) -I tests/check_diagnostic.py $(BURST_DIR)/VfoRecord4k.app $(BURST_DIR)/record.elf $(CROSS) burst-record
	$(PYTHON) -I tests/check_diagnostic.py $(BURST_DIR)/VfoLibrary4k.app $(BURST_DIR)/library.elf $(CROSS) burst-library
	$(PYTHON) -I tests/check_diagnostic.py $(BURST_DIR)/VfoClear.app $(BURST_DIR)/clear.elf $(CROSS) burst-clear


$(BURST_DIR): | $(BUILD)
	mkdir -p $@

$(BURST_DIR)/record.elf: $(BURST_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(BURST_DIR)
	$(CROSS)gcc $(CFLAGS_ARM) $(SHORT_OPT) -fno-inline-functions-called-once \
	    -fno-tree-loop-optimize -fno-tree-tail-merge -fipa-pta \
	    -DRECORDER_BURST_PRIVATE -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(BURST_DIR)/record.map \
	    $(BURST_SOURCE) -o $@

$(BURST_DIR)/library.elf: $(BURST_LIBRARY_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(BURST_DIR)
	$(CROSS)gcc $(CFLAGS_ARM) $(SHORT_OPT) -DRECORDER_BURST_LIBRARY \
	    -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(BURST_DIR)/library.map \
	    $(BURST_LIBRARY_SOURCE) -o $@

$(BURST_DIR)/clear.elf: $(LONG_LIBRARY_SOURCE) $(REC_HEADERS) sdk/app_api.h src/app.ld Makefile | $(BURST_DIR)
	$(CROSS)gcc $(CFLAGS_ARM) $(SHORT_OPT) -DRECORDER_LONG_LIBRARY_PRIVATE \
	    -DLONG_LIBRARY_CLEAR_ONLY -DRECORDER_BURST_CLEAR -Isdk -nostdlib -nostartfiles -T src/app.ld \
	    -Wl,--gc-sections,--build-id=none,--no-warn-rwx-segments,-Map=$(BURST_DIR)/clear.map \
	    $(LONG_LIBRARY_SOURCE) -o $@

$(BURST_DIR)/VfoClear.app: $(BURST_DIR)/clear.bin sdk/pack_app.py Makefile
	$(PYTHON) -I sdk/pack_app.py $< $@ --name 'Rec. Clear' --ver $(BURST_VERSION) \
	    --api-min 3 --vma 0x20000280 --require sysinfo --exit-main

$(BURST_DIR)/%.bin: $(BURST_DIR)/%.elf
	$(CROSS)objcopy -O binary $< $@

$(BURST_DIR)/VfoRecord4k.app: $(BURST_DIR)/record.bin sdk/pack_app.py Makefile
	$(PYTHON) -I sdk/pack_app.py $< $@ --name 'Record' --ver $(BURST_VERSION) \
	    --api-min 3 --vma 0x20000280 --require sysinfo --require beam2 --exit-main

$(BURST_DIR)/VfoLibrary4k.app: $(BURST_DIR)/library.bin sdk/pack_app.py Makefile
	$(PYTHON) -I sdk/pack_app.py $< $@ --name 'Rec. Library' --ver $(BURST_VERSION) \
	    --api-min 3 --vma 0x20000280 --require sysinfo --exit-main

clean:
	rm -rf $(BUILD)
