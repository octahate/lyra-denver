.DELETE_ON_ERROR:

LYRA := ..
LVGL := lvgl
LVGL_CONFIG ?= -DLV_CONF_INCLUDE_SIMPLE -I.
INCLUDES := -I$(LVGL) -I$(LYRA)/main
WARN := -Wall -Wextra -Werror
HOST_CC ?= clang
HOST_CXX ?= clang++
OR1K_PREFIX ?= $(if $(wildcard .toolchain/denver-or1k/bin/or1k-elf-gcc),.toolchain/denver-or1k/bin/or1k-elf-,or1k-elf-)
OR1K_CC ?= $(OR1K_PREFIX)gcc
OR1K_CXX ?= $(OR1K_PREFIX)g++
OR1K_AR ?= $(OR1K_PREFIX)ar
OR1K_LD ?= $(OR1K_PREFIX)ld
OR1K_OBJCOPY ?= $(OR1K_PREFIX)objcopy
OR1K_NM ?= $(OR1K_PREFIX)nm
OR1K_HEADERS ?= $(firstword $(wildcard .toolchain/denver-or1k/or1k-elf/include) $(wildcard .toolchain/or1k-elf/or1k-elf/include))
OR1K_INCLUDES := $(if $(OR1K_HEADERS),-isystem $(OR1K_HEADERS)) -include denver_target.h
OBJECTS := build/denver_board.o build/denver_audio.o build/denver_sd.o build/denver_lvgl.o
OR1K_FLAGS ?= -Oz -ffreestanding -fno-delayed-branch
OR1K_APP_FLAGS := $(OR1K_FLAGS) -fPIC -ffunction-sections -fdata-sections -fno-unwind-tables -fno-asynchronous-unwind-tables

.PHONY: check native-adapters check-target
check:
	$(HOST_CC) -std=c11 $(WARN) -fsyntax-only denver_board.c denver_audio.c denver_sd.c denver_wav.c denver_flac.c denver_alac.c
	$(HOST_CXX) -std=c++17 $(WARN) -fsyntax-only $(LVGL_CONFIG) $(INCLUDES) denver_lvgl.cpp

check-target:
	@printf '%s\n' '#if !defined(__or1k__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__' \
	  '#error Denver requires a little-endian OpenRISC compiler' '#endif' \
	  | $(OR1K_CC) $(OR1K_FLAGS) -x c -fsyntax-only -
	@printf '%s\n' '#if !defined(__or1k__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__' \
	  '#error Denver requires a little-endian OpenRISC C++ compiler' '#endif' \
	  | $(OR1K_CXX) $(OR1K_FLAGS) -x c++ -fsyntax-only -

native-adapters: build/liblyra_denver.a

build/liblyra_denver.a: denver_board.c denver_board.h denver_audio.c denver_audio.h denver_sd.c denver_sd.h denver_lvgl.cpp denver_lvgl.h Makefile denver_target.h check_native_objects.py lv_conf.h $(LYRA)/main/lyra_gui_navigation.h | check-target
	mkdir -p build
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) -flto -ffat-lto-objects -std=c11 $(WARN) -c denver_board.c -o build/denver_board.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) -flto -ffat-lto-objects -std=c11 $(WARN) -c denver_audio.c -o build/denver_audio.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) -flto -ffat-lto-objects -std=c11 $(WARN) -c denver_sd.c -o build/denver_sd.o
	$(OR1K_CXX) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) -flto -ffat-lto-objects -fno-exceptions -fno-rtti -std=c++17 $(WARN) $(LVGL_CONFIG) $(INCLUDES) -c denver_lvgl.cpp -o build/denver_lvgl.o
	python3 check_native_objects.py $(OBJECTS)
	$(OR1K_AR) rcs $@ $(OBJECTS)

.PHONY: native-lvgl native-lvgl-lto flash-loader
native-lvgl:
	cmake -S $(LVGL) -B build/lvgl-pic -G Ninja \
	  -DCMAKE_TOOLCHAIN_FILE="$(CURDIR)/denver-toolchain.cmake" \
	  -DLV_BUILD_CONF_PATH="$(CURDIR)/lv_conf.h" \
	  -DCONFIG_LV_BUILD_EXAMPLES=OFF -DCONFIG_LV_BUILD_DEMOS=OFF -DCONFIG_LV_USE_THORVG_INTERNAL=OFF
	cmake --build build/lvgl-pic --target lvgl
	find build/lvgl-pic/CMakeFiles/lvgl.dir -name '*.obj' -exec python3 check_native_objects.py {} +

