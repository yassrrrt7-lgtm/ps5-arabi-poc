PS5_PAYLOAD_SDK ?= /opt/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

KLD_DIR ?= ../PS5_kldload
CFLAGS  += -O0 -Wall -Wextra -I$(KLD_DIR)/include -I$(KLD_DIR)/src

KLD_SRCS := $(KLD_DIR)/src/kprim.c $(KLD_DIR)/src/page.c $(KLD_DIR)/src/notify.c
TARGET   := stage2_hook_test.elf

all: $(TARGET)

$(TARGET): stage2_hook_test.c $(KLD_SRCS)
	$(CC) $(CFLAGS) $(LDFLAGS) -o $@ $^

clean:
	rm -f $(TARGET)
