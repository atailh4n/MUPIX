# Only run on the disposable, single-vCPU TCG guest from make test-ist.
# Hardware breakpoints avoid modifying the instruction under test.
set confirm off
set pagination off

define fail_ist
    kill
    quit 1
end

define check_nmi
    set $saved_pc = $pc
    set $saved_sp = $rsp
    set $saved_cs = $cs
    set $saved_gs = $gs_base
    set $n = *(unsigned long long *)&amd64_nmi_count
    hbreak *isr2
    monitor nmi
    continue
    delete
    if $pc != &isr2 || $rsp == $saved_sp - 40 || $rsp < (unsigned long long)&cpus
        echo NMI failed to switch stacks\n
        fail_ist
    end
    if $nmi_sp && $rsp != $nmi_sp
        echo NMI did not use the same IST on this CPU\n
        fail_ist
    end
    set $nmi_sp = $rsp
    # Stop on return to the interrupted instruction, without single
    # stepping over the interrupt itself (which can suppress delivery).
    hbreak *$saved_pc
    continue
    delete
    if $pc != $saved_pc || $rsp != $saved_sp || $cs != $saved_cs || $gs_base != $saved_gs || *(unsigned long long *)&amd64_nmi_count != $n + 1
        echo NMI corrupted the return context or failed to run\n
        fail_ist
    end
    printf "PASS NMI at PC=%#lx CS=%#x GS=%#lx RSP=%#lx\n", $pc, $cs, $gs_base, $rsp
end

set $nmi_sp = 0
hbreak *syscall_entry_64
continue
delete
if $cs != 8 || $gs_base != 0
    fail_ist
end
check_nmi
stepi
if $gs_base != (unsigned long long)&cpus
    fail_ist
end
check_nmi
hbreak *syscall_iret_64
continue
delete
if $cs != 8 || $gs_base != 0
    fail_ist
end
check_nmi
stepi
if ($cs & 3) != 3
    fail_ist
end
check_nmi

# Force a double fault at the next IRETQ, after SWAPGS restored user GS.
# The return frame cannot be read and the #PF frame cannot be pushed.
hbreak *syscall_iret_64
continue
delete
set $fault_pc = $pc
set $rsp = 0
hbreak *amd64_fatal_ist
continue
delete
if $gs_base != 0 || $rdi != 8 || $rsi != $fault_pc || $rdx != 0 || $rsp < (unsigned long long)&cpus || $rsp >= $nmi_sp - 4096
    echo Wrong double-fault frame or stack\n
    fail_ist
end
printf "PASS double fault on separate IST, RIP=%#lx RSP=%#lx\n", $rsi, $rsp
# NMI must not overwrite a live double-fault frame on the other IST.
check_nmi
hbreak *serial_write_char
continue
delete
if $gs_base != 0 || ($rdi & 255) != 10
    fail_ist
end
printf "PASS emergency serial path with user GS\n"
kill