native-lvgl-lto:
	cmake -S $(LVGL) -B build/lvgl-lto -G Ninja \
	  -DCMAKE_TOOLCHAIN_FILE="$(CURDIR)/denver-toolchain.cmake" \
	  -DLV_BUILD_CONF_PATH="$(CURDIR)/lv_conf.h" -DDENVER_LTO=ON \
	  -DCONFIG_LV_BUILD_EXAMPLES=OFF -DCONFIG_LV_BUILD_DEMOS=OFF -DCONFIG_LV_USE_THORVG_INTERNAL=OFF
	cmake --build build/lvgl-lto --target lvgl

flash-loader: build/game_entry.bin

build/denver_stack_switch.o: denver_stack_switch.S denver_target.h check_native_objects.py | check-target
	mkdir -p build
	$(OR1K_CC) $(OR1K_FLAGS) -include denver_target.h -c "$<" -o "$@"
	python3 check_native_objects.py "$@"

build/denver_stack_switch.bin: build/denver_stack_switch.o
	$(OR1K_OBJCOPY) -j .text -O binary "$<" "$@"

build/flash_loader.bin: flash_loader.c build/denver_stack_switch.o denver_target.h check_native_objects.py | check-target
	mkdir -p build
	$(OR1K_CC) $(OR1K_FLAGS) -include denver_target.h $(WARN) -c $< -o build/flash_loader.o
	python3 check_native_objects.py build/flash_loader.o
	$(OR1K_LD) -e denver_flash_entry -Ttext 0x0 -o build/flash_loader.elf build/flash_loader.o build/denver_stack_switch.o
	$(OR1K_NM) -n build/flash_loader.elf | grep -q '^00000000 T denver_flash_entry$$'
	$(OR1K_OBJCOPY) -j .text -O binary build/flash_loader.elf $@
	test "$$(wc -c < "$@")" -le 4096

build/game_entry.bin: game_entry.S build/flash_loader.bin pack_flash.py denver_target.h denver_stub.ld check_native_objects.py | check-target
	flags=$$(python3 -B -c 'from pack_flash import align, digest, Path; b = Path("build/flash_loader.bin").read_bytes(); b = b.ljust(align(len(b), 512), bytes(1)); print("-DLOADER_BYTES=%d -DLOADER_DIGEST=%du" % (len(b), digest(b)))'); \
	$(OR1K_CC) $(OR1K_FLAGS) -include denver_target.h -c $< -o build/game_entry.o $$flags
	python3 check_native_objects.py build/game_entry.o
	$(OR1K_LD) -e music_trampoline -T denver_stub.ld -o build/game_entry.elf build/game_entry.o
	$(OR1K_OBJCOPY) -j .text -O binary build/game_entry.elf $@
	python3 -B -c 'from pack_flash import Path, STUB_CODE_LIMIT; assert 0 < Path("$@").stat().st_size <= STUB_CODE_LIMIT'
build/game_post_game.addr: build/game_entry.bin
	$(OR1K_NM) -n build/game_entry.elf | awk '$$3 == "lyra_post_game" {print $$1}' > "$@"
	test -s "$@"

build/game_back_filter.addr: build/game_entry.bin
	$(OR1K_NM) -n build/game_entry.elf | awk '$$3 == "lyra_filter_stock_back" {print $$1}' > "$@"
	test -s "$@"

build/game_audiobook.addr: build/game_entry.bin
	$(OR1K_NM) -n build/game_entry.elf | awk '$$3 == "audiobook_trampoline" {print $$1}' > "$@"
	test -s "$@"

build/game_clear_bg.addr: build/game_entry.bin
	$(OR1K_NM) -n build/game_entry.elf | awk '$$3 == "maybe_clear_game4_bg" {print $$1}' > "$@"
	test -s "$@"

build/stock_usb_display.elf: stock_usb_display.S denver_target.h | check-target
	mkdir -p build
	$(OR1K_CC) $(OR1K_FLAGS) -c "$<" -o build/stock_usb_display.o
	# These fixed-size replacements use the stock ROM's no-delay layout.
	$(OR1K_LD) -e lyra_usb_display_tick --section-start=.usb_tick=0x0200e780 \
	  --section-start=.usb_enter=0x0200e4f4 \
	  --defsym=stock_backlight=0x02002ab8 --defsym=stock_usb_tick=0x0205b5ec \
	  --defsym=stock_reset_inactivity=0x0200d018 --defsym=stock_gpio_read=0x0204590c \
	  --defsym=stock_device_ioctl=0x020024b0 --defsym=stock_draw_resource=0x020060bc \
	  --defsym=stock_register_usb_events=0x020067dc -o "$@" build/stock_usb_display.o

