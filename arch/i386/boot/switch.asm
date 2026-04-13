bits 32

global switch_to_task

switch_to_task:
    ; arg1: uint32_t *old_esp
    ; arg2: uint32_t new_esp

    push ebp
    push ebx
    push esi
    push edi

    mov eax, [esp + 20] ; old_esp
    mov [eax], esp      ; save current esp

    mov esp, [esp + 24] ; new_esp

    pop edi
    pop esi
    pop ebx
    pop ebp

    ret
