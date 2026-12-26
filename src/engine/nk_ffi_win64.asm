; src/engine/nk_ffi_win64.asm
; Zero-RWX Win64 x86_64 C-ABI call trampoline and 64 static callback stubs.
;
; Externs:
;   void nk_ffi_win64_cb_dispatch(u64 slot, void* frame);
;
; Frame layout passed to nk_ffi_win64_cb_dispatch (16-byte aligned base):
;   +0x00: gpr[4]     (rcx, rdx, r8, r9)
;   +0x20: xmm[4]     (xmm0..xmm3 as f64 / raw 64-bit)
;   +0x40: stackArgs  (pointer to caller's 5th+ args: entry_rsp + 0x28)
;   +0x48: retGpr     (written by dispatcher, loaded into rax)
;   +0x50: retXmm     (written by dispatcher, loaded into xmm0)

EXTERN nk_ffi_win64_cb_dispatch:PROC

PUBLIC nk_ffi_win64_call
PUBLIC nk_ffi_win64_cb_table

.code

; void nk_ffi_win64_call(
;     rcx = void* fn,
;     rdx = const uint64_t* gpr4,
;     r8  = const double*   xmm4,
;     r9  = const uint64_t* stackArgs,
;     [rbp+0x30] = uint64_t stackCount,
;     [rbp+0x38] = uint64_t* outRax,
;     [rbp+0x40] = double*   outXmm0
; )
nk_ffi_win64_call PROC
    push rbp
    mov rbp, rsp
    push rbx
    push rsi
    push rdi
    push r12
    push r13
    push r14

    mov r12, rcx                ; fn
    mov r10, rdx                ; gpr4
    mov r11, r8                 ; xmm4
    mov rsi, r9                 ; stackArgs
    mov rbx, qword ptr [rbp+30h]; stackCount
    mov r13, qword ptr [rbp+38h]; outRax
    mov r14, qword ptr [rbp+40h]; outXmm0

    ; Allocate shadow space (32B) + stack args rounded up to 16B
    ; Note: after 7 pushes (rbp + 6 non-vols) + ret addr, rsp is 16B aligned
    mov rax, rbx
    shl rax, 3
    add rax, 20h + 0Fh
    and rax, -10h
    sub rsp, rax

    test rbx, rbx
    jz @no_stack_args
    lea rdi, [rsp+20h]
    mov rcx, rbx
    rep movsq
@no_stack_args:

    test r11, r11
    jz @no_xmm
    movsd xmm0, qword ptr [r11+00h]
    movsd xmm1, qword ptr [r11+08h]
    movsd xmm2, qword ptr [r11+10h]
    movsd xmm3, qword ptr [r11+18h]
@no_xmm:

    test r10, r10
    jz @no_gpr
    mov rcx, qword ptr [r10+00h]
    mov rdx, qword ptr [r10+08h]
    mov r8,  qword ptr [r10+10h]
    mov r9,  qword ptr [r10+18h]
@no_gpr:

    call r12

    test r13, r13
    jz @skip_rax
    mov qword ptr [r13], rax
@skip_rax:
    test r14, r14
    jz @skip_xmm
    movsd qword ptr [r14], xmm0
@skip_xmm:

    lea rsp, [rbp-30h]
    pop r14
    pop r13
    pop r12
    pop rdi
    pop rsi
    pop rbx
    pop rbp
    ret
nk_ffi_win64_call ENDP

; Common callback entry: r10 = slot index
nk_ffi_win64_cb_common PROC
    ; Entry rsp % 16 == 8. Subtract 0x98 (152): new rsp % 16 == 0.
    ; Layout: [rsp+00h..1Fh] shadow space; [rsp+20h..77h] frame (0x58 bytes)
    ; Caller's 5th arg sits at old_rsp + 28h = rsp + 98h + 28h = rsp + 0C0h
    sub rsp, 98h
    mov qword ptr [rsp+20h], rcx
    mov qword ptr [rsp+28h], rdx
    mov qword ptr [rsp+30h], r8
    mov qword ptr [rsp+38h], r9
    movsd qword ptr [rsp+40h], xmm0
    movsd qword ptr [rsp+48h], xmm1
    movsd qword ptr [rsp+50h], xmm2
    movsd qword ptr [rsp+58h], xmm3
    lea rax, [rsp+0C0h]
    mov qword ptr [rsp+60h], rax
    xor eax, eax
    mov qword ptr [rsp+68h], rax
    mov qword ptr [rsp+70h], rax

    mov rcx, r10
    lea rdx, [rsp+20h]
    call nk_ffi_win64_cb_dispatch

    mov rax, qword ptr [rsp+68h]
    movsd xmm0, qword ptr [rsp+70h]
    add rsp, 98h
    ret
nk_ffi_win64_cb_common ENDP

DEF_STUB MACRO idx
nk_ffi_cb_stub_&idx PROC
    mov r10d, idx
    jmp nk_ffi_win64_cb_common
nk_ffi_cb_stub_&idx ENDP
ENDM

i = 0
WHILE i LT 64
    DEF_STUB %i
    i = i + 1
ENDM

DEF_STUB_PTR MACRO idx
    QWORD nk_ffi_cb_stub_&idx
ENDM

.const
ALIGN 8
nk_ffi_win64_cb_table LABEL QWORD
i = 0
WHILE i LT 64
    DEF_STUB_PTR %i
    i = i + 1
ENDM

END