build/stock_usb_%.bin: build/stock_usb_display.elf
	$(OR1K_OBJCOPY) -j .usb_$* -O binary "$<" "$@"

.PHONY: native-runtime
native-runtime: build/liblyra_runtime.a

build/denver_alac_module.elf: denver_alac.c denver_alac.h denver_sd.c denver_sd.h denver_target.h Makefile | check-target
	mkdir -p build
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -O2 -DDENVER_CODEC_CAPSULE -nostdlib -pie \
	  -Wl,--no-dynamic-linker,--gc-sections,-Bsymbolic,-e,denver_alac_module \
	  -Wl,-z,max-page-size=256,-z,common-page-size=256 denver_alac.c denver_sd.c -lc -lgcc -o "$@"
	python3 check_native_objects.py "$@"

build/denver_alac_capsule.bin: build/denver_alac_module.elf pack_alac.py pack_flash.py
	python3 pack_alac.py "$<" "$@" build/denver_alac_capsule.h

build/denver_alac_capsule.h: build/denver_alac_capsule.bin
	@test -f "$@" || python3 pack_alac.py build/denver_alac_module.elf "$<" "$@"

build/denver_flac_module.elf: denver_flac.c denver_flac.h denver_sd.c denver_sd.h denver_target.h Makefile | check-target
	mkdir -p build
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -O2 -DDENVER_CODEC_CAPSULE -nostdlib -pie \
	  -Wl,--no-dynamic-linker,--gc-sections,-Bsymbolic,-e,denver_flac_module \
	  -Wl,-z,max-page-size=256,-z,common-page-size=256 denver_flac.c denver_sd.c -lc -lgcc -o "$@"
	python3 check_native_objects.py "$@"

build/denver_flac_capsule.bin: build/denver_flac_module.elf pack_flac.py pack_flash.py
	python3 pack_flac.py "$<" "$@" build/denver_flac_capsule.h

build/denver_flac_capsule.h: build/denver_flac_capsule.bin
	@test -f "$@" || python3 pack_flac.py build/denver_flac_module.elf "$<" "$@"

HELIX_AAC_HOT := fft.c dct4.c imdct.c
HELIX_AAC_SOURCES := $(addprefix helix_aac/,aacdec.c aactabs.c bitstream.c buffers.c dct4.c decelmnt.c dequant.c fft.c filefmt.c huffman.c hufftabs.c imdct.c noiseless.c pns.c stproc.c tns.c trigtabs.c)
HELIX_AAC_OBJECTS := $(patsubst helix_aac/%.c,build/helix_aac/%.o,$(HELIX_AAC_SOURCES))

build/helix_aac/%.o: helix_aac/%.c denver_target.h Makefile | check-target
	mkdir -p build/helix_aac
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(if $(filter $*.c,$(HELIX_AAC_HOT)),-O2,-Oz -flto -ffat-lto-objects) -Ihelix_aac -c "$<" -o "$@"
	python3 check_native_objects.py "$@"

build/denver_aac_module.elf: denver_aac.c denver_aac.h denver_sd.c denver_sd.h $(HELIX_AAC_OBJECTS) denver_target.h Makefile | check-target
	mkdir -p build
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -Oz -flto -ffat-lto-objects -Ihelix_aac -c denver_aac.c -o build/denver_aac.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -Oz -DDENVER_CODEC_CAPSULE -flto -ffat-lto-objects -c denver_sd.c -o build/denver_aac_sd.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) -Oz -flto=8 -nostdlib -pie \
	  -Wl,--no-dynamic-linker,--gc-sections,-Bsymbolic,-e,denver_aac_module \
	  -Wl,-z,max-page-size=256,-z,common-page-size=256 build/denver_aac.o build/denver_aac_sd.o $(HELIX_AAC_OBJECTS) -lc -lgcc -o "$@"
	python3 check_native_objects.py "$@"

build/denver_aac_capsule.bin: build/denver_aac_module.elf pack_aac.py pack_flash.py
	python3 pack_aac.py "$<" "$@" build/denver_aac_capsule.h

build/denver_aac_capsule.h: build/denver_aac_capsule.bin
	@test -f "$@" || python3 pack_aac.py build/denver_aac_module.elf "$<" "$@"

