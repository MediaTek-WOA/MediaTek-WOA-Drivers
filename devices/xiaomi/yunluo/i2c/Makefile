# SPDX-License-Identifier: BSD-2-Clause-Patent
# From driver repository root: make -f devices/xiaomi/yunluo/i2c/Makefile all test
# KITS: WDK/SDK NuGet root; MSLINK: Microsoft Hostx64/arm64/link.exe.
SRC := devices/xiaomi/yunluo/i2c
OUT := build/yunluo-i2c
OBJ := build/yunluo-i2c-obj
WDK := $(KITS)/microsoft.windows.wdk.arm64/c
SHARED := $(KITS)/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0/shared
KM := $(WDK)/Include/10.0.26100.0/km
WDF := $(WDK)/Include/wdf/kmdf/1.15
LIB := $(WDK)/Lib/10.0.26100.0/km/ARM64
WDFLIB := $(WDK)/Lib/wdf/kmdf/ARM64/1.15
INCLUDES := $(KM) $(KM)/crt $(KM)/spb/1.1 $(WDF) $(SHARED) $(WDK)/Include/10.0.26100.0/shared
CLANG ?= clang
FLAGS := --target=aarch64-pc-windows-msvc -std=c11 -ffreestanding -O2 -Wall -Wextra -Werror \
         -fms-extensions -fms-compatibility -fms-compatibility-version=19.44 \
         -fstack-protector-strong -funwind-tables -mno-red-zone -D_ARM64_ -D_KERNEL_MODE \
         -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
         -DKMDF_VERSION_MAJOR=1 -DKMDF_VERSION_MINOR=15 -ivfsoverlay $(OBJ)/wdk.json \
         $(foreach dir,$(INCLUDES),-isystem "$(dir)")

.PHONY: all test
all: $(OUT)/yunluo_i2c.sys $(OUT)/yunluo_i2c.inf

test: $(OBJ)/test
	$<

$(OBJ) $(OUT):
	mkdir -p $@

$(OBJ)/test: $(SRC)/test.c $(SRC)/controller.h $(SRC)/Makefile | $(OBJ)
	TMPDIR=$(abspath $(OBJ)) $(CC) -std=c11 -Wall -Wextra -Werror -O2 $< -o $@

# Handle mixed-case WDK includes without changing the kits or other devices.
$(OBJ)/wdk.json: $(SRC)/Makefile | $(OBJ)
	@test -n "$(KITS)" || { printf 'Set KITS to the WDK/SDK NuGet root\n'; exit 1; }
	python3 -I -c 'import json,pathlib,sys; print(json.dumps({"version":0,"case-sensitive":False,"roots":[{"type":"directory","name":str(d),"contents":[{"type":"file","name":p.name,"external-contents":str(p)} for p in d.iterdir() if p.is_file()]} for d in map(pathlib.Path,sys.argv[1:])]}))' $(foreach dir,$(INCLUDES),"$(dir)") > $@.tmp
	mv $@.tmp $@

$(OBJ)/yunluo_i2c.obj: $(SRC)/yunluo_i2c.c $(SRC)/controller.h $(OBJ)/wdk.json
	TMPDIR=$(abspath $(OBJ)) $(CLANG) $(FLAGS) -c $< -o $@

$(OUT)/yunluo_i2c.sys: $(OBJ)/yunluo_i2c.obj | $(OUT)
	@test -f "$(MSLINK)" && test "$$(basename '$(MSLINK)')" = link.exe || { printf 'Set MSLINK to Microsoft ARM64 link.exe\n'; exit 1; }
	wine "$(MSLINK)" /nologo /machine:arm64 /driver /subsystem:native,10.0 /osversion:10.0 \
	    /entry:FxDriverEntry /nodefaultlib /dynamicbase /nxcompat /release /opt:ref /opt:icf /incremental:no \
	    /out:$@ /implib:$(OBJ)/yunluo_i2c.lib $< /libpath:"$$(winepath -w '$(LIB)')" \
	    /libpath:"$$(winepath -w '$(WDFLIB)')" /libpath:"$$(winepath -w '$(LIB)/spb/1.1')" \
	    spbcxstubs.lib wdfdriverentry.lib wdfldr.lib ntoskrnl.lib hal.lib bufferoverflowfastfailk.lib

$(OUT)/yunluo_i2c.inf: $(SRC)/yunluo_i2c.inf | $(OUT)
	python3 -I -c 'import pathlib,sys; pathlib.Path(sys.argv[2]).write_bytes(pathlib.Path(sys.argv[1]).read_text().replace("\n", "\r\n").encode("ascii"))' $< $@
