# SPDX-License-Identifier: BSD-2-Clause
# Copyright (c) 2026 The Blueberry Pie OS Authors
# Usage: make [PIE_SDK=SDK] [PIETOOLCHAIN=DIR] [O=DIR] all
#        make install DESTDIR=DIR [O=DIR]
.DEFAULT_GOAL := all
PIETOOLCHAIN ?= /usr/lib/pietoolchain
CC := $(PIETOOLCHAIN)/toolchain/bin/clang
NM ?= $(PIETOOLCHAIN)/toolchain/prefix/bin/aarch64-apple-darwin-nm
PIE_SDK ?= $(PIETOOLCHAIN)/toolchain/sdk/MacOSX.platform/Developer/SDKs/MacOSX.sdk
PIE_SDKROOT ?= $(PIE_SDK)
PIEGFX_INCLUDE ?= $(PIE_SDKROOT)/usr/include/PIEGfx
IOSURFACE_INCLUDE ?= $(PIE_SDKROOT)/usr/include
IOSURFACE_FRAMEWORKS ?= $(PIE_SDKROOT)/System/Library/Frameworks
IOSURFACE_LIB ?= -framework IOSurface
O ?= .
BUILD := $(O)/build
OBJ := $(BUILD)/obj
DAEMON := $(O)/pie-gpud
GPUCTL := $(O)/tools/pie-gpuctl
LINKER := $(O)/pie-gpud-link
DISPLAYTEST := $(O)/pie-gpud-displaytest
GPUTEST := $(O)/pie-gpud-gputest
GPUPLANES := $(O)/gpud-planes
CLIENTS := $(DISPLAYTEST) $(GPUTEST) $(GPUPLANES)
BINARIES := $(DAEMON) $(GPUCTL) $(LINKER) $(CLIENTS)
FIXTURES := tools/test-display.sh tools/test-services.sh tools/service-startup.sh
EXPORTS := platform/pie-gpud.exports
PUBLIC_HEADERS := $(wildcard include/pie/*.h)
LAUNCHD_PLIST := launchd/com.blueberrypieos.system.gpud.plist
include sources.mk
TARGET := -arch arm64 -mcpu=generic -mmacosx-version-min=26.0
CFLAGS ?= $(TARGET) -O2 -g
LDFLAGS ?= $(TARGET)
COMMON := $(CFLAGS) -fno-omit-frame-pointer
LINK_FLAGS := $(LDFLAGS) -isysroot $(PIE_SDKROOT) -F$(IOSURFACE_FRAMEWORKS)
GPUD_FLAGS := -isysroot $(PIE_SDKROOT) -std=gnu11 -Wall -Wextra -Werror -Iinclude -I$(PIEGFX_INCLUDE) -I$(IOSURFACE_INCLUDE) -F$(IOSURFACE_FRAMEWORKS)
HEADERS := $(shell find include -type f)
D_OBJS := $(addprefix $(OBJ)/,$(GPUD_SRCS:.c=.o))

all: $(BUILD)/display-layout.o $(BUILD)/gpu-layout.o $(BUILD)/driver-layout.o $(BINARIES) check-symbols check-client-symbols check-exports

$(D_OBJS): $(OBJ)/%.o: %.c $(HEADERS) $(PIEGFX_INCLUDE)/PIEGfx.h $(PIEGFX_INCLUDE)/PIEVOP2.h $(PIEGFX_INCLUDE)/PIEGfxHVS.h Makefile
	@test -n "$(PIE_SDKROOT)" || { echo 'Set PIE_SDKROOT to the PIE SDK.' >&2; exit 1; }
	@mkdir -p $(dir $@)
	$(CC) $(COMMON) $(GPUD_FLAGS) -MMD -MP -c $< -o $@

$(DAEMON): $(D_OBJS) $(EXPORTS) sources.mk Makefile
	$(CC) $(LINK_FLAGS) $(filter %.o,$^) -Wl,-dead_strip -Wl,-exported_symbols_list,$(EXPORTS) -framework IOKit -framework CoreFoundation $(IOSURFACE_LIB) -o $@

$(BUILD)/link.c: $(EXPORTS) Makefile
	@mkdir -p $(BUILD)
	sed -n 's/^_\(gpud_[a-z0-9_]*\)$$/void \1(void) {}/p' $(EXPORTS) > $@
	echo 'int main(void) { return 1; }' >> $@

$(LINKER): $(BUILD)/link.c $(EXPORTS)
	$(CC) $(LINK_FLAGS) $< -Wl,-exported_symbols_list,$(EXPORTS) -o $@

check-exports: $(DAEMON) $(LINKER)
	python3 tools/check-exports.py --header include/pie/gpud_platform.h --exports $(EXPORTS) --nm $(NM) --binary $(DAEMON)
	python3 tools/check-exports.py --header include/pie/gpud_platform.h --exports $(EXPORTS) --nm $(NM) --binary $(LINKER)

$(BUILD)/symbol-clash.o: tests/symbol-clash.c Makefile
	@mkdir -p $(BUILD)
	$(CC) $(COMMON) -nostdinc -ffreestanding -fno-builtin -c $< -o $@

check-symbols: $(DAEMON) $(BUILD)/symbol-clash.o
	python3 tools/check-symbols.py --sdk $(PIE_SDKROOT) --binary $(DAEMON) --obj $(OBJ)
	@if python3 tools/check-symbols.py --sdk $(PIE_SDKROOT) --binary $(BUILD)/symbol-clash.o --obj $(OBJ) > $(BUILD)/symbol-clash.log 2>&1; then echo 'symbol collision probe was accepted' >&2; exit 1; fi
	@grep -qx 'libSystem symbol clashes: _strcpy' $(BUILD)/symbol-clash.log
	@echo 'symbols: collision refusal passed'

$(BUILD)/display-layout.o: tests/display-layout.c include/pie/gpud_display.h Makefile
	@mkdir -p $(BUILD)
	$(CC) $(COMMON) $(GPUD_FLAGS) -c $< -o $@

$(BUILD)/gpu-layout.o: tests/gpu-layout.c include/pie/gpud_gpu.h Makefile
	@mkdir -p $(BUILD)
	$(CC) $(COMMON) $(GPUD_FLAGS) -c $< -o $@

$(BUILD)/driver-layout.o: tests/driver-layout.c include/pie/gpud_driver.h include/pie/gpud_platform.h Makefile
	@mkdir -p $(BUILD)
	$(CC) $(COMMON) $(GPUD_FLAGS) -c $< -o $@

$(OBJ)/tools/pie-gpuctl.o: tools/pie-gpuctl.c client/display_ipc.h include/pie/gpud_client_death.h include/pie/gpud_display.h include/pie/gpud_gpu.h include/gpud_settings.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(COMMON) $(GPUD_FLAGS) -MMD -MP -c $< -o $@

$(GPUCTL): $(OBJ)/tools/pie-gpuctl.o
	@mkdir -p $(dir $@)
	$(CC) $(LINK_FLAGS) $^ -framework IOKit -o $@

$(OBJ)/client/displaytest.o: client/displaytest.c client/gpud-planes.c client/fence_ipc.h client/display_ipc.h include/pie/gpud_display.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(COMMON) $(GPUD_FLAGS) -Iclient -MMD -MP -c $< -o $@

$(DISPLAYTEST): $(OBJ)/client/displaytest.o
	$(CC) $(LINK_FLAGS) $^ $(IOSURFACE_LIB) -framework IOKit -framework CoreFoundation -o $@

$(OBJ)/client/gputest.o: client/gputest.c client/gpu_jobs.h client/panfrost_jobs.h include/pie/gpud_client_death.h client/fence_ipc.h include/pie/gpud_gpu.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(COMMON) $(GPUD_FLAGS) -Iclient -MMD -MP -c $< -o $@

$(GPUTEST): $(OBJ)/client/gputest.o
	$(CC) $(LINK_FLAGS) $^ $(IOSURFACE_LIB) -framework IOKit -framework CoreFoundation -o $@

$(OBJ)/client/gpud-planes.o: client/gpud-planes.c client/display_ipc.h include/gpud_scanout.h include/pie/gpud_display.h Makefile
	@mkdir -p $(dir $@)
	$(CC) $(COMMON) $(GPUD_FLAGS) -Iclient -MMD -MP -c $< -o $@

$(GPUPLANES): $(OBJ)/client/gpud-planes.o
	$(CC) $(LINK_FLAGS) $^ $(IOSURFACE_LIB) -framework IOKit -framework CoreFoundation -o $@

check-client-symbols: $(GPUCTL) $(CLIENTS)
	python3 tools/check-symbols.py --sdk $(PIE_SDKROOT) --binary $(GPUCTL) --obj $(OBJ)/tools
	python3 tools/check-symbols.py --sdk $(PIE_SDKROOT) --binary $(DISPLAYTEST) --obj $(OBJ)/client
	python3 tools/check-symbols.py --sdk $(PIE_SDKROOT) --binary $(GPUTEST) --obj $(OBJ)/client
	python3 tools/check-symbols.py --sdk $(PIE_SDKROOT) --binary $(GPUPLANES) --obj $(OBJ)/client

install: all
	install -d $(DESTDIR)/usr/sbin $(DESTDIR)/System/Library/LaunchDaemons $(DESTDIR)/usr/lib/pie-gpud/drivers $(DESTDIR)/usr/include/pie
	install -m 755 $(DAEMON) $(GPUCTL) $(DESTDIR)/usr/sbin/
	install -m 644 $(LAUNCHD_PLIST) $(DESTDIR)/System/Library/LaunchDaemons/
	install -m 755 $(LINKER) $(DESTDIR)/usr/lib/pie-gpud/
	install -m 644 $(PUBLIC_HEADERS) $(DESTDIR)/usr/include/pie/
	install -d $(DESTDIR)/usr/share/piedisplay
	install -m 755 tools/check-symbols.py $(DESTDIR)/usr/share/piedisplay/
	install -m 644 tests/symbol-clash.c $(DESTDIR)/usr/share/piedisplay/
	install -d $(DESTDIR)/usr/bin $(DESTDIR)/usr/libexec/pie-gpud
	install -m 755 $(GPUPLANES) $(DESTDIR)/usr/bin/
	install -m 755 $(DISPLAYTEST) $(GPUTEST) $(FIXTURES) $(DESTDIR)/usr/libexec/pie-gpud/

clean:
	rm -rf $(BUILD) $(BINARIES)

-include $(D_OBJS:.o=.d) $(OBJ)/tools/pie-gpuctl.d $(OBJ)/client/displaytest.d $(OBJ)/client/gputest.d $(OBJ)/client/gpud-planes.d
.PHONY: all install check-symbols check-client-symbols check-exports clean
