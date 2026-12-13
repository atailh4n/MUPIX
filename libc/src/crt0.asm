bits 32
global _start
global __syscall6_raw
extern main
extern exit
extern getrandom
extern __stack_chk_guard

_start:
    ; Seed the stack-protector canary before any protected C function.
    ; getrandom(void *buf, size_t len): cdecl, len pushed first.
    mov eax, __stack_chk_guard
    push dword 4
    push eax
    call getrandom
    add esp, 8
    ; A zero guard would disable the check; force a non-zero value.
    cmp dword [__stack_chk_guard], 0
    jne .guard_ok
    mov dword [__stack_chk_guard], 0x9e3779b9
.guard_ok:
    ; The kernel enters user mode with esp pointing at argc; the argv
    ; pointer array (NULL terminated) follows, then the envp array, then
    ; the auxiliary vector ({type, value} pairs, AT_NULL terminated).
    mov eax, [esp]          ; argc
    lea ecx, [esp+4]        ; argv
    lea edx, [ecx+eax*4+4]  ; envp = argv + (argc + 1) * 4
    push edx
    push ecx
    push eax
    call main
    push eax
    call exit
    hlt

; Six-argument raw syscall (send/call): number plus five words.
; cdecl arguments are at [esp+4]..[esp+24] on entry; after saving the
; callee-saved registers the last one (ebp) is loaded from [esp+44].
; The public syscall6 wrapper in libc/src/errno.c applies errno.
;
; uintptr_t __syscall6_raw(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
;                          uintptr_t d, uintptr_t e, uintptr_t f);
__syscall6_raw:
    push ebp
    push ebx
    push esi
    push edi
    mov eax, [esp+20]
    mov ebx, [esp+24]
    mov ecx, [esp+28]
    mov edx, [esp+32]
    mov esi, [esp+36]
    mov edi, [esp+40]
    mov ebp, [esp+44]
    int 0x80
    pop edi
    pop esi
    pop ebx
    pop ebp
    ret
