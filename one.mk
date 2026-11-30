# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 Kerem Kilic (Ellic Studio)
# One Melodee on the Move (docs/ONE_MELODEE.md): melodee-sample's own app (its shell, pages and plug-in hosting,
# MS/src), the portable layers of its runtime (sample-base's surface/, dsp/, runtime/), ellic-core and JUCE, on
# the Move's drivers (src/drivers/) behind sample-base's headers, built for linux/arm64 in this repository's
# image (tools/Dockerfile: glibc 2.35, the newest the Move's firmware has; libstdc++ linked in).
#
#   make -f one.mk -j8 MS=<a melodee-sample checkout>    build/one/melodee
#
# Run from this repository's root: the app embeds its fonts and web bundle by paths under build/ (.incbin), so
# build/deps holds JUCE and Rubik (tools/dependencies.py) and melodee-sample's fonts and CLAP, copied from its
# checkout's build/deps (the revisions it pins).
MS ?= ../melodee-sample
OUT := build/one
OBJ := $(OUT)/obj
JUCE := build/deps/JUCE/modules
MELODEE_VERSION ?= move-dev
# The Move's CM4 is a Cortex-A72, ARMv8.0-A (Makefile: never the MPC Sample's A55).
ARCH := -mcpu=cortex-a72

CORE := $(MS)/core
include $(MS)/core/core.mk

HOSTING := $(JUCE)/juce_audio_processors_headless
LV2_SDK := $(HOSTING)/format_types/LV2_SDK
LV2_INCLUDES := $(addprefix -I$(LV2_SDK),/ /lv2 /serd /sord /sord/src /sratom /lilv /lilv/src)
FORMAT_FLAGS := -DJUCE_USE_MP3AUDIOFORMAT=1 -DJUCE_USE_WINDOWS_MEDIA_FORMAT=0 -DJUCE_USE_OPUS=0
PACKAGES := freetype2 fontconfig
DEFINES := -DJUCE_GLOBAL_MODULE_SETTINGS_INCLUDED=1 -DJUCE_STANDALONE_APPLICATION=1 -DJUCE_USE_CURL=0 \
    -DJUCE_WEB_BROWSER=0 -DNDEBUG -DJUCE_PLUGINHOST_VST3=1 -DJUCE_PLUGINHOST_LV2=1
# The Move's copies of sample-base's driver headers (src/drivers/include) are found first.
CPPFLAGS := -Isrc/drivers/include -Isrc -I$(MS)/src -I$(MS)/base/src -I$(JUCE) $(shell pkg-config --cflags $(PACKAGES)) \
    $(CORE_CPPFLAGS) -I$(HOSTING)/format_types/VST3_SDK -Ibuild/deps/clap/include -I$(MS)/sdk/melodee-screen -isystem build/deps/quickjs $(DEFINES)
CXXFLAGS := -std=c++17 -O2 $(ARCH) -pthread -MMD -MP
CFLAGS := -O2 $(ARCH) -MMD -MP
WARN := -w
# schwung_move_info is exported for Schwung's modules, which look for it in the process (src/app/module_host.cpp).
LDFLAGS := -static-libstdc++ -static-libgcc -Wl,--export-dynamic-symbol=schwung_move_info
LDLIBS := $(shell pkg-config --libs $(PACKAGES)) -ldl -pthread -lrt -lm

