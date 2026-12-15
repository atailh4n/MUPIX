bits 32

%define SAVED_REGS_SIZE 16

%define ARG_OLD_ESP (SAVED_REGS_SIZE + 4)
%define ARG_NEW_ESP (SAVED_REGS_SIZE + 8)

global switch_to_task

switch_to_task:

    push ebp
    push ebx
    push esi
    push edi
    

    mov eax, [esp + ARG_OLD_ESP]
    mov edx, [esp + ARG_NEW_ESP]
    
    mov [eax], esp          ; save current esp
    
    mov esp, edx            ; switch to new stack
    
    pop edi
    pop esi
    pop ebx
    pop ebp
    
    ret