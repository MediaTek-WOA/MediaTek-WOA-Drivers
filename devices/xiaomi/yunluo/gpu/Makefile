# Run from the driver repository root: make -f devices/xiaomi/yunluo/gpu/Makefile [test]
SRC := devices/xiaomi/yunluo/gpu
OUT := build/yunluo-gpu
OBJ := build/yunluo-gpu-obj
TOOLS := devices/xiaomi/rothko/goodix/windows
VFS := $(TOOLS)/wdk_vfs.py
# KITS and MSLINK may be supplied by the environment or command line. Read
# only the two literal defaults from the existing recipe; never run its rules.
kit_default = $(strip $(shell grep -m1 '^ROTHKO_$(1) ?=' $(TOOLS)/rothkotouch.mk | cut -d= -f2-))
KITS ?= $(or $(ROTHKO_KITS),$(call kit_default,KITS))
MSLINK ?= $(or $(ROTHKO_MSLINK),$(call kit_default,MSLINK))
WDK := $(KITS)/microsoft.windows.wdk.arm64/c
KM := $(WDK)/Include/10.0.26100.0/km
KSH := $(WDK)/Include/10.0.26100.0/shared
SH := $(KITS)/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0/shared
LIB := $(WDK)/Lib/10.0.26100.0/km/ARM64
CLANG ?= clang
HOSTCC ?= cc
OBJS := $(OBJ)/driver.obj $(OBJ)/vidpn.obj $(OBJ)/scanout.obj
# NTDDI_WIN10_VB (build 19041), DXGKDDI_INTERFACE_VERSION_WIN8 (WDDM 1.2 DOD).
FLAGS := --target=aarch64-pc-windows-msvc -std=c11 -O2 -Wall -Wextra -Werror \
         -ffreestanding -fms-extensions -fms-compatibility -fms-compatibility-version=19.44 \
         -fstack-protector-strong -mno-red-zone -mgeneral-regs-only -D_ARM64_ -D_KERNEL_MODE \
         -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
         -DDXGKDDI_INTERFACE_VERSION=0x300E -ivfsoverlay $(OBJ)/wdk.json \
         -isystem "$(KM)" -isystem "$(KM)/crt" -isystem "$(KSH)" -isystem "$(SH)"

.PHONY: all test
all: $(OUT)/yunluodod.sys $(OUT)/yunluodod.inf

$(OBJ) $(OUT):
	mkdir -p $@

$(OBJ)/wdk.json: $(VFS) $(SRC)/Makefile | $(OBJ)
	python3 -I $< "$(KM)" "$(KSH)" "$(SH)" > $@.tmp
	mv $@.tmp $@

$(OBJ)/%.obj: $(SRC)/%.c $(OBJ)/wdk.json
	$(CLANG) $(FLAGS) -MMD -MF $@.d -c $< -o $@
-include $(OBJS:%=%.d)

$(OUT)/yunluodod.sys: $(OBJS) | $(OUT)
	test -f "$(MSLINK)" && test "$$(basename "$(MSLINK)")" = link.exe
	wine "$(MSLINK)" /NOLOGO /MACHINE:ARM64 /DRIVER /SUBSYSTEM:NATIVE,10.0 \
	    /OSVERSION:10.0 /ENTRY:GsDriverEntry /NODEFAULTLIB /INCREMENTAL:NO \
	    /DYNAMICBASE /NXCOMPAT /OPT:REF /OPT:ICF /RELEASE /OUT:$@ $^ \
	    /LIBPATH:"$$(winepath -w '$(LIB)')" displib.lib ntoskrnl.lib hal.lib bufferoverflowfastfailk.lib libcntpr.lib

$(OUT)/yunluodod.inf: $(SRC)/yunluodod.inf | $(OUT)
	python3 -I -c 'import pathlib,sys; pathlib.Path(sys.argv[2]).write_bytes(pathlib.Path(sys.argv[1]).read_text().replace("\n", "\r\n").encode("ascii"))' $< $@

$(OBJ)/test_scanout: $(SRC)/test_scanout.c $(SRC)/scanout.c $(SRC)/scanout.h $(SRC)/Makefile | $(OBJ)
	$(HOSTCC) -std=c11 -Wall -Wextra -Werror -O2 -g $(HOSTFLAGS) $(filter %.c,$^) -o $@

test: $(OBJ)/test_scanout
	$<
