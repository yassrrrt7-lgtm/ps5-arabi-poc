# kernel_afr/arabi_afr/Makefile
#
# NOTE: -fvisibility=hidden + -fno-jump-tables are MANDATORY for the hook:
#       the raw blob is loaded at an arbitrary kernel VA (e.g. 0xffffff80...),
#       so it must contain ZERO GOT/PLT relocations (they would still hold
#       VMA 0x0 addresses and cause an instant kernel page fault on first use).

PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

KLD_DIR ?= ../PS5_kldload

# ===== Freestanding hook blob build =====
HOOK_CFLAGS  := -O2 -ffreestanding -fno-builtin -fPIC \
                -fvisibility=hidden \
                -fno-jump-tables \
                -fno-stack-protector \
                -fno-asynchronous-unwind-tables -fno-unwind-tables \
                -Wall -Wextra -Wno-unused-parameter
HOOK_LDFLAGS := -Wl,-T,hook.ld -Wl,--build-id=none \
                -nostdlib -nostartfiles
HOOK_SRCS    := afr_hook.c ../common/afr_path.c

# ===== Loader build =====
CFLAGS  += -O0 -Wall -Wextra -I$(KLD_DIR)/include -I$(KLD_DIR)/src -I.
KLD_SRCS := $(KLD_DIR)/src/kprim.c $(KLD_DIR)/src/page.c $(KLD_DIR)/src/notify.c
TARGET   := arabi_afr.elf

OBJCOPY ?= objcopy
READELF ?= readelf
OBJDUMP ?= objdump

# check runs FIRST so a bad hook blob fails the build before ELF is produced
all: check $(TARGET)

afr_hook.elf: $(HOOK_SRCS) hook.ld
	$(CC) $(HOOK_CFLAGS) $(HOOK_LDFLAGS) -o $@ $(HOOK_SRCS)

afr_hook.bin: afr_hook.elf
	$(OBJCOPY) -O binary $< $@

afr_hook_blob.h: afr_hook.bin
	@python3 -c 'import sys; \
	  d = open(sys.argv[1], "rb").read(); \
	  lines = ["#ifndef AFR_HOOK_BLOB_H", \
	           "#define AFR_HOOK_BLOB_H", \
	           "#include <stdint.h>", \
	           "#include <stddef.h>", \
	           "static const uint8_t afr_hook_blob[] = {"]; \
	  lines += ["  " + ",".join("0x%02x" % b for b in d[i:i+16]) + "," \
	            for i in range(0, len(d), 16)]; \
	  lines += ["};", \
	            "static const size_t afr_hook_blob_size = %d;" % len(d), \
	            "#endif"]; \
	  sys.stdout.write("\n".join(lines) + "\n")' $< > $@

$(TARGET): arabi_afr.c $(KLD_SRCS) afr_hook_blob.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ arabi_afr.c $(KLD_SRCS)

# fail build if .got/.plt/dynamic relocs slipped in
check: afr_hook.elf
	@echo "== checking afr_hook.elf for GOT/PLT/relocations =="
	@if $(READELF) -S $< | grep -qiE '\.(got|plt)\b'; then \
	  echo "ERROR: .got/.plt section present in afr_hook.elf"; \
	  $(READELF) -S $<; exit 1; \
	fi
	@if $(OBJDUMP) -d $< | grep -qiE 'GOTPCREL|@PLT'; then \
	  echo "ERROR: GOT/PLT reference found in afr_hook.elf"; \
	  $(OBJDUMP) -d $< | grep -iE 'GOTPCREL|@PLT' | head -n 20; exit 1; \
	fi
	@if $(READELF) -r $< | grep -qE 'R_X86_64_(GLOB_DAT|JUMP_SLOT|RELATIVE)'; then \
	  echo "ERROR: dynamic relocation present in afr_hook.elf"; \
	  $(READELF) -r $<; exit 1; \
	fi
	@echo "check OK: afr_hook.elf has no GOT/PLT/relocations"

clean:
	rm -f $(TARGET) afr_hook.elf afr_hook.bin afr_hook_blob.h

.PHONY: all check clean
