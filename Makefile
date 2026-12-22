# kaiHEN plugin: on-device Crunchyroll -> KAA/Krussdomi bridge.
# Build with the Switch 2 devkit (libounce + libkaihen + portlibs/switch).
ifeq ($(strip $(DEVKITPRO)),)
$(error "Please set DEVKITPRO in your environment")
endif

TARGET := crunchybridge
BUILD := build
PREFIX := $(DEVKITPRO)/devkitA64/bin/aarch64-none-elf-
include $(DEVKITPRO)/libounce/switch2_cpu.mk
ARCH := $(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS := $(ARCH) -std=gnu11 -O2 -Wall -Wextra -ffunction-sections -fdata-sections \
    -D__SWITCH__ -D__SWITCH2__ -DCURL_STATICLIB \
    -I$(DEVKITPRO)/portlibs/switch2/include \
    -I$(DEVKITPRO)/portlibs/switch/include \
    -I$(DEVKITPRO)/libounce/include
LDFLAGS := $(ARCH) -specs=$(DEVKITPRO)/libounce/switch.specs -Wl,--gc-sections
LIBS := -L$(DEVKITPRO)/portlibs/switch/lib -L$(DEVKITPRO)/portlibs/switch2/lib \
    -L$(DEVKITPRO)/libounce/lib -lcurl -lz -lkaihen_plugin -lounce_core

SRCS := main.c bridge.c provider.c hls_bridge.c tsremux.c subs.c httpc.c json.c util.c wasabi.c store.c cache.c
OBJS := $(addprefix $(BUILD)/,$(SRCS:.c=.o))

all: $(TARGET).nso sdcard

$(BUILD):
	mkdir -p $@

$(BUILD)/%.o: source/%.c | $(BUILD)
	$(PREFIX)gcc $(CFLAGS) -c $< -o $@

$(BUILD)/$(TARGET).elf: $(OBJS)
	$(PREFIX)gcc $(LDFLAGS) $^ $(LIBS) -o $@

$(TARGET).nso: $(BUILD)/$(TARGET).elf
	$(DEVKITPRO)/tools/bin/elf2nso $< $@

sdcard: $(TARGET).nso
	mkdir -p sdcard/kaihen/plugins
	cp $(TARGET).nso sdcard/kaihen/plugins/$(TARGET).nso

clean:
	rm -rf $(BUILD) $(TARGET).nso

.PHONY: all sdcard clean
