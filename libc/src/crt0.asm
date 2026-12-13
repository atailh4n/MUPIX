bits 32
global _start
global syscall6
extern main
extern exit

_start:
    call main
    push eax
    call exit
    hlt

; Six-argument raw syscall (send/call): number plus five words.
; cdecl arguments are at [esp+4]..[esp+24] on entry; after saving the
; callee-saved registers the last one (ebp) is loaded from [esp+44].
;
; uintptr_t syscall6(uintptr_t num, uintptr_t a, uintptr_t b, uintptr_t c,
;                    uintptr_t d, uintptr_t e, uintptr_t f);
syscall6:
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
