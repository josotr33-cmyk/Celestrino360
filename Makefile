XSDK_DIR := /workspace/xsdk
TOOLCHAIN := $(HOME)/xsdk-gcc/bin
CC := $(TOOLCHAIN)/powerpc-xsdk-elf-gcc

BUILD_DIR := /workspace/wave360/build
SRC_DIR := /workspace/wave360/src
SHADER_DIR := /workspace/wave360/shaders
TOOLS_DIR := /workspace/wave360/tools

SHADERS := $(SHADER_DIR)/bg.vert $(SHADER_DIR)/bg.frag \
           $(SHADER_DIR)/ui.vert $(SHADER_DIR)/ui.frag \
           $(SHADER_DIR)/art.vert $(SHADER_DIR)/art.frag \
           $(SHADER_DIR)/font.vert $(SHADER_DIR)/font.frag

SHADER_HEADER := $(BUILD_DIR)/wave360_shaders.h
FONT_HEADER := $(BUILD_DIR)/ui_font_atlas.h

SRCS := $(SRC_DIR)/fast_io.c \
        $(SRC_DIR)/playlists.c \
        $(SRC_DIR)/browser.c \
        $(SRC_DIR)/metadata.c \
        $(SRC_DIR)/audio_engine.c \
        $(SRC_DIR)/cover_net.c \
        $(SRC_DIR)/lyrics.c \
        $(SRC_DIR)/ftp_server.c \
        $(SRC_DIR)/qrcode.c \
        $(SRC_DIR)/web_cast.c \
        $(SRC_DIR)/ui_font.c \
        $(SRC_DIR)/ui_gpu.c \
        $(SRC_DIR)/main.c

OBJS := $(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(SRCS))

CFLAGS := -mcpu=cell -fno-pic -std=gnu17 -O2 -Wall -Wextra \
          -Wno-unused-function -Wno-unused-parameter -Wno-format-truncation \
          -I$(XSDK_DIR)/include -I$(SRC_DIR) -I$(BUILD_DIR)

LDFLAGS := -static -nostdlib -T $(XSDK_DIR)/src/xsdk.ld
LDLIBS := -Wl,--start-group $(XSDK_DIR)/build/libxsdk.a -lc -lm -lgcc -Wl,--end-group

ELF := $(BUILD_DIR)/Celestrino360.elf
XEX := /workspace/Celestrino360.xex

.PHONY: all clean verify

all: $(XEX)

$(BUILD_DIR):
	mkdir -p $(BUILD_DIR)

$(SHADER_HEADER): $(SHADERS) | $(BUILD_DIR)
	python3 $(XSDK_DIR)/tools/build_shaders.py --glslang /usr/bin/glslang --output $@ $(SHADERS)

$(FONT_HEADER): $(TOOLS_DIR)/gen_ui_font.py | $(BUILD_DIR)
	python3 $(TOOLS_DIR)/gen_ui_font.py --output $@ --preview $(BUILD_DIR)/ui_font_atlas_preview.png

$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c $(SHADER_HEADER) $(FONT_HEADER) | $(BUILD_DIR)
	$(CC) $(CFLAGS) -c $< -o $@

$(ELF): $(OBJS) $(XSDK_DIR)/build/libxsdk.a
	$(CC) $(LDFLAGS) $(OBJS) $(LDLIBS) -o $@

$(XEX): $(ELF)
	python3 $(XSDK_DIR)/tools/elf2xex.py \
		--title-id 0x57563336 \
		--title-name "Celestrino 360" \
		--version 1.6.6.0 \
		$< $@

verify: $(XEX)
	$(TOOLCHAIN)/powerpc-xsdk-elf-objdump -d $(ELF) | python3 $(XSDK_DIR)/tools/xenia_scan.py
	ls -lh $(ELF) $(XEX)

clean:
	rm -rf $(BUILD_DIR)/*.o $(ELF) $(XEX)
