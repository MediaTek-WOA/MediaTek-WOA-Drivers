# From the repository root: make rothko [ROTHKO_KITS=/path/to/nuget-26100.6584]
# The NuGet directory contains microsoft.windows.wdk.arm64 and microsoft.windows.sdk.cpp.
ROTHKO_KITS ?= /mnt/win/D盘/漏洞/yunluoWOA/.toolchains/nuget-26100.6584
ROTHKO_MSLINK ?= /mnt/win/Win11C盘/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC/14.44.35207/bin/Hostx64/arm64/link.exe
RT_WDK := $(ROTHKO_KITS)/microsoft.windows.wdk.arm64/c
RT_SHARED := $(ROTHKO_KITS)/microsoft.windows.sdk.cpp/c/Include/10.0.26100.0/shared
RT_KM := $(RT_WDK)/Include/10.0.26100.0/km
RT_WDF := $(RT_WDK)/Include/wdf/kmdf/1.15
RT_LIB := $(RT_WDK)/Lib/10.0.26100.0/km/ARM64
RT_WDFLIB := $(RT_WDK)/Lib/wdf/kmdf/ARM64/1.15
RT_LIB_W := $(shell winepath -w "$(RT_LIB)")
RT_WDFLIB_W := $(shell winepath -w "$(RT_WDFLIB)")
RT_SRC := devices/xiaomi/rothko/goodix/windows
RT_HID := devices/xiaomi/yunluo/nt36523/hid
RT_OBJ := $(OUTDIR)/rothkotouch-obj
RT_OBJS := $(addprefix $(RT_OBJ)/,rothkotouch.obj yt_hid_report.obj yt_touch_session.obj)
RT_CFLAGS := --target=aarch64-pc-windows-msvc -std=c11 -ffreestanding -O2 -Wall -Wextra \
             -fms-extensions -fms-compatibility -fms-compatibility-version=19.44 \
             -fstack-protector-strong -mno-red-zone -D_ARM64_ -D_KERNEL_MODE \
             -DNTDDI_VERSION=0x0A000008 -D_WIN32_WINNT=0x0A00 -DWINVER=0x0A00 \
             -DKMDF_VERSION_MAJOR=1 -DKMDF_VERSION_MINOR=15 -I$(RT_HID) \
             -ivfsoverlay $(RT_OBJ)/wdk.json -isystem "$(RT_KM)" -isystem "$(RT_KM)/crt" \
             -isystem "$(RT_WDF)" -isystem "$(RT_SHARED)"

.PHONY: rothko
rothko: $(OUTDIR)/rothkotouch.sys $(OUTDIR)/rothkotouch.inf

$(RT_OBJ)/wdk.json: $(RT_SRC)/wdk_vfs.py $(RT_SRC)/rothkotouch.mk | $(OUTDIR)
	mkdir -p $(RT_OBJ)
	python3 -I $< "$(RT_KM)" "$(RT_WDF)" "$(RT_SHARED)" > $@.tmp
	mv $@.tmp $@

$(RT_OBJ)/rothkotouch.obj: $(RT_SRC)/rothkotouch.c $(RT_SRC)/../core/rt_core.h
$(RT_OBJ)/yt_hid_report.obj: $(RT_HID)/yt_hid_report.c
$(RT_OBJ)/yt_touch_session.obj: $(RT_HID)/yt_touch_session.c
$(RT_OBJS): $(RT_OBJ)/wdk.json
	$(CC) $(RT_CFLAGS) -MMD -MF $@.d -c $(filter %.c,$^) -o $@
-include $(RT_OBJS:%=%.d)

$(OUTDIR)/rothkotouch.sys: $(RT_OBJS)
	wine "$(ROTHKO_MSLINK)" /NOLOGO /MACHINE:ARM64 /DRIVER \
	    /SUBSYSTEM:NATIVE,10.0 /OSVERSION:10.0 /ENTRY:FxDriverEntry \
	    /NODEFAULTLIB /DYNAMICBASE /NXCOMPAT /OPT:REF /OPT:ICF /INCREMENTAL:NO /RELEASE \
	    /OUT:$@ $^ \
	    /LIBPATH:"$(RT_LIB_W)" /LIBPATH:"$(RT_WDFLIB_W)" \
	    wdfdriverentry.lib wdfldr.lib ntoskrnl.lib hal.lib bufferoverflowfastfailk.lib

$(OUTDIR)/rothkotouch.inf: $(RT_SRC)/rothkotouch.inf | $(OUTDIR)
	cp $< $@
