# SPDX-License-Identifier: MIT
# Invoke at the driver repo root with KITS and MSLINK in the environment.
SRC := devices/xiaomi/yunluo/mali
V := $(SRC)/vendor
OBJ := build/yunluo-mali-obj
OUT := build/yunluo-mali
KVER := 10.0.26100.0
WDK := $(KITS)/microsoft.windows.wdk.arm64/c
SDK := $(KITS)/microsoft.windows.sdk.cpp/c/Include/$(KVER)
KM := $(WDK)/Include/$(KVER)/km
KS := $(WDK)/Include/$(KVER)/shared
WDF := $(WDK)/Include/wdf/kmdf/1.15
LIB := $(WDK)/Lib/$(KVER)/km/ARM64
MSLINK ?= link.exe
CLANG ?= clang
# Use the board-specific power path, never the broker's full-page MaliHw mapping.
MODULES := Driver Adapter Memory Scheduler Engine GpuVa MtkWddmSoc Platform MaliSoc
EXTRA_DRV := PresentCopy PresentCopyJob PagingCopy
DISP_MODS := MtkDispVidPn MtkDispPanel MtkDispPresent MtkDispScanout MtkDispSoc MtkDispM4u MtkDispGce MtkDispResources MtkDispCopy
OBJS := $(addprefix $(OBJ)/,$(addsuffix .obj,$(MODULES)))
EXTRA_OBJS := $(addprefix $(OBJ)/,$(addsuffix .obj,$(EXTRA_DRV)))
DISP_OBJS := $(addprefix $(OBJ)/disp_,$(addsuffix .obj,$(DISP_MODS)))
INC := $(sort $(dir $(wildcard $(V)/*/*.h))) $(SRC)/display/include
FLAGS := --target=aarch64-pc-windows-msvc -std=c11 -O2 -ffreestanding -funwind-tables \
  -fms-extensions -fms-compatibility -fms-compatibility-version=19.44 -fstack-protector-strong \
  -mno-red-zone -mgeneral-regs-only -ffunction-sections -fdata-sections -D_ARM64_ \
  -D_WIN32_WINNT=0x0A00 -DNTDDI_VERSION=0x0A00000E -DDXGKDDI_INTERFACE_VERSION=0xC004 \
  -DYUNLUO_TRACE -DMALI_WDDM_START_ONCE -DMALI_WDDM_STARTUP_TRACE -DMALI_WDDM_STARTUP_TRACE_ETW_ONLY \
  -DMALI_WDDM_DISPLAY_CONTROL -DMALI_WDDM_DIRECT_DISPLAY_CONTROL -DMALI_WDDM_DIRECT_MEMORY \
  -DMALI_WDDM_PAGING_COPY -DMALI_WDDM_PRESENT_RESIDENCY -DMALI_WDDM_COLD_DISPLAY_PROBE \
  -DKERNEL_MODE -D_KERNEL_MODE -DMALI_WDDM_MINIPORT '-DWDF_TYPE_DEFAULT_SECTION_NAME=".rdata$$wdf"'  -DDBG=0 -I$(SRC) $(addprefix -I,$(INC)) \
  -ivfsoverlay $(OBJ)/wdk.json -isystem "$(KM)" -isystem "$(KM)/crt" -isystem "$(WDF)" \
  -isystem "$(KS)" -isystem "$(SDK)/shared" -isystem "$(SDK)/ucrt"

.PHONY: all test
all: $(OUT)/yunluomali.sys $(OUT)/yunluomali.inf $(OUT)/LICENSE.txt

$(OUT)/yunluomali.inf: $(SRC)/yunluomali.inf | $(OUT)
	python3 -I -c 'import pathlib,sys; pathlib.Path(sys.argv[2]).write_bytes(pathlib.Path(sys.argv[1]).read_text().replace("\n","\r\n").encode("ascii"))' $< $@

$(OUT)/LICENSE.txt: $(V)/LICENSE/LICENSE | $(OUT)
	cp $< $@

test: $(OBJ)/test_mfg
	$<

$(OBJ)/test_mfg: $(SRC)/test_mfg.c $(SRC)/trace_contract.h $(SRC)/yunluo_bars.h $(SRC)/yunluo_mfg.h $(V)/mali_mt6789_clock_h/mali_mt6789_clock.h | $(OBJ)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 -I$(V)/mali_mt6789_clock_h $< -o $@

$(OBJ) $(OUT):
	mkdir -p $@

$(OBJ)/wdk.json: devices/xiaomi/rothko/goodix/windows/wdk_vfs.py $(SRC)/Makefile | $(OBJ)
	@test -n "$(KITS)"
	python3 -I $< "$(KM)" "$(WDF)" "$(KS)" "$(SDK)/shared" "$(SDK)/ucrt" >$@.tmp
	mv $@.tmp $@

.SECONDEXPANSION:
$(OBJS): $(OBJ)/%.obj: $(V)/%_c/$$*.c $(OBJ)/wdk.json
	$(CLANG) $(FLAGS) -MMD -MF $@.d -c $< -o $@
$(EXTRA_OBJS): $(OBJ)/%.obj: $(V)/Driver_c/$$*.c $(OBJ)/wdk.json
	$(CLANG) $(FLAGS) -MMD -MF $@.d -c $< -o $@
$(DISP_OBJS): $(OBJ)/disp_%.obj: $(SRC)/display/src/$$*.c $(OBJ)/wdk.json
	$(CLANG) $(FLAGS) -MMD -MF $@.d -c $< -o $@
LOCAL := $(OBJ)/yunluo_hw.obj $(OBJ)/ym_trace.obj
$(LOCAL): $(OBJ)/%.obj: $(SRC)/%.c $(OBJ)/wdk.json
	$(CLANG) $(FLAGS) -Wall -Wextra -Werror -MMD -MF $@.d -c $< -o $@
-include $(OBJS:%=%.d) $(EXTRA_OBJS:%=%.d) $(DISP_OBJS:%=%.d) $(LOCAL:%=%.d)

$(OUT)/yunluomali.sys: $(OBJS) $(EXTRA_OBJS) $(DISP_OBJS) $(LOCAL) | $(OUT)
	test "$$(basename "$(MSLINK)")" = link.exe
	wine "$(MSLINK)" /nologo /machine:arm64 /subsystem:native,10.0 /osversion:10.0 /driver:wdm \
	    /entry:GsDriverEntry /nodefaultlib /dynamicbase /nxcompat /release /opt:ref /opt:icf /incremental:no \
	    /out:$@ $^ /libpath:"$$(winepath -w '$(LIB)')" ntoskrnl.lib hal.lib bufferoverflowfastfailk.lib libcntpr.lib wdmsec.lib displib.lib

include $(SRC)/kmt.mk
