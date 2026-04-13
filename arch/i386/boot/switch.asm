bits 32

global switch_to_task

switch_to_task:
    push ebp
    push ebx
    push esi
    push edi
    
    mov eax, [esp + 20]     ; old_esp pointer
    mov edx, [esp + 24]     ; new_esp value
    
    mov [eax], esp          ; save current esp
    
    mov esp, edx            ; switch to new stack
    
    pop edi
    pop esi
    pop ebx
    pop ebp
    
    ret