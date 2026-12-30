PS5_PAYLOAD_SDK ?= /tmp/ps5sdk/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

TARGET := app0_overlay_probe.elf
SRCS   := app0_overlay_probe.c

EXTRA_CFLAGS ?=

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -O2 -Wall -Wextra -Werror -o $@ $(SRCS) $(LDFLAGS)

clean:
	rm -f $(TARGET) app0_overlay_probe.o
