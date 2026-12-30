# Build Windows 11 ARM64 native kernel drivers (.sys) for MediaTek-WOA
# Layout:
#   common/include/   - shared WDM headers
#   soc/<soc>/        - SoC-shared drivers (e.g. mt6895: mtkufs, mtkkeys)
#   devices/<vendor>/<device>/ - device-specific drivers (e.g. xiaomi/yuechu: syna3907, mtkbat)

CC      := clang
LD      := lld-link
LIBDIR  ?= /home/mytiantian/Mu-Silicium-backups/windrv-tools/libs
OUTDIR  := build

CFLAGS  := --target=aarch64-pc-windows-msvc \
           -std=c11 -O2 -Wall -Wextra -Wno-unused-parameter -Wno-microsoft-anon-tag \
           -ffreestanding -fno-stack-protector -fno-builtin \
           -mno-red-zone -fms-extensions -fms-compatibility \
           -Icommon/include

LDFLAGS := /machine:arm64 /subsystem:native,10.00 /osversion:10.00 /driver:wdm \
           /entry:DriverEntry /nodefaultlib /tsaware:no /fixed:no /dynamicbase \
           /base:0x140000000 /opt:ref /opt:icf /incremental:no /integritycheck:no

all: mt6895 yuechu rubens

mt6895: $(OUTDIR)/mtkufs.sys $(OUTDIR)/mtkkeys.sys $(OUTDIR)/mtkmali.sys $(OUTDIR)/mtkmali_test.exe
yuechu: $(OUTDIR)/syna3907.sys $(OUTDIR)/mtkbat.sys $(OUTDIR)/mtkbl.sys $(OUTDIR)/mtkbl.exe
rubens: $(OUTDIR)/rubens/mtkbat.sys $(OUTDIR)/rubens/mtkkeys.sys $(OUTDIR)/rubens/stfts.sys

# Opt-in KMDF target, with its own WDK compiler and linker settings.
include devices/xiaomi/rothko/goodix/windows/rothkotouch.mk
include soc/mt6989/mtkufs/mtkufs.mk

$(OUTDIR):
	mkdir -p $(OUTDIR)

$(OUTDIR)/rubens:
	mkdir -p $(OUTDIR)/rubens

$(OUTDIR)/mtkufs.obj: soc/mt6895/mtkufs/mtkufs.c common/include/win_wdm.h | $(OUTDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/mtkufs.sys: $(OUTDIR)/mtkufs.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/storport.lib $(LIBDIR)/ntoskrnl.lib /out:$@

$(OUTDIR)/mtkkeys.obj: soc/mt6895/mtkkeys/mtkkeys.c common/include/win_wdm.h | $(OUTDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/mtkkeys.sys: $(OUTDIR)/mtkkeys.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/hidclass.lib $(LIBDIR)/ntoskrnl.lib /out:$@

$(OUTDIR)/mtkmali.obj: soc/mt6895/mtkmali/mtkmali.c soc/mt6895/mtkmali/mtkmali_uapi.h common/include/win_wdm.h | $(OUTDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/mtkmali.sys: $(OUTDIR)/mtkmali.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/ntoskrnl.lib /out:$@

$(OUTDIR)/kernel32.lib: soc/mt6895/mtkmali/mtkmali_test.def | $(OUTDIR)
	llvm-dlltool -m arm64 -k -d $< -l $@

$(OUTDIR)/mtkmali_test.obj: soc/mt6895/mtkmali/mtkmali_test.c soc/mt6895/mtkmali/mtkmali_uapi.h | $(OUTDIR)
	clang --target=aarch64-pc-windows-msvc -std=c11 -O2 -Wall -Wextra \
	      -ffreestanding -fno-stack-protector -fno-builtin -mno-red-zone \
	      -c $< -o $@

$(OUTDIR)/mtkmali_test.exe: $(OUTDIR)/mtkmali_test.obj $(OUTDIR)/kernel32.lib
	lld-link /machine:arm64 /subsystem:console /entry:mainCRTStartup /nodefaultlib \
	         /out:$@ $< $(OUTDIR)/kernel32.lib

$(OUTDIR)/syna3907.obj: devices/xiaomi/yuechu/syna3907/syna3907.c common/include/win_wdm.h | $(OUTDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/syna3907.sys: $(OUTDIR)/syna3907.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/hidclass.lib $(LIBDIR)/ntoskrnl.lib /out:$@

$(OUTDIR)/mtkbat.obj: devices/xiaomi/yuechu/mtkbat/mtkbat.c common/include/win_wdm.h | $(OUTDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/mtkbat.sys: $(OUTDIR)/mtkbat.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/battc.lib $(LIBDIR)/ntoskrnl.lib /out:$@

$(OUTDIR)/mtkbl.obj: devices/xiaomi/yuechu/mtkbl/mtkbl.c devices/xiaomi/yuechu/mtkbl/mtkbl_uapi.h common/include/win_wdm.h | $(OUTDIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/mtkbl.sys: $(OUTDIR)/mtkbl.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/ntoskrnl.lib /out:$@

$(OUTDIR)/mtkbl_kernel32.lib: devices/xiaomi/yuechu/mtkbl/mtkbl_cli.def | $(OUTDIR)
	llvm-dlltool -m arm64 -k -d $< -l $@

$(OUTDIR)/mtkbl_cli.obj: devices/xiaomi/yuechu/mtkbl/mtkbl_cli.c devices/xiaomi/yuechu/mtkbl/mtkbl_uapi.h | $(OUTDIR)
	clang --target=aarch64-pc-windows-msvc -std=c11 -O2 -Wall -Wextra \
	      -ffreestanding -fno-stack-protector -fno-builtin -mno-red-zone \
	      -c $< -o $@

$(OUTDIR)/mtkbl.exe: $(OUTDIR)/mtkbl_cli.obj $(OUTDIR)/mtkbl_kernel32.lib
	lld-link /machine:arm64 /subsystem:console /entry:mainCRTStartup /nodefaultlib \
	         /out:$@ $< $(OUTDIR)/mtkbl_kernel32.lib

$(OUTDIR)/rubens/mtkbat.obj: devices/xiaomi/rubens/mtkbat/mtkbat.c common/include/win_wdm.h | $(OUTDIR)/rubens
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/rubens/mtkbat.sys: $(OUTDIR)/rubens/mtkbat.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/battc.lib $(LIBDIR)/ntoskrnl.lib /out:$@

$(OUTDIR)/rubens/mtkkeys.obj: devices/xiaomi/rubens/mtkkeys/mtkkeys.c common/include/win_wdm.h | $(OUTDIR)/rubens
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/rubens/mtkkeys.sys: $(OUTDIR)/rubens/mtkkeys.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/hidclass.lib $(LIBDIR)/ntoskrnl.lib /out:$@

$(OUTDIR)/rubens/stfts.obj: devices/xiaomi/rubens/stfts/stfts.c common/include/win_wdm.h | $(OUTDIR)/rubens
	$(CC) $(CFLAGS) -c $< -o $@

$(OUTDIR)/rubens/stfts.sys: $(OUTDIR)/rubens/stfts.obj
	$(LD) $(LDFLAGS) $< $(LIBDIR)/hidclass.lib $(LIBDIR)/ntoskrnl.lib /out:$@

clean:
	rm -rf $(OUTDIR)

.PHONY: all mt6895 yuechu rubens clean
