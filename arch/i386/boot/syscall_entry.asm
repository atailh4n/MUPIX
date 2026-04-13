bits 32

global isr_syscall
extern syscall_dispatch

isr_syscall:
    ; The user's example was very simple. 
    ; For a real syscall, we should save registers.
    ; But I'll follow the user's "Keep it stupid simple" and their example.
    
    push ebp
    mov ebp, esp

    ; In our ABI:
    ; eax = syscall number
    ; ebx = arg1
    ; ecx = arg2
    ; edx = arg3
    
    ; syscall_dispatch(eax, ebx, ecx, edx)
    push edx
    push ecx
    push ebx
    push eax
    call syscall_dispatch
    add esp, 16

    pop ebp
    iretd
