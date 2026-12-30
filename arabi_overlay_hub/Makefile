PS5_PAYLOAD_SDK ?= /tmp/ps5sdk/ps5-payload-sdk
BEARSSL_DIR ?= /tmp/bearssl
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

TARGET := arabi_overlay_hub.elf
OBJS   := arabi_overlay_hub.o hub_bridge_137.o arabi_bridge.o

EXTRA_CFLAGS ?=
COMMON_FLAGS := $(CFLAGS) $(EXTRA_CFLAGS) -I$(BEARSSL_DIR)/inc -O2 -Wall -Wextra -Werror

all: $(TARGET)

arabi_overlay_hub.o: arabi_overlay_hub.c arabi_overlay_defs.h hub_bridge_137.h
	$(CC) $(COMMON_FLAGS) -fPIC -c $< -o $@

hub_bridge_137.o: hub_bridge_137.c hub_bridge_137.h
	$(CC) $(COMMON_FLAGS) -fPIC -c $< -o $@

arabi_bridge.o: arabi_bridge.S arabi_overlay_defs.h
	$(CC) $(CFLAGS) -c $< -o $@

$(TARGET): $(OBJS)
	$(LD) -o $@ $(OBJS) $(BEARSSL_DIR)/libbearssl.a $(PS5_SYSROOT)/lib/crt1.o -L$(PS5_SYSROOT)/lib -lc -lkernel_web -lSceLibcInternal -lSceNet $(LDFLAGS)

clean:
	rm -f $(TARGET) $(OBJS)
