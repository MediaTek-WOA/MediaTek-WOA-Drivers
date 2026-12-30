# SPDX-License-Identifier: BSD-2-Clause-Patent
# From MediaTek-WOA-Drivers: make -f devices/xiaomi/yunluo/connectivity/Makefile all test KITS=...
# Relocatable KMDF component only. No DriverEntry, INF, linker or package.
SRC := devices/xiaomi/yunluo/connectivity
OUT := build/yunluo-connectivity
CLANG ?= clang
LLI ?= lli
KVER := 10.0.26100.0
WDK := $(KITS)/microsoft.windows.wdk.arm64/c
KM := $(WDK)/Include/$(KVER)/km
WDF := $(WDK)/Include/wdf/kmdf/1.15
SHARED := $(KITS)/microsoft.windows.sdk.cpp/c/Include/$(KVER)/shared
COMMON := -std=c11 -Wall -Wextra -Werror -O2
ARM := --target=aarch64-pc-windows-msvc -ffreestanding -fms-extensions \
       -fms-compatibility -fms-compatibility-version=19.44 -mno-red-zone \
       -fstack-protector-strong -funwind-tables -D_ARM64_ -D_KERNEL_MODE \
       -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
       -DKMDF_VERSION_MAJOR=1 -DKMDF_VERSION_MINOR=15 -ivfsoverlay $(OUT)/wdk.json \
       -isystem "$(KM)" -isystem "$(KM)/crt" -isystem "$(WDF)" -isystem "$(SHARED)"
HEADERS := $(SRC)/transport.h $(SRC)/btif.h $(SRC)/kmdf.h
OBJS := $(OUT)/transport.obj $(OUT)/btif.obj $(OUT)/kmdf.obj
export TMPDIR := $(abspath $(OUT))

.PHONY: all test
all: $(OBJS)

$(OUT):
	mkdir -p $@

# Case-insensitive includes on Linux without editing/copying the NuGet kit
# or running a helper script from another driver.
$(OUT)/wdk.json: $(SRC)/Makefile | $(OUT)
	@test -n "$(KITS)" && test -f "$(KM)/bthxddi.h" && test -f "$(WDF)/wdf.h" && test -d "$(SHARED)"
	python3 -I -c 'import json,os,sys; json.dump({"version":0,"case-sensitive":False,"roots":[{"type":"directory","name":d,"contents":[{"type":"file","name":f,"external-contents":os.path.join(d,f)} for f in files]} for p in sys.argv[1:] for d,_,files in os.walk(os.path.abspath(p))]},sys.stdout)' "$(KM)" "$(WDF)" "$(SHARED)" > $@.tmp
	mv $@.tmp $@

$(OUT)/%.obj: $(SRC)/%.c $(HEADERS) $(OUT)/wdk.json
	$(CLANG) $(COMMON) $(ARM) -c $< -o $@

# Execute the very same protocol and PIO code as LLVM IR, no host or PE link.
$(OUT)/test.bc: $(SRC)/test.c $(SRC)/transport.c $(SRC)/btif.c $(HEADERS) $(SRC)/Makefile | $(OUT)
	$(CLANG) $(COMMON) -fsanitize=undefined,bounds -fsanitize-trap=all -emit-llvm -c $< -o $@

test: $(OUT)/test.bc
	$(LLI) $<
