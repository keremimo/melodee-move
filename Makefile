# SPDX-License-Identifier: AGPL-3.0-only
# Copyright (C) 2026 Kerem Kilic (Ellic Studio)
# Melodee on the Move (docs/ONE_MELODEE.md): melodee-sample's own app (its shell, pages and plug-in hosting, MS/src),
# the portable layers of its runtime (sample-base's surface/, dsp/, runtime/), ellic-core (melodee-sample's core/)
# and JUCE, on the Move's drivers (src/drivers/) behind sample-base's headers, with Schwung's pieces (src/schwung/,
# src/hooks/), built for linux/arm64 in this repository's image (tools/Dockerfile: glibc 2.35, the newest the Move's
# firmware has; libstdc++ linked in). ./build.sh runs it there.
#
#   make -j8 MS=<a melodee-sample checkout>    build/melodee-move, its tests and helpers
#
# Run from this repository's root: the app embeds its fonts and web bundle by paths under build/ (.incbin), so
# build/deps holds JUCE, QuickJS and Rubik (tools/dependencies.py) and melodee-sample's fonts and CLAP, copied from
# its checkout's build/deps (the revisions it pins).
MS ?= ../melodee-sample
OBJ := build/obj
TARGET := build/melodee-move
TESTS := build/move-tests
JUCE := build/deps/JUCE/modules
MELODEE_VERSION ?= move-dev
# The Move's CM4 is a Cortex-A72, ARMv8.0-A. Never tune for the MPC Sample's Cortex-A55 (ARMv8.2-A): its atomics
# and dot-product instructions do not exist on the A72 and stop the program with SIGILL.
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
    $(CORE_CPPFLAGS) -I$(HOSTING)/format_types/VST3_SDK -Ibuild/deps/clap/include -I$(MS)/sdk/sample-plugin-sdk/include -I$(MS)/sdk/sample-plugin-sdk/host/include -isystem build/deps/quickjs $(DEFINES)
