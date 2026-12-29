# kernel_afr/arabi_afr/Makefile
#
# Pipeline:
#   1) afr_hook.c + ../common/afr_path.c  → freestanding PIC ELF (hook.ld)
#   2) objcopy -O binary                   → afr_hook.bin   (raw bytes)
#   3) python3                             → afr_hook_blob.h (byte array)
#   4) arabi_afr.c + kldload sources       → arabi_afr.elf  (final loader)
#
# arabi_afr.c includes afr_hook_blob.h directly (no .incbin).
# afr_hook_blob.h is generated from afr_hook.bin, so the chain is:
#   arabi_afr.c  →  afr_hook_blob.h  →  afr_hook.bin  →  afr_hook.elf

PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

KLD_DIR ?= ../PS5_kldload

# ===== Freestanding hook blob build =====
HOOK_CFLAGS  := -O2 -ffreestanding -fno-builtin -fPIC \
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

# Use binutils objcopy (always present on ubuntu-latest via clang deps)
OBJCOPY ?= objcopy

all: $(TARGET)

# 1) Freestanding PIC ELF (uses hook.ld: entries @0x00, state @0x100)
afr_hook.elf: $(HOOK_SRCS) hook.ld
	$(CC) $(HOOK_CFLAGS) $(HOOK_LDFLAGS) -o $@ $(HOOK_SRCS)

# 2) Strip ELF headers → raw binary
afr_hook.bin: afr_hook.elf
	$(OBJCOPY) -O binary $< $@

# 3) Byte-array header consumed by arabi_afr.c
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

# 4) Final loader ELF — depends on generated header
$(TARGET): arabi_afr.c $(KLD_SRCS) afr_hook_blob.h
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ arabi_afr.c $(KLD_SRCS)

clean:
	rm -f $(TARGET) afr_hook.elf afr_hook.bin afr_hook_blob.h

.PHONY: all clean
