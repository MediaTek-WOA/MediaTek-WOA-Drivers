# SPDX-License-Identifier: BSD-2-Clause-Patent
# make -f devices/xiaomi/yunluo/power/Makefile all test  (driver repo root)
SRC := devices/xiaomi/yunluo/power
OUT := build/yunluo-power
OBJ := build/yunluo-power-obj
# Set KITS to the WDK + SDK NuGet root, MSLINK to Hostx64/arm64/link.exe.
# NTDDI_WIN10_VB = 0x0A000008 (19041). KMDF 1.15 and BatteryClass 1.0.
MSLINK ?= link.exe
CLANG ?= clang
WDK := $(KITS)/microsoft.windows.wdk.arm64/c
SHARED := $(KITS)/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0/shared
KM := $(WDK)/Include/10.0.26100.0/km
WDF := $(WDK)/Include/wdf/kmdf/1.15
LIB := $(WDK)/Lib/10.0.26100.0/km/ARM64
WDFLIB := $(WDK)/Lib/wdf/kmdf/ARM64/1.15
FLAGS := --target=aarch64-pc-windows-msvc -std=c11 -ffreestanding -O2 -Wall -Wextra -Werror \
         -fms-extensions -fms-compatibility -fms-compatibility-version=19.44 \
         -fstack-protector-strong -funwind-tables -mno-red-zone -D_ARM64_ -D_KERNEL_MODE \
         -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
         -DKMDF_VERSION_MAJOR=1 -DKMDF_VERSION_MINOR=15 -ivfsoverlay $(OBJ)/wdk.json \
         -isystem "$(KM)" -isystem "$(KM)/crt" -isystem "$(WDF)" -isystem "$(SHARED)"
HEADERS := $(SRC)/bus.h $(SRC)/power.h $(SRC)/../keys/yunluo_fg.h

.PHONY: all test
all: $(OUT)/yunluo_power.sys $(OUT)/yunluo_power.inf

test: $(OBJ)/test
	$<

$(OBJ) $(OUT):
	mkdir -p $@

$(OBJ)/test: $(SRC)/test.c $(HEADERS) $(SRC)/Makefile | $(OBJ)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 $< -o $@

$(OBJ)/wdk.json: devices/xiaomi/rothko/goodix/windows/wdk_vfs.py $(SRC)/Makefile | $(OBJ)
	@test -n "$(KITS)" || { printf 'Set KITS to the WDK/SDK NuGet root\n'; exit 1; }
	python3 -I $< "$(KM)" "$(WDF)" "$(SHARED)" > $@.tmp
	mv $@.tmp $@

$(OBJ)/yunluo_power.obj: $(SRC)/yunluo_power.c $(HEADERS) $(OBJ)/wdk.json
	$(CLANG) $(FLAGS) -c $< -o $@

$(OUT)/yunluo_power.sys: $(OBJ)/yunluo_power.obj | $(OUT)
	wine "$(MSLINK)" /nologo /machine:arm64 /driver /subsystem:native,10.0 /osversion:10.0 \
	    /entry:FxDriverEntry /nodefaultlib /dynamicbase /nxcompat /release /opt:ref /opt:icf /incremental:no \
	    /out:$@ /implib:$(OBJ)/yunluo_power.lib $< /libpath:"$$(winepath -w '$(LIB)')" \
	    /libpath:"$$(winepath -w '$(WDFLIB)')" battc.lib wdfdriverentry.lib wdfldr.lib \
	    ntoskrnl.lib hal.lib bufferoverflowfastfailk.lib

$(OUT)/yunluo_power.inf: $(SRC)/yunluo_power.inf | $(OUT)
	python3 -I -c 'import pathlib,sys; pathlib.Path(sys.argv[2]).write_bytes(pathlib.Path(sys.argv[1]).read_text().replace("\n", "\r\n").encode("ascii"))' $< $@
