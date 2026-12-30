# Native ARM64 runtime; this is not a Direct3D ICD.
USER := $(KITS)/microsoft.windows.sdk.cpp.arm64-user/c
UM := $(USER)/um/arm64
CRT := $(USER)/ucrt/arm64
VCDIR ?= $(shell dirname "$$(dirname "$$(dirname "$$(dirname '$(MSLINK)')")")")
VCINC := $(VCDIR)/include
VCLIB := $(VCDIR)/lib/arm64
KMT := $(V)/mali_wddm_kmt_c/mali_wddm_kmt.c
UFLAGS := --target=aarch64-pc-windows-msvc -std=c11 -O2 -fms-extensions -fms-compatibility \
  -fms-compatibility-version=19.44 -fstack-protector-strong -ffunction-sections -funwind-tables \
  -D_ARM64_ -D_WIN32_WINNT=0x0a00 -DNTDDI_VERSION=0x0a000008 -DDXGKDDI_INTERFACE_VERSION=0xC004 \
  -DD3D_UMD_INTERFACE_VERSION=0xC001 -D_MT -D_CRT_SECURE_NO_WARNINGS -I$(SRC) $(addprefix -I,$(INC)) \
  -ivfsoverlay $(OBJ)/sdk.json -isystem "$(VCINC)" -isystem "$(SDK)/ucrt" -isystem "$(SDK)/shared" -isystem "$(SDK)/um"
ULINK = wine "$(MSLINK)" /nologo /machine:arm64 /subsystem:console,10.0 /dynamicbase /nxcompat \
  /incremental:no /opt:ref /opt:icf /libpath:"$$(winepath -w '$(VCLIB)')" \
  /libpath:"$$(winepath -w '$(UM)')" /libpath:"$$(winepath -w '$(CRT)')" \
  libcmt.lib libvcruntime.lib libucrt.lib kernel32.lib gdi32.lib ntdll.lib user32.lib

all: $(OUT)/yunluo-jm.exe $(OUT)/yunluo-triangle.exe $(OUT)/yunluo-watch.exe

PIXEL_FXC := $(KITS)/microsoft.windows.sdk.cpp/c/bin/10.0.26100.0/x64/fxc.exe
PIXEL_HEADERS := $(addprefix $(OBJ)/pixels_,$(addsuffix .h,vs solid sampled fetched))
$(OBJ)/pixels_%.h: $(SRC)/pixels.hlsl | $(OBJ)
	wine "$(PIXEL_FXC)" /nologo /O3 /T $(if $(filter vs,$*),vs,ps)_4_0 /E $* /Vn pixel_$* /Fh $@ $<

$(OBJ)/pixels.obj: $(SRC)/pixels.c $(PIXEL_HEADERS) $(OBJ)/sdk.json $(V)/mali_wddm_diag_h/mali_wddm_diag.h
	$(CLANG) $(UFLAGS) -I$(OBJ) -Wall -Wextra -Werror -c $< -o $@

$(OUT)/yunluo-pixels.exe: $(OBJ)/pixels.obj | $(OUT)
	$(ULINK) /out:$@ $< d3d11.lib dxgi.lib

$(OBJ)/watch.obj: $(SRC)/watch.c $(SRC)/trace_contract.h $(OBJ)/sdk.json
	$(CLANG) $(UFLAGS) -Wall -Wextra -Werror -c $< -o $@

$(OUT)/yunluo-watch.exe: $(OBJ)/watch.obj | $(OUT)
	$(ULINK) /manifest:embed "/manifestuac:level='requireAdministrator' uiAccess='false'" /out:$@ $< cfgmgr32.lib advapi32.lib

test: test-valhall
.PHONY: test-valhall
test-valhall: $(OBJ)/test_valhall
	$<

$(OBJ)/test_valhall: $(SRC)/test_valhall.c $(SRC)/valhall.h | $(OBJ)
	$(CC) -std=c11 -Wall -Wextra -Werror -O2 $< -o $@

$(OBJ)/sdk.json: devices/xiaomi/rothko/goodix/windows/wdk_vfs.py $(SRC)/kmt.mk | $(OBJ)
	python3 -I $< "$(VCINC)" "$(SDK)/um" "$(SDK)/shared" "$(SDK)/ucrt" >$@.tmp
	mv $@.tmp $@

$(OBJ)/kmt.obj: $(KMT) $(OBJ)/sdk.json
	$(CLANG) $(UFLAGS) -MMD -MF $@.d -c $< -o $@

$(OBJ)/verify.obj $(OBJ)/renderer.obj $(OBJ)/triangle.obj: $(OBJ)/%.obj: $(SRC)/%.c $(OBJ)/sdk.json
	$(CLANG) $(UFLAGS) -Wall -Wextra -Werror -MMD -MF $@.d -c $< -o $@
-include $(OBJ)/kmt.obj.d $(OBJ)/verify.obj.d $(OBJ)/renderer.obj.d $(OBJ)/triangle.obj.d

$(OUT)/yunluo-kmt.dll: $(OBJ)/kmt.obj $(OBJ)/renderer.obj $(SRC)/kmt.def | $(OUT)
	$(ULINK) /dll /def:$(SRC)/kmt.def /implib:$(OBJ)/yunluo-kmt.lib /out:$@ $(filter %.obj,$^)

$(OUT)/yunluo-triangle.exe: $(OBJ)/triangle.obj $(OUT)/yunluo-kmt.dll | $(OUT)
	$(ULINK) /out:$@ $< $(OBJ)/yunluo-kmt.lib

$(OUT)/yunluo-jm.exe: $(OBJ)/verify.obj $(OUT)/yunluo-kmt.dll | $(OUT)
	$(ULINK) /out:$@ $< $(OBJ)/yunluo-kmt.lib
