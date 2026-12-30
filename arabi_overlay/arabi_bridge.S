/*
 * arabi_bridge.S — Position-independent bridge copied into SceShellCore
 * executable memory (XOM-safe: all pointers encoded as movabsq immediates).
 *
 * Hooks:
 *   1. launchApp (absolute jump -> arabi_bridge_launch_hook -> trampoline)
 *   2. sceApplicationSpawn2 call (rel32 call -> arabi_bridge_sandbox_hook -> original)
 *
 * Talks synchronously to /system_tmp/arabi_overlay.sock (0ms before eboot.bin).
 */
#include "arabi_overlay_defs.h"

    .text
    .p2align 4
    .global arabi_bridge_blob_start
    .global arabi_bridge_blob_end
    .global arabi_bridge_launch_hook
    .global arabi_bridge_sandbox_hook
    .global arabi_bridge_sandbox_original
    .global arabi_bridge_launch_trampoline
    .global arabi_bridge_socket
    .global arabi_bridge_setsockopt
    .global arabi_bridge_connect
    .global arabi_bridge_read
    .global arabi_bridge_write
    .global arabi_bridge_close

    .macro bridge_call_import slot
    .byte 0x49, 0xbb               /* movabsq $address, %r11 */
\slot:
    .quad 0
    call *%r11
    .endm

arabi_bridge_blob_start:
    /* Unique 4-byte marker distinguishing arabi_overlay from other bridges */
    .byte 0x66, 0x90
    .byte 0x66, 0x90
arabi_bridge_launch_hook:
    pushq %rbx
    pushq %r12
    movq %rsi, %r12
    pushq %rdi
    pushq %rsi
    pushq %rdx
    pushq %rcx
    pushq %r8
    pushq %r9
    subq $8, %rsp
    movl $ARABI_REQ_LAUNCH_VALUE, %edi
    /* %rsi still contains title_id */
    call arabi_bridge_exchange
    addq $8, %rsp
    popq %r9
    popq %r8
    popq %rcx
    popq %rdx
    popq %rsi
    popq %rdi
    subq $8, %rsp
    call .Llaunch_trampoline
    addq $8, %rsp
    movq %rax, %rbx
    testl %eax, %eax
    jns 1f
    movl $ARABI_REQ_LAUNCH_FAILED_VALUE, %edi
    movq %r12, %rsi
    subq $8, %rsp
    call arabi_bridge_exchange
    addq $8, %rsp
1:
    movq %rbx, %rax
    popq %r12
    popq %rbx
    ret

    .p2align 4
arabi_bridge_sandbox_hook:
    pushq %rdi
    pushq %rsi
    pushq %rdx
    pushq %rcx
    pushq %r8
    pushq %r9
    subq $8, %rsp
    movl $ARABI_REQ_SANDBOX_READY_VALUE, %edi
    xorl %esi, %esi
    call arabi_bridge_exchange
    addq $8, %rsp
    popq %r9
    popq %r8
    popq %rcx
    popq %rdx
    popq %rsi
    popq %rdi
    .byte 0x49, 0xbb               /* movabsq $original, %r11 */
arabi_bridge_sandbox_original:
    .quad 0
    jmp *%r11

    .p2align 4
/* int exchange(uint16_t operation, const char *title_id) */
arabi_bridge_exchange:
    pushq %rbp
    movq %rsp, %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    subq $120, %rsp                /* 24 + 120 = 144 (16-byte aligned) */

    /* Zero and fill 40-byte request at -64(%rbp)..-25(%rbp) */
    pxor %xmm0, %xmm0
    movups %xmm0, -64(%rbp)
    movups %xmm0, -48(%rbp)
    movq $0, -32(%rbp)
    movl $ARABI_OVERLAY_PROTOCOL_MAGIC, -64(%rbp)
    movw $ARABI_OVERLAY_PROTOCOL_VERSION, -60(%rbp)
    movw %di, -58(%rbp)
    testq %rsi, %rsi
    je 2f
    leaq -56(%rbp), %rdi
    movl $(ARABI_REQ_TITLE_ID_SIZE - 1), %ecx
