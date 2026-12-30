# SPDX-License-Identifier: BSD-2-Clause-Patent
# From the driver repository root:
# make -f devices/xiaomi/yunluo/keys/Makefile test all KITS=/path/to/nuget-26100.6584
SRC := devices/xiaomi/yunluo/keys
OBJ := build/yunluo-keys-obj
OUT := build/yunluo-keys
CLANG ?= clang
MSLINK ?= link.exe
KITVER ?= 10.0.26100.0
WDK := $(KITS)/microsoft.windows.wdk.arm64/c
SHARED := $(KITS)/microsoft.windows.sdk.cpp/c/Include/$(KITVER)/shared
KM := $(WDK)/Include/$(KITVER)/km
LIB := $(WDK)/Lib/$(KITVER)/km/ARM64
WDF := $(WDK)/Include/wdf/kmdf/1.15
WDFLIB := $(WDK)/Lib/wdf/kmdf/ARM64/1.15
FLAGS := --target=aarch64-pc-windows-msvc -std=c11 -ffreestanding -O2 -Wall -Wextra -Werror \
         -fms-extensions -fms-compatibility -fms-compatibility-version=19.44 \
         -fstack-protector-strong -funwind-tables -mno-red-zone -DKMDF_VERSION_MAJOR=1 -DKMDF_VERSION_MINOR=15 -D_ARM64_ -D_KERNEL_MODE \
         -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
         -ivfsoverlay $(OBJ)/wdk.json -isystem "$(KM)" -isystem "$(KM)/crt" -isystem "$(SHARED)" -isystem "$(WDF)"

.PHONY: all test
all: $(OUT)/yunluo_keys.sys $(OUT)/yunluo_keys.inf

test: $(OBJ)/test
	$<

$(OBJ) $(OUT):
	mkdir -p $@

$(OBJ)/test: $(SRC)/test.c $(SRC)/buttons.h $(SRC)/yunluo_fg.h $(SRC)/gauge.h $(SRC)/rails.h | $(OBJ)
	$(CC) -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

$(OBJ)/wdk.json: devices/xiaomi/rothko/goodix/windows/wdk_vfs.py $(SRC)/Makefile | $(OBJ)
	@test -n "$(KITS)" || { printf 'Set KITS to the ARM64 WDK/SDK NuGet root\n'; exit 1; }
	python3 -I $< "$(KM)" "$(SHARED)" "$(WDF)" > $@.tmp
	mv $@.tmp $@

$(OBJ)/yunluo_keys.obj: $(SRC)/yunluo_keys.c $(SRC)/buttons.h $(SRC)/yunluo_fg.h $(SRC)/gauge.h $(SRC)/rails.h $(OBJ)/wdk.json
	$(CLANG) $(FLAGS) -c $< -o $@

$(OUT)/yunluo_keys.sys: $(OBJ)/yunluo_keys.obj | $(OUT)
	wine "$(MSLINK)" /nologo /machine:arm64 /subsystem:native,10.0 /osversion:10.0 /driver \
	    /entry:FxDriverEntry /nodefaultlib /dynamicbase /nxcompat /release /opt:ref /opt:icf /incremental:no \
	    /implib:$(OBJ)/yunluo_keys.lib /out:$@ $< /libpath:"$$(winepath -w '$(LIB)')" \
	    /libpath:"$$(winepath -w '$(WDFLIB)')" vhfkm.lib wdfdriverentry.lib wdfldr.lib ntoskrnl.lib hal.lib bufferoverflowfastfailk.lib libcntpr.lib

$(OUT)/yunluo_keys.inf: $(SRC)/yunluo_keys.inf | $(OUT)
	python3 -I -c 'import pathlib,sys; pathlib.Path(sys.argv[2]).write_bytes(pathlib.Path(sys.argv[1]).read_text().replace("\n", "\r\n").encode("ascii"))' $< $@
