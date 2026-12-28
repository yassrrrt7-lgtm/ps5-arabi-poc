PS5_PAYLOAD_SDK ?= /tmp/ps5sdk/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

TARGET := kprobe_550.elf
SRCS   := kprobe_550.c

EXTRA_CFLAGS ?=

all: $(TARGET)

$(TARGET): $(SRCS)
	$(CC) $(CFLAGS) $(EXTRA_CFLAGS) -O2 -Wall -Wextra -Werror -o $@ $(SRCS) $(LDFLAGS)

clean:
	rm -f $(TARGET) kprobe_550.o