1:
    movb (%rsi), %al
    testb %al, %al
    je 2f
    movb %al, (%rdi)
    incq %rsi
    incq %rdi
    decl %ecx
    jne 1b
2:
    /* Use libkernel_sys wrappers — direct syscalls from SceShellCore are fatal. */
    movl $1, %edi                  /* AF_UNIX */
    movl $1, %esi                  /* SOCK_STREAM */
    xorl %edx, %edx
    bridge_call_import arabi_bridge_socket
    testl %eax, %eax
    js 8f
    movl %eax, %ebx

    /* Bound send/receive timeouts so ShellCore IPC queue cannot stall. */
    movq $ARABI_BRIDGE_IO_TIMEOUT_SEC, -96(%rbp)
    cmpw $ARABI_REQ_SANDBOX_READY_VALUE, -58(%rbp)
    jne 6f
    movq $ARABI_BRIDGE_SANDBOX_TIMEOUT_SEC, -96(%rbp)
6:
    movq $0, -88(%rbp)
    movl %ebx, %edi
    movl $ARABI_BRIDGE_SOL_SOCKET, %esi
    movl $ARABI_BRIDGE_SO_SNDTIMEO, %edx
    leaq -96(%rbp), %rcx
    movl $ARABI_BRIDGE_TIMEVAL_SIZE, %r8d
    .byte 0x49, 0xbd               /* movabsq $address, %r13 */
arabi_bridge_setsockopt:
    .quad 0
    call *%r13
    testl %eax, %eax
    jne 7f
    movl %ebx, %edi
    movl $ARABI_BRIDGE_SOL_SOCKET, %esi
    movl $ARABI_BRIDGE_SO_RCVTIMEO, %edx
    leaq -96(%rbp), %rcx
    movl $ARABI_BRIDGE_TIMEVAL_SIZE, %r8d
    call *%r13
    testl %eax, %eax
    jne 7f

    /* Build { 33, AF_UNIX(1), "/system_tmp/arabi_overlay.sock\0" } at -144(%rbp) */
    movabsq $0x65747379732f0121, %rax
    movq %rax, -144(%rbp)
    movabsq $0x72612f706d745f6d, %rax
    movq %rax, -136(%rbp)
    movabsq $0x7265766f5f696261, %rax
    movq %rax, -128(%rbp)
    movabsq $0x6b636f732e79616c, %rax
    movq %rax, -120(%rbp)
    xorl %eax, %eax
    movq %rax, -112(%rbp)

    /* connect(fd, &sockaddr, 33) */
    movl %ebx, %edi
    leaq -144(%rbp), %rsi
    movl $ARABI_BRIDGE_SOCKADDR_SIZE, %edx
    bridge_call_import arabi_bridge_connect
    testl %eax, %eax
    jne 7f

    /* write(fd, &request, 40) */
    movl %ebx, %edi
    leaq -64(%rbp), %rsi
    movl $ARABI_REQ_SIZE, %edx
    bridge_call_import arabi_bridge_write
    cmpq $ARABI_REQ_SIZE, %rax
    jne 7f

    /* read(fd, &response, 4) */
    movl %ebx, %edi
    leaq -68(%rbp), %rsi
    movl $ARABI_RESP_SIZE, %edx
    bridge_call_import arabi_bridge_read
    cmpq $ARABI_RESP_SIZE, %rax
    jne 7f
    movl -68(%rbp), %r12d
    jmp 5f
7:
    movl $5, %r12d                 /* EIO */
5:
    movl %ebx, %edi
    bridge_call_import arabi_bridge_close
    movl %r12d, %eax
    jmp 9f
8:
    movl $5, %eax
9:
    addq $120, %rsp
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret

    .p2align 4
.Llaunch_trampoline:
arabi_bridge_launch_trampoline:
    .fill ARABI_BRIDGE_TRAMPOLINE_SIZE, 1, 0x90

    .p2align 3
arabi_bridge_blob_end:
    .section .note.GNU-stack,"",@progbits
