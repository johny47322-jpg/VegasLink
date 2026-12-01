# Builds vegaslink.xex, the DashLaunch plugin, with xenosworks/xsdk's toolchain.
#   make XSDK=/path/to/xsdk TOOLCHAIN=/path/to/xsdk-gcc/bin/powerpc-xsdk-elf-
# xsdk's own `make build/libxsdk_plugin.a` is built first (see build.sh).

XSDK ?= $(HOME)/xsdk
TOOLCHAIN ?= $(HOME)/xsdk-gcc/bin/powerpc-xsdk-elf-
# Where it loads: 4 KB pages in 0x90000000-0x9FFFFFFF, clear of every other module; 0x91429000-0x91680000 holds
# no system module on kernel 17559 (xsdk docs/GUIDE.md, "Plugins"), and xsdk's exfat plugin is at 0x91580000.
BASE ?= 0x91440000

CC := $(TOOLCHAIN)gcc
OBJDUMP := $(TOOLCHAIN)objdump
BUILD := build
ROOT := ../..

CFLAGS := -mcpu=cell -fno-pic -std=gnu17 -O2 -g -Wall -Wextra -I$(XSDK)/include \
	-msoft-float -mno-altivec -fno-tree-loop-distribute-patterns
SOURCES := vegaslink_plugin.c $(ROOT)/crossplay/console/xbx_host.c $(ROOT)/crossplay/console/xbx_filter.c $(ROOT)/crossplay/common/vlcrypto.c
OBJECTS := $(addprefix $(BUILD)/,$(notdir $(SOURCES:.c=.o)))

all: $(BUILD)/vegaslink.xex

$(BUILD)/%.o: %.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/%.o: $(ROOT)/crossplay/console/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@
$(BUILD)/%.o: $(ROOT)/crossplay/common/%.c | $(BUILD)
	$(CC) $(CFLAGS) -c $< -o $@

$(BUILD)/vegaslink.elf: $(OBJECTS) $(XSDK)/build/libxsdk_plugin.a
	$(CC) -static -nostdlib -T $(XSDK)/src/xsdk_plugin.ld -Wl,--defsym=xsdk_plugin_base=$(BASE) \
		-Wl,-Map,$(BUILD)/vegaslink.map -o $@ $(OBJECTS) $(XSDK)/build/libxsdk_plugin.a -lc -lgcc
	$(OBJDUMP) -d $@ | python3 $(XSDK)/tools/check_plugin.py

$(BUILD)/vegaslink.xex: $(BUILD)/vegaslink.elf
	python3 $(XSDK)/tools/elf2xex.py --dll $(BASE) $< $@

$(BUILD):
	mkdir -p $@

clean:
	rm -rf $(BUILD)

.PHONY: all clean
