# Builds padtest.nro, the virtual controller test.
include $(DEVKITPRO)/libounce/switch2_rules

ARCH := $(SWITCH2_CPU) -mtp=soft -fPIE

padtest.nro: padtest.elf
	@nacptool --create "padtest" "sshd-switch2" "1" padtest.nacp
	@elf2nro $< $@ --nacp=padtest.nacp --icon=$(LIBNX)/default_icon.jpg && echo "built ... $@"

padtest.elf: main.c
	$(CC) -g -Wall -O2 $(ARCH) -D__SWITCH__ -D__SWITCH2__ -I$(LIBNX)/include $< \
		-specs=$(LIBNX)/switch.specs -L$(LIBNX)/lib -lnx -lm -o $@