CXXFLAGS := -std=c++17 -O2 $(ARCH) -pthread -MMD -MP
CFLAGS := -O2 $(ARCH) -MMD -MP
# melodee-sample's and the other repositories' files as they are; this repository's own (src/, tests/) warning-free.
WARN := -w
OWN_WARN := -Wall -Wextra -Werror
# schwung_move_info is exported for Schwung's modules, which look for it in the process (src/schwung/module_host.cpp).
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
APP_CPP := $(wildcard $(MS)/src/*.cpp $(MS)/src/*/*.cpp $(MS)/src/*/*/*.cpp) \
    $(wildcard $(MS)/sdk/sample-plugin-sdk/host/src/*.cpp)
# sample-base's drivers that are plain Linux and need nothing of the MPC, compiled as they are (the power key is the
# Move's own: src/drivers/power_button.cpp).
BASE_DRIVERS := $(addprefix $(MS)/base/src/drivers/,platform.cpp codec_power.cpp)
# The Move's own pieces (src/move/): the SPI link and the simulated Move, the lights, the screen, memory, realtime,
# power and speech.
MOVE_CPP := $(wildcard src/move/*.cpp)
# Schwung's pieces (src/schwung/): the module host (Schwung's v2 API) and a module's pages by Schwung's own screen
# code (QuickJS); and the Move's hooks into melodee-sample's seams (src/hooks/: the device's voice, Schwung's modules
# as a plug-in kind).
SCHWUNG_CPP := $(wildcard src/schwung/*.cpp)
HOOK_CPP := $(wildcard src/hooks/*.cpp)
# QuickJS (tools/dependencies.py), for those pages: built as its own Makefile builds it, with its std and os modules.
# NDEBUG: a page script's object left over when its runtime is freed is a leak, never an abort of the whole program.
QUICKJS := build/deps/quickjs
QUICKJS_C := $(addprefix $(QUICKJS)/,quickjs.c dtoa.c libregexp.c libunicode.c cutils.c quickjs-libc.c)
QUICKJS_CFLAGS := -O2 $(ARCH) -funsigned-char -fwrapv -D_GNU_SOURCE -DCONFIG_VERSION=\"2025-04-26\" -DNDEBUG -w
DRIVER_CPP := $(wildcard src/drivers/*.cpp) $(BASE_DRIVERS)
OWN_CPP := $(MOVE_CPP) $(SCHWUNG_CPP) $(HOOK_CPP) $(wildcard src/drivers/*.cpp)

obj_of = $(OBJ)/$(subst /,_,$(subst ../,,$(basename $(1)))).o
JUCE_OBJECTS := $(foreach f,$(JUCE_CPP) $(JUCE_C),$(call obj_of,$(f)))
QUICKJS_OBJECTS := $(foreach f,$(QUICKJS_C),$(call obj_of,$(f)))
# The Move's and Schwung's pieces the tests take too.
PIECE_OBJECTS := $(foreach f,$(MOVE_CPP) $(SCHWUNG_CPP),$(call obj_of,$(f)))
APP_OBJECTS := $(foreach f,$(BASE_CPP) $(APP_CPP) $(CORE_SOURCES) $(DRIVER_CPP) $(HOOK_CPP),$(call obj_of,$(f)))
OBJECTS := $(JUCE_OBJECTS) $(QUICKJS_OBJECTS) $(PIECE_OBJECTS) $(APP_OBJECTS)
# JUCE and ellic-core as libraries, of which a link takes only what is used (the tests use little of them).
JUCE_LIBRARY := build/juce.a
CORE_LIBRARY := build/core.a

.PHONY: all clean
.DEFAULT_GOAL := all
all: $(TARGET) $(TESTS) build/realtime-helper build/unblock-signals build/fake-tts

$(TARGET): $(APP_OBJECTS) $(PIECE_OBJECTS) $(QUICKJS_OBJECTS) $(JUCE_LIBRARY)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@
$(JUCE_LIBRARY): $(JUCE_OBJECTS)
	rm -f $@ && $(AR) rcs $@ $^
$(CORE_LIBRARY): $(foreach f,$(CORE_SOURCES),$(call obj_of,$(f)))
	rm -f $@ && $(AR) rcs $@ $^

# The Move's and Schwung's pieces against their contracts (tests/move_tests.cpp); a module's pages run Schwung's own
# page code (MELODEE_SCHWUNG_ROOT, build/deps/schwung) and the stand-in modules below.
TESTS_OBJECT := $(call obj_of,tests/move_tests.cpp)
$(TESTS): $(TESTS_OBJECT) $(PIECE_OBJECTS) $(QUICKJS_OBJECTS) $(JUCE_LIBRARY)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@
# The old app's data carried over (tests/carry_tests.cpp, src/hooks/carry_over.*), against ellic-core's project files;
# it leaves the old home it wrote in build/old-home, for the simulated Move's check.
CARRY_TESTS := build/carry-tests
CARRY_OBJECT := $(call obj_of,tests/carry_tests.cpp)
$(CARRY_TESTS): $(CARRY_OBJECT) $(call obj_of,src/hooks/carry_over.cpp) $(CORE_LIBRARY) $(JUCE_LIBRARY)
	$(CXX) $(LDFLAGS) $^ $(LDLIBS) -o $@
all: $(CARRY_TESTS)

# The tool's privileged helper (src/boot/heal.c): staged for Schwung's heal, which installs it as bin/heal; it gives
# the audio thread of bin/melodee-move beside it Move's own priority.
build/realtime-helper: src/boot/heal.c
	@mkdir -p $(@D)
	$(CC) -O2 -Wall -Wextra -Werror -D_FORTIFY_SOURCE=2 $< -o $@
# Run by module/boot-entry.sh at power-on: a command with no signal blocked (src/boot/unblock_signals.c).
build/unblock-signals: src/boot/unblock_signals.c
	@mkdir -p $(@D)
	$(CC) -O2 -Wall -Wextra -Werror $< -o $@
# A stand-in for Schwung's schwung-tts (tests/fake_tts), for the simulated Move's screen reader check.
build/fake-tts: tests/fake_tts/fake-tts.cpp src/move/schwung_tts.h
	@mkdir -p $(@D)
	$(CXX) -std=c++17 -O2 -Isrc -Wall -Wextra -Werror $< -o $@ -lrt

# Stand-ins for Schwung's modules (tests/fake_module, tests/fake_source, tests/fake_fx), laid out as Schwung keeps
# them (sound_generators/<id>/dsp.so, audio_fx/<id>/<id>.so), for the tests and the simulated Move's checks; the
# source (as Webstream: "midi_in": false) in a folder of its own, as the tests count the others.
MODULES := build/test-modules
SOURCES := build/test-sources
TESTS_MODULES := $(MODULES)/sound_generators/fake/dsp.so $(MODULES)/sound_generators/fake/module.json \
    $(MODULES)/sound_generators/fake/page.js \
    $(MODULES)/audio_fx/fake-fx/fake-fx.so $(MODULES)/audio_fx/fake-fx/module.json \
    $(SOURCES)/sound_generators/fake-source/dsp.so $(SOURCES)/sound_generators/fake-source/module.json
all: $(TESTS_MODULES)
$(MODULES)/sound_generators/fake/dsp.so: tests/fake_module/dsp.c
	@mkdir -p $(@D)
	$(CC) -O2 -fPIC -shared -Wall -Wextra -Werror $< -o $@
$(MODULES)/sound_generators/fake/%: tests/fake_module/%
	@mkdir -p $(@D)
	cp $< $@
$(SOURCES)/sound_generators/fake-source/dsp.so: tests/fake_module/dsp.c
	@mkdir -p $(@D)
	$(CC) -O2 -fPIC -shared -Wall -Wextra -Werror -DFAKE_SOURCE $< -o $@
$(SOURCES)/sound_generators/fake-source/module.json: tests/fake_source/module.json
	@mkdir -p $(@D)
	cp $< $@
$(MODULES)/audio_fx/fake-fx/fake-fx.so: tests/fake_fx/fake-fx.c
	@mkdir -p $(@D)
	$(CC) -O2 -fPIC -shared -Wall -Wextra -Werror $< -o $@
$(MODULES)/audio_fx/fake-fx/module.json: tests/fake_fx/module.json
	@mkdir -p $(@D)
	cp $< $@

# melodee-sample's fonts and CLAP's headers, as its checkout pins them (its dependencies.py fetched them there).
DEPS_COPIED := build/deps/fonts/.copied build/deps/clap/.copied
build/deps/%/.copied:
	@test -d $(MS)/build/deps/$* || { echo "$(MS)/build/deps/$* is missing: run melodee-sample's tools/dependencies.py" >&2; exit 1; }
	rm -rf build/deps/$* && mkdir -p build/deps && cp -R $(MS)/build/deps/$* build/deps/$* && touch $@
$(OBJECTS) $(TESTS_OBJECT) $(CARRY_OBJECT): | $(DEPS_COPIED)

define cpp_rule
$(call obj_of,$(1)): $(1)
	@mkdir -p $$(@D)
	@echo "c++ $$<"
	@$$(CXX) $$(CPPFLAGS) $(2) $$(CXXFLAGS) $(3) -c $$< -o $$@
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
$(foreach f,$(filter-out $(HOSTING)/%,$(JUCE_CPP)),$(eval $(call cpp_rule,$(f),$(FORMAT_FLAGS),$(WARN))))
$(foreach f,$(filter $(HOSTING)/%,$(JUCE_CPP)),$(eval $(call cpp_rule,$(f),$(LV2_INCLUDES),$(WARN))))
$(foreach f,$(JUCE_C),$(eval $(call c_rule,$(f),$(FORMAT_FLAGS))))
$(foreach f,$(QUICKJS_C),$(eval $(call quickjs_rule,$(f))))
$(foreach f,$(OWN_CPP) tests/move_tests.cpp tests/carry_tests.cpp,$(eval $(call cpp_rule,$(f),,$(OWN_WARN))))
# Schwung's pages' seam (src/schwung/schwung_pages/host.js), carried in the binary (.incbin from the repository's root).
$(call obj_of,src/schwung/schwung_pages.cpp): src/schwung/schwung_pages/host.js
SPECIAL := $(MS)/src/melodee/shell/update.cpp $(CORE)/src/melodee/shell/sample_decode.cpp $(CORE)/src/melodee/shell/mpc3_export.cpp \
    $(MS)/src/melodee/web/web_bundle.cpp
$(foreach f,$(filter-out $(SPECIAL),$(BASE_CPP) $(CORE_SOURCES) $(BASE_DRIVERS) $(APP_CPP)),$(eval $(call cpp_rule,$(f),,$(WARN))))
$(eval $(call cpp_rule,$(MS)/src/melodee/shell/update.cpp,-DMELODEE_VERSION='"$(MELODEE_VERSION)"',$(WARN)))
# The version it names is module/module.json's (tools/check.sh passes it): made again when that changes.
$(call obj_of,$(MS)/src/melodee/shell/update.cpp): module/module.json
$(eval $(call cpp_rule,$(CORE)/src/melodee/shell/sample_decode.cpp,$(FORMAT_FLAGS),$(WARN)))
$(eval $(call cpp_rule,$(CORE)/src/melodee/shell/mpc3_export.cpp,$(CORE_ASFLAGS),$(WARN)))
$(call obj_of,$(CORE)/src/melodee/shell/mpc3_export.cpp): $(CORE_TEMPLATE)

# The web bundle the app serves (its pages, the guide), made by melodee-sample's own script. melodee-sample's
# web_bundle.cpp reads build/gen/web_bundle.bin (.incbin from the build's root), a name the shipped app before the
# switch also wrote; so the bundle is made under a name of its own and a copy of web_bundle.cpp that reads it is
# compiled, and no checkout's leftover bundle can stand in for it.
WEB_BUNDLE := build/gen/melodee-web.bin
$(WEB_BUNDLE): $(wildcard $(MS)/src/melodee/web/static/*) $(MS)/tools/web_bundle.py
	@mkdir -p $(@D)
	cd $(MS) && python3 tools/web_bundle.py $(abspath $@)
build/gen/web_bundle.cpp: $(MS)/src/melodee/web/web_bundle.cpp
	@mkdir -p $(@D)
	sed 's#"build/gen/web_bundle.bin"#"$(WEB_BUNDLE)"#' $< > $@
	grep -q '"$(WEB_BUNDLE)"' $@
$(call obj_of,$(MS)/src/melodee/web/web_bundle.cpp): build/gen/web_bundle.cpp $(WEB_BUNDLE)
	@mkdir -p $(@D)
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) $(WARN) -c $< -o $@

# The Move's headers that stand in for sample-base's: every object that may include a driver header is rebuilt
# when one changes, so none keeps the other's layout.
DRIVER_HEADERS := $(wildcard src/drivers/include/drivers/*.h) src/drivers/link.h
$(foreach f,$(BASE_CPP) $(APP_CPP) $(DRIVER_CPP) $(HOOK_CPP),$(call obj_of,$(f))): $(DRIVER_HEADERS)

clean:
	rm -rf $(OBJ) build/gen $(JUCE_LIBRARY) $(CORE_LIBRARY) $(TARGET) $(TESTS) $(CARRY_TESTS) build/realtime-helper build/unblock-signals build/fake-tts $(MODULES) $(SOURCES)
-include $(OBJECTS:.o=.d) $(TESTS_OBJECT:.o=.d) $(CARRY_OBJECT:.o=.d)
