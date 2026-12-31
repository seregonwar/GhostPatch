# CheatRunner-ng - PS5 cheat runner focused on PS-Game-Patch XML
#
# Firmware support: 14.42 uses the GPU DMA + DMAP backends; 10.01 (and other
# firmwares known to the SDK) uses the DMAP backend only (the 14.42-only GPU
# path is disabled at runtime).
#
# Build:
#   make                 -> build/CheatRunner-ng.elf
#   make test            -> host self-test (parser + planning engine)
#   make clean
#
# PS5_PAYLOAD_SDK must point to a ps5-payload-sdk that has 14.42 and 10.01
# support (ps5-payload-dev/sdk master, crt/kernel.c cases 0x14420000 and
# 0x10010000).

VERSION ?= 0.1.0
BUILD   := build
TARGET  := $(BUILD)/CheatRunner-ng.elf

PS5_PAYLOAD_SDK ?=
SDK_ROOT := $(patsubst %/toolchain/prospero.mk,%,$(firstword \
  $(wildcard /opt/ps5-payload-sdk/toolchain/prospero.mk) \
  $(wildcard $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk) \
  $(wildcard ps5-payload-sdk/toolchain/prospero.mk)))
ifneq ($(filter test clean,$(MAKECMDGOALS)),)
# Host tests and clean do not need the PS5 SDK.
else
ifeq ($(SDK_ROOT),)
$(error PS5 payload SDK not found; set PS5_PAYLOAD_SDK to a 14.42-capable SDK)
endif
endif

CC     := $(SDK_ROOT)/bin/prospero-clang
STRIP  := $(SDK_ROOT)/bin/prospero-strip

SRC_C  := $(wildcard src/*.c)
HDRS   := $(wildcard src/*.h)
OBJS   := $(patsubst src/%.c,$(BUILD)/obj/%.o,$(SRC_C))
CFLAGS := -O2 -Wall -Wextra -Werror -pthread -I$(BUILD) -Isrc -DCHEATRUNNER_VERSION=\"$(VERSION)\" -DCR_VERSION=\"$(VERSION)\"
LDFLAGS := -pthread -Wl,--gc-sections

.PHONY: all clean test
all: $(TARGET)

$(TARGET): $(OBJS) | $(BUILD)
	$(CC) $(LDFLAGS) -o $@ $(OBJS)
	@if [ -x "$(STRIP)" ]; then $(STRIP) --strip-all $@; fi
	@echo "built $@"

$(BUILD)/obj/%.o: src/%.c $(HDRS) $(BUILD)/web_index.h | $(BUILD)
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/web_index.h: web/index.html tools/gen_web.py | $(BUILD)
	python3 tools/gen_web.py web/index.html $@

$(BUILD):
	@mkdir -p $(BUILD)

test: | $(BUILD)
	cc -O1 -g -Wall -Wextra -Werror -Isrc tools/selftest.c src/game_patch.c src/patch_engine.c -o $(BUILD)/selftest
	$(BUILD)/selftest $(wildcard ../ps-game-patch/patches/xml_prospero/*.xml)

clean:
	rm -rf $(BUILD)
