# Builds sshd.nso, sshd as a kaiHEN plugin, from the same source as sshd.nro.
# Needs libounce and libkaihen from ounce-devkit.
include $(DEVKITPRO)/libounce/switch2_rules

ARCH   := $(SWITCH2_CPU) -mtp=soft -fPIE
CFLAGS := -g -Wall -O2 -ffunction-sections -fdata-sections $(ARCH) \
          -D__SWITCH__ -D__SWITCH2__ -DWOLFSSL_USER_SETTINGS -DPLUGIN \
          -Iinclude -Ilib/wolfssl -Ilib/wolfssh -I$(PORTLIBS_SWITCH2)/include -I$(LIBNX)/include
# ounce_core: libounce without mimalloc, whose fixed costs do not fit a small heap.
LIBS   := -Llibwolf/lib -L$(PORTLIBS_SWITCH2)/lib -L$(LIBNX)/lib -lwolf -lkaihen_plugin -lounce_core -lm

sshd.nso: build/plugin.elf
	@elf2nso $< $@ && echo "built ... $@"

build/plugin.elf: source/main.c include/user_settings.h libwolf/lib/libwolf.a
	@mkdir -p $(@D)
	$(CC) $(CFLAGS) $< -specs=$(LIBNX)/switch.specs -Wl,--gc-sections $(LIBS) -o $@

libwolf/lib/libwolf.a:
	@$(MAKE) --no-print-directory -f wolf.mk

.PHONY: libwolf/lib/libwolf.a
