# MT6989 (rothko) UFS Storport miniport, ported from yuechu MT6895.
ROTHKO_KITS ?= /mnt/win/D盘/漏洞/yunluoWOA/.toolchains/nuget-26100.6584
ROTHKO_MSLINK ?= /mnt/win/Win11C盘/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/VC/Tools/MSVC/14.44.35207/bin/Hostx64/arm64/link.exe
ROTHKO_WDK := $(ROTHKO_KITS)/microsoft.windows.wdk.arm64/c
ROTHKO_KM := $(ROTHKO_WDK)/Include/10.0.26100.0/km
ROTHKO_UFS_LIB := $(ROTHKO_WDK)/Lib/10.0.26100.0/km/ARM64
ROTHKO_UFS_LIB_W := $(shell winepath -w "$(ROTHKO_UFS_LIB)")
ROTHKO_UFS_SRC := soc/mt6989/mtkufs
ROTHKO_UFS_OUT := $(OUTDIR)/rothko-ufs

.PHONY: rothko-ufs
rothko: $(ROTHKO_UFS_OUT)/mtkufs.sys $(ROTHKO_UFS_OUT)/mtkufs.inf
rothko-ufs: $(ROTHKO_UFS_OUT)/mtkufs.sys $(ROTHKO_UFS_OUT)/mtkufs.inf

$(ROTHKO_UFS_OUT)/mtkufs.obj: $(ROTHKO_UFS_SRC)/mtkufs.c common/include/win_wdm.h | $(OUTDIR)
	mkdir -p $(ROTHKO_UFS_OUT)
	$(CC) $(CFLAGS) -Icommon/include -isystem "$(ROTHKO_KM)" -c $< -o $@

$(ROTHKO_UFS_OUT)/mtkufs.sys: $(ROTHKO_UFS_OUT)/mtkufs.obj
	wine "$(ROTHKO_MSLINK)" /NOLOGO /MACHINE:ARM64 /DRIVER \
	    /SUBSYSTEM:NATIVE,10.0 /OSVERSION:10.0 /ENTRY:DriverEntry \
	    /NODEFAULTLIB /DYNAMICBASE /NXCOMPAT /OPT:REF /OPT:ICF /INCREMENTAL:NO /RELEASE \
	    /OUT:$@ $^ /LIBPATH:"$(ROTHKO_UFS_LIB_W)" storport.lib ntoskrnl.lib

$(ROTHKO_UFS_OUT)/mtkufs.inf: $(ROTHKO_UFS_SRC)/mtkufs.inf | $(OUTDIR)
	mkdir -p $(ROTHKO_UFS_OUT)
	cp $< $@
