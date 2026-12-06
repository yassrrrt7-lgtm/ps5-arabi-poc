PS5_PAYLOAD_SDK ?= /tmp/ps5sdk/ps5-payload-sdk
include $(PS5_PAYLOAD_SDK)/toolchain/prospero.mk

TARGET := arabi_hub.elf
SRCS   := arabi_hub.c

all: dashboard_html.h rdr2_menu_pic_blob.h font_lib_efigs_ar_gfx.h $(TARGET)

dashboard_html.h: loader.html
	python3 -c 'data=open("loader.html","rb").read(); open("dashboard_html.h","w").write("static const unsigned char DASHBOARD_HTML[] = {" + ",".join(str(b) for b in data) + "};\nstatic const size_t DASHBOARD_HTML_LEN = " + str(len(data)) + ";\n")'

font_lib_efigs_ar_gfx.h: ../workspace/CUSA08519_synapse/font_lib_efigs_ar.gfx
	python3 -c 'data=open("../workspace/CUSA08519_synapse/font_lib_efigs_ar.gfx","rb").read(); open("font_lib_efigs_ar_gfx.h","w").write("static const unsigned char FONT_LIB_EFIGS_AR_GFX[] = {" + ",".join(str(b) for b in data) + "};\nstatic const size_t FONT_LIB_EFIGS_AR_GFX_LEN = " + str(len(data)) + ";\n")'

rdr2_menu_pic_blob.h: rdr2_menu_pic.c arabi_shaper.c rdr2_hook_types.h
	python3 -c 'import subprocess,tempfile,os; td=tempfile.mkdtemp(); lds=os.path.join(td,"p.ld"); obj=os.path.join(td,"r.o"); elf=os.path.join(td,"r.elf"); bf=os.path.join(td,"r.bin"); open(lds,"w").write("SECTIONS{. = 0x0; .text : {*(.text.entry)*(.text*)*(.rodata*)} /DISCARD/ : {*(.comment)*(.note*)*(.eh_frame*)*(.data*)*(.bss*)}}"); subprocess.check_call(["$(PS5_PAYLOAD_SDK)/bin/clang","-target","x86_64-unknown-freebsd11","-fPIC","-fno-plt","-nostdlib","-ffreestanding","-fno-stack-protector","-O2","-DRDR2_PIC_FLAT","-c","rdr2_menu_pic.c","-o",obj]); subprocess.check_call(["$(PS5_PAYLOAD_SDK)/bin/ld.lld","-T",lds,obj,"-o",elf]); subprocess.check_call(["$(PS5_PAYLOAD_SDK)/bin/llvm-objcopy","-O","binary",elf,bf]); d=open(bf,"rb").read(); open("rdr2_menu_pic_blob.h","w").write("static const unsigned char RDR2_MENU_PIC_BLOB[] = {" + ",".join(str(b) for b in d) + "};\nstatic const size_t RDR2_MENU_PIC_BLOB_LEN = " + str(len(d)) + ";\n")'

$(TARGET): $(SRCS) dashboard_html.h rdr2_menu_pic_blob.h font_lib_efigs_ar_gfx.h
	$(CC) $(CFLAGS) -fPIC -O2 -Wall -c $(SRCS) -o arabi_hub.o
	$(LD) -o $@ arabi_hub.o $(PS5_SYSROOT)/lib/crt1.o -L$(PS5_SYSROOT)/lib -lc -lkernel_web -lSceLibcInternal -lSceNet $(LDFLAGS)
	rm -f arabi_hub.o

clean:
	rm -f $(TARGET) dashboard_html.h rdr2_menu_pic_blob.h font_lib_efigs_ar_gfx.h
