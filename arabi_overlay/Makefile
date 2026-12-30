PS5_PAYLOAD_SDK ?= /tmp/ps5sdk/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

TARGET := arabi_overlay.elf
SRCS   := arabi_overlay.c arabi_bridge.S

EXTRA_CFLAGS ?=

all: $(TARGET)

$(TARGET): $(SRCS) arabi_overlay_defs.h
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -O2 -Wall -Wextra -Werror -o $@ $(SRCS) $(LDFLAGS)

clean:
	rm -f $(TARGET) arabi_overlay.o arabi_bridge.o
