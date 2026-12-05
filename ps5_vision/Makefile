PS5_PAYLOAD_SDK ?= /tmp/ps5sdk/ps5-payload-sdk
CLANG := $(PS5_PAYLOAD_SDK)/bin/prospero-clang
LLD   := $(PS5_PAYLOAD_SDK)/bin/prospero-lld
LIBD  := $(PS5_PAYLOAD_SDK)/target/lib

all: arabi_vision.elf

arabi_vision_shellui.elf: arabi_vision_shellui.c
	$(CLANG) -O2 -fPIC -Wall -c arabi_vision_shellui.c -o /tmp/av_shellui.o
	$(LLD) --shared -e elf_main -o $@ /tmp/av_shellui.o -L$(LIBD) -lc -lkernel_sys -lSceLibcInternal -lSceNet
	rm -f /tmp/av_shellui.o

shellui_payload_blob.h: arabi_vision_shellui.elf
	python3 -c 'd=open("arabi_vision_shellui.elf","rb").read(); open("shellui_payload_blob.h","w").write("static const unsigned char SHELLUI_PAYLOAD_ELF[] = {" + ",".join(str(b) for b in d) + "};\nstatic const size_t SHELLUI_PAYLOAD_LEN = " + str(len(d)) + ";\n")'

arabi_vision.elf: arabi_vision.c shellui_payload_blob.h
	$(CLANG) -O2 -fPIC -Wall -c arabi_vision.c -o /tmp/av_ctrl.o
	$(LLD) -o $@ $(LIBD)/crt1.o /tmp/av_ctrl.o -L$(LIBD) -lc -lkernel_web -lSceLibcInternal -lSceNet
	rm -f /tmp/av_ctrl.o

clean:
	rm -f arabi_vision_shellui.elf shellui_payload_blob.h arabi_vision.elf