RUNTIME_OBJECTS := build/denver_runtime.o build/denver_spectrum.o build/denver_wav.o build/denver_flac_loader.o build/denver_alac_loader.o build/denver_aac_loader.o build/denver_state.o build/lyra_denver_audio.o build/lyra_denver_catalog.o build/lyra_denver_tags.o build/lyra_denver_entry.o
RUNTIME_HEADERS := $(wildcard compat/*.h compat/sys/*.h) lv_conf.h denver_board.h denver_sd.h denver_audio.h denver_lvgl.h \
  denver_runtime.h denver_spectrum.h lyra_denver_audio.h lyra_denver_catalog.h $(LYRA)/main/lyra_audio.h $(LYRA)/main/lyra_media.h \
  $(LYRA)/main/media/lyra_playlist_reader.h denver_state.h
build/liblyra_runtime.a: denver_runtime.c denver_spectrum.c denver_spectrum.h denver_wav.c denver_wav.h denver_flac_loader.c denver_flac.h build/denver_flac_capsule.h denver_alac_loader.c denver_alac.h build/denver_alac_capsule.h denver_aac_loader.c denver_aac.h build/denver_aac_capsule.h denver_state.cpp lyra_denver_audio.cpp lyra_denver_catalog.cpp lyra_denver_tags.cpp lyra_denver_tags.h lyra_denver_entry.cpp $(RUNTIME_HEADERS) denver_target.h Makefile | check-target
	mkdir -p build
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -flto -ffat-lto-objects -std=gnu11 -Icompat -c denver_runtime.c -o build/denver_runtime.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -flto -ffat-lto-objects -std=gnu11 -c denver_spectrum.c -o build/denver_spectrum.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -flto -ffat-lto-objects -std=gnu11 -c denver_wav.c -o build/denver_wav.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -flto -ffat-lto-objects -std=gnu11 -c denver_flac_loader.c -o build/denver_flac_loader.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -flto -ffat-lto-objects -std=gnu11 -c denver_alac_loader.c -o build/denver_alac_loader.o
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -flto -ffat-lto-objects -std=gnu11 -c denver_aac_loader.c -o build/denver_aac_loader.o
	for source in denver_state lyra_denver_audio lyra_denver_catalog lyra_denver_tags lyra_denver_entry; do \
	    $(OR1K_CXX) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) -flto -ffat-lto-objects -fno-exceptions -fno-rtti -fno-use-cxa-atexit \
	      -std=c++17 -DLYRA_PLATFORM_DENVER -Icompat $(LVGL_CONFIG) $(INCLUDES) -c "$$source.cpp" -o "build/$$source.o" || exit; \
	done
	python3 check_native_objects.py $(RUNTIME_OBJECTS)
	rm -f "$@"
	$(OR1K_AR) rcs $@ $(RUNTIME_OBJECTS)

# Compile Lyra's upstream player screens directly against Denver's platform ABI.
GUI_SOURCES := lyra_gui.cpp lyra_font.cpp i18n/lyra_i18n.cpp gui/lyra_gui_state.cpp \
  gui/lifecycle/lyra_gui_lifecycle.cpp \
  gui/shared/lyra_gui_status_artwork.cpp gui/shared/lyra_gui_theme_widgets.cpp \
  gui/apps/lyra_gui_apps.cpp \
  gui/queue/lyra_gui_queue_core.cpp gui/queue/lyra_gui_queue_view.cpp \
  gui/library/lyra_gui_library_rows.cpp gui/library/lyra_gui_library_screens.cpp \
  gui/library/lyra_gui_file_viewer.cpp \
  gui/library/lyra_gui_folder_playlist.cpp \
  gui/library/lyra_gui_page_jump.cpp \
  gui/search/lyra_gui_search.cpp \
  gui/track_details/lyra_gui_track_details.cpp gui/track_details/lyra_gui_track_details_player_art.cpp \
  gui/now_playing/lyra_gui_now_playing.cpp gui/now_playing/lyra_gui_player_tools.cpp \
  gui/settings/lyra_gui_settings_system.cpp
GUI_OBJECTS := $(addprefix build/gui/,$(GUI_SOURCES:.cpp=.o)) build/lyra_denver_gui_platform.o \
  build/lyra_denver_library.o build/lyra_denver_sd.o build/lyra_denver_ime.o build/denver_artwork.o build/denver_tjpgd.o build/denver_unicode_12.o build/denver_flash_font.o build/denver_montserrat_12.o build/denver_montserrat_16.o build/denver_montserrat_28.o
GUI_FLAGS := $(filter-out -ffreestanding,$(OR1K_APP_FLAGS)) -include denver_target.h \
  $(if $(OR1K_HEADERS),-idirafter $(OR1K_HEADERS)) -fno-exceptions -fno-rtti -fno-use-cxa-atexit \
  -flto -ffat-lto-objects -std=gnu++17 -DLYRA_PLATFORM_DENVER -Icompat -I$(LYRA)/main/i18n $(LVGL_CONFIG) $(INCLUDES)

.PHONY: native-gui-objects
native-gui-objects: $(GUI_OBJECTS)
	python3 check_native_objects.py $(GUI_OBJECTS)

build/denver_i18n_table.inc: generate_denver_i18n.py $(LYRA)/tools/i18n/lyra_i18n_catalog.inc $(addprefix $(LYRA)/main/,$(filter-out i18n/lyra_i18n.cpp,$(GUI_SOURCES)))
	mkdir -p "$(@D)"
	python3 generate_denver_i18n.py "$@"

build/gui/i18n/lyra_i18n.o: $(LYRA)/main/i18n/lyra_i18n.cpp build/denver_i18n_table.inc Makefile lv_conf.h denver_target.h | check-target
	mkdir -p "$(@D)"
	$(OR1K_CXX) $(GUI_FLAGS) -Ibuild -MMD -MP -c "$<" -o "$@"

build/gui/%.o: $(LYRA)/main/%.cpp Makefile lv_conf.h denver_target.h | check-target
	mkdir -p "$(@D)"
	$(OR1K_CXX) $(GUI_FLAGS) -MMD -MP -c "$<" -o "$@"

build/lyra_denver_gui_platform.o build/lyra_denver_library.o build/lyra_denver_sd.o build/lyra_denver_ime.o: build/%.o: %.cpp Makefile denver_target.h | check-target
	mkdir -p "$(@D)"
	$(OR1K_CXX) $(GUI_FLAGS) $(WARN) -MMD -MP -c "$<" -o "$@"

# Only Now Playing uses the JPEG decoder. Leave LVGL's global file decoder out.
build/denver_artwork.o: denver_artwork.cpp denver_artwork.h Makefile lv_conf.h | check-target
	mkdir -p "$(@D)"
	$(OR1K_CXX) $(GUI_FLAGS) $(WARN) -DLV_USE_TJPGD=1 -DJD_USE_SCALE=1 -MMD -MP -c "$<" -o "$@"

build/denver_tjpgd.o: $(LVGL)/src/libs/tjpgd/tjpgd.c Makefile lv_conf.h | check-target
	mkdir -p "$(@D)"
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) -flto -ffat-lto-objects $(LVGL_CONFIG) $(INCLUDES) \
	  -DLV_USE_TJPGD=1 -DJD_USE_SCALE=1 -MMD -MP -c "$<" -o "$@"

build/denver_unicode_12.c: generate_lyra_unicode_12.py $(LYRA)/main/lyra_unicode_16.c
	mkdir -p "$(@D)"
	python3 generate_lyra_unicode_12.py "$@"

build/denver_unicode_12.o: build/denver_unicode_12.c Makefile lv_conf.h denver_target.h | check-target
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(LVGL_CONFIG) $(INCLUDES) -MMD -MP -c "$<" -o "$@"

build/denver_flash_font.o: denver_flash_font.c denver_flash_font.h denver_board.h Makefile lv_conf.h denver_target.h | check-target
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(WARN) $(LVGL_CONFIG) $(INCLUDES) -MMD -MP -c "$<" -o "$@"

build/denver_flash_font.bin: generate_flash_font.py generate_lyra_unicode_12.py $(LYRA)/main/lyra_unicode_16.c
	mkdir -p "$(@D)"
	python3 generate_flash_font.py "$@"

build/denver_montserrat_12.c: subset_lyra_font.py $(LVGL)/src/font/lv_font_montserrat_12.c
	mkdir -p "$(@D)"
	python3 subset_lyra_font.py "$(word 2,$^)" "$@" --ui-latin

build/denver_montserrat_12.o: build/denver_montserrat_12.c Makefile lv_conf.h denver_target.h | check-target
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(LVGL_CONFIG) $(INCLUDES) -DLV_LVGL_H_INCLUDE_SIMPLE -DLV_FONT_MONTSERRAT_12=1 -MMD -MP -c "$<" -o "$@"

build/denver_montserrat_16.c: subset_lyra_font.py $(LVGL)/src/font/lv_font_montserrat_16.c
	mkdir -p "$(@D)"
	python3 subset_lyra_font.py "$(word 2,$^)" "$@" --ui-latin

build/denver_montserrat_16.o: build/denver_montserrat_16.c Makefile lv_conf.h denver_target.h | check-target
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(LVGL_CONFIG) $(INCLUDES) -DLV_LVGL_H_INCLUDE_SIMPLE -DLV_FONT_MONTSERRAT_16=1 -MMD -MP -c "$<" -o "$@"

build/denver_montserrat_28.c: subset_lyra_font.py $(LVGL)/src/font/lv_font_montserrat_28.c
	mkdir -p "$(@D)"
	python3 subset_lyra_font.py "$(word 2,$^)" "$@" --app-readouts

build/denver_montserrat_28.o: build/denver_montserrat_28.c Makefile lv_conf.h denver_target.h | check-target
	$(OR1K_CC) $(OR1K_APP_FLAGS) $(OR1K_INCLUDES) $(LVGL_CONFIG) $(INCLUDES) -DLV_LVGL_H_INCLUDE_SIMPLE -DLV_FONT_MONTSERRAT_28=1 -MMD -MP -c "$<" -o "$@"

.PHONY: native-app game4-review game4-installer
native-app: build/lyra-game4.elf

build/lyra-game4.elf: $(GUI_OBJECTS) build/liblyra_runtime.a build/liblyra_denver.a native-lvgl-lto Makefile check_native_objects.py
	# Denver's loader uses one contiguous allocation, so ELF segments need no MMU page gap.
	$(OR1K_CXX) $(OR1K_APP_FLAGS) -flto=8 -nostdlib -pie \
	  -Wl,--no-dynamic-linker,--gc-sections,--wrap=snprintf,-u,__wrap_snprintf,-Bsymbolic,-e,lyra_denver_entry \
	  -Wl,-u,denver_set_debug_flags,-u,denver_state_enable,-u,denver_state_status,-u,lyra_denver_save_state \
	  -Wl,-z,max-page-size=256,-z,common-page-size=256 \
	  $(GUI_OBJECTS) -Wl,--start-group build/liblyra_runtime.a build/liblyra_denver.a \
	  build/lvgl-lto/lib/liblvgl.a -lstdc++ -lc -lm -lgcc -Wl,--end-group -o "$@"
	python3 check_native_objects.py "$@"

game4-review: build/denver-lyra-game4-review.bin build/denver_stack_switch.bin

THEME_ASSETS := assets/system_theme.zip $(wildcard assets/icons/*.bmp)
STOCK_USB_CODE := build/stock_usb_enter.bin build/stock_usb_tick.bin

build/denver-lyra-game4-review.bin: build/lyra-game4.elf build/game_entry.bin build/game_post_game.addr build/game_back_filter.addr build/game_audiobook.addr build/game_clear_bg.addr pack_flash.py build/denver_alac_capsule.bin build/denver_flac_capsule.bin build/denver_aac_capsule.bin build/denver_flash_font.bin $(STOCK_USB_CODE) $(THEME_ASSETS) ../denver-kmp284-flash-pass1.bin
	@temp=$$(mktemp -d "$(CURDIR)/build/pack.XXXXXX") && \
	  trap 'rm -rf "$$temp"' EXIT && \
	  python3 pack_flash.py "$<" "$$temp/review.bin" && \
	  mv "$$temp/review.bin" "$@"

game4-installer: build/installer-unverified/DestBin.bin build/denver_stack_switch.bin

build/installer-unverified/DestBin.bin: build/lyra-game4.elf build/game_entry.bin build/game_post_game.addr build/game_back_filter.addr build/game_audiobook.addr build/game_clear_bg.addr pack_flash.py build/denver_alac_capsule.bin build/denver_flac_capsule.bin build/denver_aac_capsule.bin build/denver_flash_font.bin $(STOCK_USB_CODE) $(THEME_ASSETS) ../denver-kmp284-flash-pass1.bin
	@mkdir -p "$(@D)"
	@temp=$$(mktemp -d "$(CURDIR)/build/pack.XXXXXX") && \
	  trap 'rm -rf "$$temp"' EXIT && \
	  python3 pack_flash.py --installer "$<" "$$temp/DestBin.bin" && \
	  mv "$$temp/DestBin.bin" "$@"

-include $(GUI_OBJECTS:.o=.d)