JUCE_CPP := $(JUCE)/juce_core/juce_core.cpp $(JUCE)/juce_core/juce_core_CompilationTime.cpp \
    $(JUCE)/juce_events/juce_events.cpp $(wildcard $(JUCE)/juce_graphics/*.cpp) \
    $(JUCE)/juce_audio_basics/juce_audio_basics.cpp $(JUCE)/juce_audio_formats/juce_audio_formats.cpp \
    $(HOSTING)/juce_audio_processors_headless.cpp $(HOSTING)/juce_audio_processors_headless_lv2_libs.cpp
JUCE_C := $(JUCE)/juce_core/juce_core_zlib.c $(filter-out %avx2.c %sse41.c,$(wildcard $(JUCE)/juce_graphics/*.c)) \
    $(JUCE)/juce_audio_formats/juce_audio_formats_flac_1.c $(JUCE)/juce_audio_formats/juce_audio_formats_flac_2.c \
    $(JUCE)/juce_audio_formats/juce_audio_formats_ogg.c
BASE_CPP := $(foreach l,surface dsp runtime,$(wildcard $(MS)/base/src/$(l)/*.cpp $(MS)/base/src/$(l)/*/*.cpp))
APP_CPP := $(wildcard $(MS)/src/*.cpp $(MS)/src/*/*.cpp $(MS)/src/*/*/*.cpp)
# sample-base's drivers that are plain Linux and need nothing of the MPC, compiled as they are (the power key is the
# Move's own: src/drivers/power_button.cpp).
BASE_DRIVERS := $(addprefix $(MS)/base/src/drivers/,platform.cpp codec_power.cpp)
# The Move's own: the SPI link and its pieces from melodee-move's runtime (src/move/), behind them.
MOVE_CPP := $(addprefix src/move/,spi_device.cpp spi_protocol.cpp lights.cpp display.cpp memory.cpp realtime.cpp power.cpp speech.cpp)
# The Move's hooks into melodee-sample's seams (src/hooks/: the device's voice, Schwung's modules as a plug-in kind),
# and melodee-move's pieces they use: the module host (src/app/module_host.*: Schwung's v2 API) and a module's pages
# by Schwung's own screen code (src/app/schwung_pages.*, canvas_page.*, schwung_display.*: QuickJS).
HOOK_CPP := $(wildcard src/hooks/*.cpp) $(addprefix src/app/,module_host.cpp schwung_pages.cpp canvas_page.cpp schwung_display.cpp)
# QuickJS (tools/dependencies.py), for those pages: built as its own Makefile builds it, with its std and os modules,
# as the shipped app's Makefile builds it.
QUICKJS := build/deps/quickjs
QUICKJS_C := $(addprefix $(QUICKJS)/,quickjs.c dtoa.c libregexp.c libunicode.c cutils.c quickjs-libc.c)
QUICKJS_CFLAGS := -O2 $(ARCH) -funsigned-char -fwrapv -D_GNU_SOURCE -DCONFIG_VERSION=\"2025-04-26\" -DNDEBUG -w
DRIVER_CPP := $(wildcard src/drivers/*.cpp) $(HOOK_CPP) $(MOVE_CPP) $(BASE_DRIVERS)

obj_of = $(OBJ)/$(subst /,_,$(subst ../,,$(basename $(1)))).o
OBJECTS := $(foreach f,$(JUCE_CPP) $(JUCE_C) $(BASE_CPP) $(APP_CPP) $(CORE_SOURCES) $(DRIVER_CPP) $(QUICKJS_C),$(call obj_of,$(f)))

.PHONY: all
all: $(OUT)/melodee $(OUT)/realtime-helper $(OUT)/fake-tts

# The tool's privileged helper (src/boot/heal.c), as the shipped tool's (Makefile): staged for Schwung's heal, which
# installs it as bin/heal; it gives the audio thread of bin/melodee-move beside it Move's own priority.
$(OUT)/realtime-helper: src/boot/heal.c
	@mkdir -p $(@D)
	$(CC) -O2 -Wall -Wextra -Werror $< -o $@
# Stand-ins for Schwung's modules (tests/fake_module, tests/fake_source, tests/fake_fx), for the simulated Move's plug-in kind check.
FAKE_MODULES := $(OUT)/modules/sound_generators/fake/dsp.so $(OUT)/modules/sound_generators/fake/module.json \
    $(OUT)/modules/sound_generators/fake-source/dsp.so $(OUT)/modules/sound_generators/fake-source/module.json \
    $(OUT)/modules/audio_fx/fake-fx/fake-fx.so $(OUT)/modules/audio_fx/fake-fx/module.json
all: $(FAKE_MODULES)
$(OUT)/modules/sound_generators/fake/dsp.so: tests/fake_module/dsp.c
	@mkdir -p $(@D)
	$(CC) -O2 -fPIC -shared -Wall -Wextra -Werror $< -o $@
$(OUT)/modules/sound_generators/fake/module.json: tests/fake_module/module.json
	@mkdir -p $(@D)
	cp $< $@
$(OUT)/modules/sound_generators/fake-source/dsp.so: tests/fake_module/dsp.c
	@mkdir -p $(@D)
	$(CC) -O2 -fPIC -shared -Wall -Wextra -Werror -DFAKE_SOURCE $< -o $@
$(OUT)/modules/sound_generators/fake-source/module.json: tests/fake_source/module.json
	@mkdir -p $(@D)
	cp $< $@
$(OUT)/modules/audio_fx/fake-fx/fake-fx.so: tests/fake_fx/fake-fx.c
	@mkdir -p $(@D)
	$(CC) -O2 -fPIC -shared -Wall -Wextra -Werror $< -o $@
$(OUT)/modules/audio_fx/fake-fx/module.json: tests/fake_fx/module.json
	@mkdir -p $(@D)
	cp $< $@
# A stand-in for Schwung's schwung-tts (tests/fake_tts), for the simulated Move's screen reader check.
$(OUT)/fake-tts: tests/fake_tts/fake-tts.cpp src/move/schwung_tts.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O2 -Isrc -Wall -Wextra -Werror $< -o $@ -lrt

$(OUT)/melodee: $(OBJECTS)
	$(CXX) $(LDFLAGS) $(OBJECTS) $(LDLIBS) -o $@

# melodee-sample's fonts and CLAP's headers, as its checkout pins them (its dependencies.py fetched them there).
DEPS_COPIED := build/deps/fonts/.copied build/deps/clap/.copied
build/deps/%/.copied:
	@test -d $(MS)/build/deps/$* || { echo "$(MS)/build/deps/$* is missing: run melodee-sample's tools/dependencies.py" >&2; exit 1; }
	rm -rf build/deps/$* && mkdir -p build/deps && cp -R $(MS)/build/deps/$* build/deps/$* && touch $@
$(OBJECTS): | $(DEPS_COPIED)

define cpp_rule
$(call obj_of,$(1)): $(1)
	@mkdir -p $$(@D)
	$$(CXX) $$(CPPFLAGS) $(2) $$(CXXFLAGS) $$(WARN) -c $$< -o $$@
endef
define quickjs_rule
$(call obj_of,$(1)): $(1)
	@mkdir -p $$(@D)
	$$(CC) $(QUICKJS_CFLAGS) -c $$< -o $$@
endef
define c_rule
$(call obj_of,$(1)): $(1)
	@mkdir -p $$(@D)
	$$(CC) $$(CPPFLAGS) $(2) $$(CFLAGS) -w -c $$< -o $$@
endef
$(foreach f,$(filter-out $(HOSTING)/%,$(JUCE_CPP)),$(eval $(call cpp_rule,$(f),$(FORMAT_FLAGS))))
$(foreach f,$(filter $(HOSTING)/%,$(JUCE_CPP)),$(eval $(call cpp_rule,$(f),$(LV2_INCLUDES))))
$(foreach f,$(JUCE_C),$(eval $(call c_rule,$(f),$(FORMAT_FLAGS))))
$(foreach f,$(QUICKJS_C),$(eval $(call quickjs_rule,$(f))))
# Schwung's pages' seam (src/app/schwung_pages/host.js), carried in the binary (.incbin from the repository's root).
$(call obj_of,src/app/schwung_pages.cpp): src/app/schwung_pages/host.js
SPECIAL := $(MS)/src/melodee/shell/update.cpp $(CORE)/src/melodee/shell/sample_decode.cpp $(CORE)/src/melodee/shell/mpc3_export.cpp \
    $(MS)/src/melodee/web/web_bundle.cpp
$(foreach f,$(filter-out $(SPECIAL),$(BASE_CPP) $(CORE_SOURCES) $(DRIVER_CPP) $(APP_CPP)),$(eval $(call cpp_rule,$(f),)))
$(eval $(call cpp_rule,$(MS)/src/melodee/shell/update.cpp,-DMELODEE_VERSION='"$(MELODEE_VERSION)"'))
$(eval $(call cpp_rule,$(CORE)/src/melodee/shell/sample_decode.cpp,$(FORMAT_FLAGS)))
$(eval $(call cpp_rule,$(CORE)/src/melodee/shell/mpc3_export.cpp,$(CORE_ASFLAGS)))
$(call obj_of,$(CORE)/src/melodee/shell/mpc3_export.cpp): $(CORE_TEMPLATE)

# The web bundle the app serves (its pages, the guide), made by melodee-sample's own script, kept in build/one/gen:
# build/gen holds melodee-move's own app's bundle (Makefile), which this one must not take the place of. melodee-sample's
# web_bundle.cpp reads build/gen (.incbin from the build's root), so a copy of it that reads build/one/gen is compiled.
ONE_BUNDLE := $(OUT)/gen/web_bundle.bin
$(ONE_BUNDLE): $(wildcard $(MS)/src/melodee/web/static/*) $(MS)/tools/web_bundle.py
	@mkdir -p $(@D)
	cd $(MS) && python3 tools/web_bundle.py $(abspath $@)
$(OUT)/gen/web_bundle.cpp: $(MS)/src/melodee/web/web_bundle.cpp
	@mkdir -p $(@D)
	sed 's#"build/gen/web_bundle.bin"#"$(ONE_BUNDLE)"#' $< > $@
	grep -q '"$(ONE_BUNDLE)"' $@
$(call obj_of,$(MS)/src/melodee/web/web_bundle.cpp): $(OUT)/gen/web_bundle.cpp $(ONE_BUNDLE)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(WARN) -c $< -o $@

# The Move's headers that stand in for sample-base's: every object that may include a driver header is rebuilt
# when one changes, so none keeps the other's layout.
DRIVER_HEADERS := $(wildcard src/drivers/include/drivers/*.h) src/drivers/link.h
$(foreach f,$(BASE_CPP) $(APP_CPP) $(DRIVER_CPP),$(call obj_of,$(f))): $(DRIVER_HEADERS)

-include $(OBJECTS:.o=.d)
