// SPDX-License-Identifier: GPL-2.0-only
/*
 * Copyright (C) 2026 Ata İlhan Köktürk and MUPIX Contributors
 */
#include <stdint.h>
#include <string.h>

#include <arch/gdt.h>
#include <arch/idt.h>
#include <arch/percpu.h>
#include <arch/spinlock.h>
#include <arch/tls.h>

#include <arch/paging.h>
#include <kernel/errno.h>
#include <kernel/process.h>
#include <kernel/sched.h>
#include <kernel/syscall.h>
#include <kernel/tls.h>

/*
 * Per-process LDT and %gs-based TLS (i386).
 *
 * WHY A PER-PROCESS LDT
 *
 * Until now the LDT was one global array shared by every address space.
 * TLS needs one descriptor per thread, so the LDT moves into process_t:
 * threads of one process share it (like Linux's per-mm LDT), and a fork
 * copies it (the TLS blocks are copied with the address space, so the
 * copied base addresses stay valid).
 *
 * The GDT's LDT descriptor (entry 6, selector 0x30) is per CPU, so it is
 * rewritten whenever the CPU switches to a process whose LDT is not the
 * one it has loaded.  arch_ldt_activate() caches (process, generation) in
 * struct cpu and only issues `lldt` on a change; a generation counter
 * bumps on every LDT modification so a changed entry is never missed.
 *
 * DESCRIPTOR CACHING
 *
 * The CPU caches the descriptor a segment register points at.  Changing
 * LDT memory (or loading a new LDT) does NOT update that cache: %gs must
 * be reloaded.  Every return to user mode therefore goes through
 * arch_user_return_gs(), which activates the current LDT and rewrites the
 * saved %gs in the trap frame before the assembly pops it.
 *
 * LOCKING
 *
 * ldt_lock (a process field) serializes LDT writes: two threads of one
 * process may call set_thread_area or exit at the same time on different
 * CPUs.  The per-CPU activation cache needs no lock (only its own CPU
 * touches it); generations are read atomically.
 */

/* One globally unique value per LDT change: a stale per-CPU cache entry
 * can never match after a wrap-free 32-bit counter step. */
static uint32_t ldt_generation_counter;

static int tls_index(uint16_t selector);

static uint32_t ldt_new_generation(void)
{
    return __atomic_add_fetch(&ldt_generation_counter, 1, __ATOMIC_RELAXED);
}

/* The LDT the GDT points at before the first process is activated. */
static struct gdt_entry boot_ldt[LDT_ENTRY_COUNT];

/* Raw descriptor write (same encoding as gdt_set_gate). */
static void ldt_write(struct gdt_entry *e, uint32_t base, uint32_t limit,
                      uint8_t access, uint8_t gran)
{
    e->base_low = (uint16_t)(base & 0xFFFF);
    e->base_middle = (uint8_t)((base >> 16) & 0xFF);
    e->base_high = (uint8_t)((base >> 24) & 0xFF);

    e->limit_low = (uint16_t)(limit & 0xFFFF);
    e->granularity = (uint8_t)((limit >> 16) & 0x0F);
    e->granularity |= gran & 0xF0;
    e->access = access;
}

static void ldt_init_base_entries(struct gdt_entry *ldt)
{
    ldt_write(&ldt[0], 0, 0, 0x00, 0x00);           /* null */
    ldt_write(&ldt[1], 0, 0xFFFFFFFF, 0xFA, 0xCF);  /* user code */
    ldt_write(&ldt[2], 0, 0xFFFFFFFF, 0xF2, 0xCF);  /* user data */
}

void arch_ldt_setup_gdt(struct gdt_entry *gdt)
{
    gdt_set_gate(gdt, GDT_LDT_INDEX, (uint32_t)boot_ldt,
                 (uint32_t)sizeof(boot_ldt) - 1, 0x82, 0x40);
}

void ldt_init(void)
{
    ldt_init_base_entries(boot_ldt);
    __asm__ volatile("lldt %0" : : "r"((uint16_t)GDT_LDT_SELECTOR));
}

/* ------------------------------------------------------------------ */
/* Process lifetime                                                    */
/* ------------------------------------------------------------------ */

void arch_process_init_tls(process_t *p)
{
    ldt_init_base_entries(p->ldt);
    p->ldt_generation = ldt_new_generation();
}

void arch_process_clone_tls(process_t *child, process_t *parent)
{
    sched_task_t *spawn = sched_get_current();
    uint32_t flags;
    int idx;

    /* Another thread of the parent may be writing its LDT right now. */
    spin_lock_irqsave(&parent->ldt_lock, &flags);
    memcpy(child->ldt, parent->ldt, sizeof(child->ldt));
    spin_unlock_irqrestore(&parent->ldt_lock, flags);

    /*
     * The child has exactly one thread (the caller), so only the entry it
     * uses stays referenced; the other threads' slots exist in the copied
     * LDT but nobody in the child will ever free them.
     */
    memset(child->ldt_tls_refs, 0, sizeof(child->ldt_tls_refs));
    idx = spawn ? tls_index(spawn->tls_selector) : -1;
    if (idx >= 0)
        child->ldt_tls_refs[idx - LDT_TLS_FIRST] = 1;

    child->ldt_generation = ldt_new_generation();
}

/* ------------------------------------------------------------------ */
/* Activation and %gs                                                  */
/* ------------------------------------------------------------------ */

void arch_ldt_activate(process_t *p)
{
    struct cpu *c = this_cpu();
    const uint32_t gen = __atomic_load_n(&p->ldt_generation, __ATOMIC_ACQUIRE);

    if (c->ldt_proc == p && c->ldt_generation == gen)
        return;

    /*
     * Point this CPU's GDT entry 6 at the process LDT and load it.  The
     * descriptor lives in this CPU's private GDT, so no other CPU sees the
     * write.  The CPU now caches descriptors from the new LDT: the caller
     * must (re)load %gs afterwards.
     */
    gdt_set_gate(c->gdt, GDT_LDT_INDEX, (uint32_t)p->ldt,
                 (uint32_t)sizeof(p->ldt) - 1, 0x82, 0x40);
    __asm__ volatile("lldt %0" : : "r"((uint16_t)GDT_LDT_SELECTOR));

    c->ldt_proc = p;
    c->ldt_generation = gen;
}

uint16_t arch_tls_selector(const sched_task_t *t)
{
    if (t && t->tls_selector)
        return t->tls_selector;
    return USER_DATA_SELECTOR;
}

/* Return true if @sel is safe to load into a ring-3 data segment register. */
static int selector_is_valid_user_data(const process_t *p, uint32_t sel)
{
    const uint16_t s = (uint16_t)(sel & 0xFFFFu);

    if (s == 0 || s == USER_DATA_SELECTOR)
        return 1;

    /* Must be RPL 3 and TI = 1 (LDT). */
    if ((s & 7u) != 7u)
        return 0;

    const int idx = (int)(s >> 3);
    if (idx < 2 || idx >= LDT_ENTRY_COUNT)
        return 0;

    /* Require Present (0x80), DPL=3 (0x60), S=1 (0x10), and data segment (bit 3 == 0). */
    const uint8_t acc = p->ldt[idx].access;
    if ((acc & 0xF8u) != 0xF0u)
        return 0;

    return 1;
}

void arch_user_return_gs(struct regs *r)
{
    /* Kernel-mode frames keep the selectors they entered with. */
    if (!r || (r->cs & 3) != 3)
        return;

    sched_task_t *t = sched_get_current();
    if (!t || !t->proc)
        return;

    process_t *p = t->proc;
    uint32_t flags;

    arch_ldt_activate(p);

    spin_lock_irqsave(&p->ldt_lock, &flags);
    uint16_t gs_sel = arch_tls_selector(t);
    if (!selector_is_valid_user_data(p, gs_sel))
        gs_sel = USER_DATA_SELECTOR;
    r->gs = gs_sel;

    if (!selector_is_valid_user_data(p, r->ds))
        r->ds = USER_DATA_SELECTOR;
    if (!selector_is_valid_user_data(p, r->es))
        r->es = USER_DATA_SELECTOR;
    if (!selector_is_valid_user_data(p, r->fs))
        r->fs = USER_DATA_SELECTOR;
    spin_unlock_irqrestore(&p->ldt_lock, flags);
}

/* ------------------------------------------------------------------ */
/* set_thread_area / get_thread_area                                   */
/* ------------------------------------------------------------------ */

/* LDT index of a %gs selector, or -1 when it names no LDT entry. */
static int tls_index(uint16_t selector)
{
    if (!(selector & 4) || selector < 7) /* TI must be 1 (LDT) */
        return -1;
    return (int)((selector - 7) >> 3);
}

/* First unused TLS entry, or -1 when the process LDT is full. */
static int tls_first_free(const process_t *p)
{
    for (int i = 0; i < LDT_TLS_COUNT; i++)
        if (p->ldt_tls_refs[i] == 0)
            return LDT_TLS_FIRST + i;
    return -1;
}

/*
 * Drop one reference on entry @idx; the descriptor is cleared when the
 * last user is gone.  Caller holds ldt_lock.
 */
static void tls_release_locked(process_t *p, int idx)
{
    if (idx < LDT_TLS_FIRST || idx >= LDT_ENTRY_COUNT)
        return;
    if (p->ldt_tls_refs[idx - LDT_TLS_FIRST] == 0)
        return;

    if (--p->ldt_tls_refs[idx - LDT_TLS_FIRST] == 0)
    {
        memset(&p->ldt[idx], 0, sizeof(p->ldt[idx]));
        p->ldt_generation = ldt_new_generation();
    }
}

/* Linux's LDT_empty(): an all-zero descriptor clears the entry. */
static int ldt_desc_empty(const struct user_desc *info)
{
    return !info->base_addr && !info->limit && !info->seg_32bit &&
           !info->contents && !info->read_exec_only &&
           !info->limit_in_pages && !info->seg_not_present && !info->useable;
}

/*
 * Encode a user_desc into a code/data descriptor, exactly like Linux's
 * fill_ldt():
 *   type = accessed | (read_exec_only^1)<<1 | contents<<2,
 *   S = 1, DPL = 3, P = !seg_not_present,
 *   D/B = seg_32bit, G = limit_in_pages, AVL = useable.
 */
static void ldt_fill_user(struct gdt_entry *e, const struct user_desc *info)
{
    uint32_t access = 0x01; /* accessed */
    uint32_t gran;

    access |= (uint32_t)(info->read_exec_only ^ 1) << 1;
    access |= (uint32_t)info->contents << 2;
    access |= 1u << 4;  /* S: code/data */
    access |= 3u << 5;  /* DPL 3 */
    access |= (uint32_t)(info->seg_not_present ^ 1) << 7;

    gran = (info->limit >> 16) & 0x0F;
    gran |= (uint32_t)info->seg_32bit << 6;      /* D/B */
    gran |= (uint32_t)info->limit_in_pages << 7; /* G */
    gran |= (uint32_t)info->useable << 4;        /* AVL */

    ldt_write(e, info->base_addr, info->limit, (uint8_t)access,
              (uint8_t)gran);
}

/* Inverse of ldt_fill_user() for get_thread_area. */
static void ldt_decode_user(struct user_desc *info, const struct gdt_entry *e)
{
    const uint32_t base = (uint32_t)e->base_low |
                          ((uint32_t)e->base_middle << 16) |
                          ((uint32_t)e->base_high << 24);
    const uint32_t limit = (uint32_t)e->limit_low |
                           (((uint32_t)e->granularity & 0x0F) << 16);

    memset(info, 0, sizeof(*info));
    info->base_addr = base;
    info->limit = limit;
    info->seg_32bit = (e->granularity >> 6) & 1;
    info->contents = (e->access >> 2) & 3;
    info->read_exec_only = ((e->access >> 1) & 1) ^ 1;
    info->limit_in_pages = (e->granularity >> 7) & 1;
    info->seg_not_present = ((e->access >> 7) & 1) ^ 1;
    info->useable = (e->granularity >> 4) & 1;
}

/* Validate that a non-empty user_desc produces a safe, present ring-3 data segment. */
static int ldt_desc_valid_for_tls(const struct user_desc *info)
{
    if (info->seg_not_present)
        return 0;
    /* contents: 0 = data, 1 = expand-down data; 2/3 = code (reject for %gs). */
    if (info->contents >= 2)
        return 0;
    return 1;
}

int arch_set_thread_area(uintptr_t u_info)
{
    struct user_desc info;
    sched_task_t *t = sched_get_current();
    process_t *p;
    uint32_t flags;
    int idx;
    int cur;
    struct gdt_entry old_desc;
    uint16_t old_sel;
    uint32_t old_ref_idx;
    uint32_t old_ref_cur = 0;

    if (!t || !t->proc)
        return -ESRCH;
    p = t->proc;

    if (copy_from_user(&info, (const void *)u_info, sizeof(info)) < 0)
        return -EFAULT;

    if (!ldt_desc_empty(&info) && !ldt_desc_valid_for_tls(&info))
        return -EINVAL;

    if (!paging_user_range_ok((uint32_t)u_info, sizeof(info), true))
        return -EFAULT;

    spin_lock_irqsave(&p->ldt_lock, &flags);

    cur = tls_index(t->tls_selector);
    idx = (int)info.entry_number;

    if (idx == -1)
    {
        idx = (cur >= 0) ? cur : tls_first_free(p);
        if (idx < 0)
        {
            spin_unlock_irqrestore(&p->ldt_lock, flags);
            return -ESRCH; /* no free LDT entry */
        }
    }
    else if (idx < LDT_TLS_FIRST || idx >= LDT_ENTRY_COUNT)
    {
        spin_unlock_irqrestore(&p->ldt_lock, flags);
        return -EINVAL;
    }
    else if (p->ldt_tls_refs[idx - LDT_TLS_FIRST] != 0 && idx != cur)
    {
        spin_unlock_irqrestore(&p->ldt_lock, flags);
        return -EINVAL;
    }

    old_desc = p->ldt[idx];
    old_sel = t->tls_selector;
    old_ref_idx = p->ldt_tls_refs[idx - LDT_TLS_FIRST];
    if (cur >= 0)
        old_ref_cur = p->ldt_tls_refs[cur - LDT_TLS_FIRST];

    if (ldt_desc_empty(&info))
    {
        if (idx == cur)
        {
            tls_release_locked(p, cur);
            t->tls_selector = 0;
        }
        else
        {
            memset(&p->ldt[idx], 0, sizeof(p->ldt[idx]));
        }
    }
    else
    {
        if (cur >= 0 && cur != idx)
            tls_release_locked(p, cur);

        if (p->ldt_tls_refs[idx - LDT_TLS_FIRST] == 0)
            p->ldt_tls_refs[idx - LDT_TLS_FIRST] = 1;

        ldt_fill_user(&p->ldt[idx], &info);
        t->tls_selector = (uint16_t)LDT_SELECTOR(idx);
    }

    p->ldt_generation = ldt_new_generation();

    spin_unlock_irqrestore(&p->ldt_lock, flags);

    info.entry_number = (unsigned int)idx;
    if (copy_to_user((void *)u_info, &info, sizeof(info)) < 0)
    {
        /* Roll back on user copy fault. */
        spin_lock_irqsave(&p->ldt_lock, &flags);
        p->ldt[idx] = old_desc;
        p->ldt_tls_refs[idx - LDT_TLS_FIRST] = old_ref_idx;
        if (cur >= 0 && cur != idx)
            p->ldt_tls_refs[cur - LDT_TLS_FIRST] = old_ref_cur;
        t->tls_selector = old_sel;
        p->ldt_generation = ldt_new_generation();
        spin_unlock_irqrestore(&p->ldt_lock, flags);
        return -EFAULT;
    }

    return 0;
}

int arch_get_thread_area(uintptr_t u_info)
{
    struct user_desc info;
    sched_task_t *t = sched_get_current();
    process_t *p;
    struct gdt_entry desc;
    uint32_t flags;
    int idx;

    if (!t || !t->proc)
        return -ESRCH;
    p = t->proc;

    if (copy_from_user(&info, (const void *)u_info, sizeof(info)) < 0)
        return -EFAULT;

    idx = (int)info.entry_number;
    if (idx < LDT_TLS_FIRST || idx >= LDT_ENTRY_COUNT)
        return -EINVAL;

    spin_lock_irqsave(&p->ldt_lock, &flags);
    desc = p->ldt[idx];
    spin_unlock_irqrestore(&p->ldt_lock, flags);

    ldt_decode_user(&info, &desc);
    info.entry_number = (unsigned int)idx;

    if (copy_to_user((void *)u_info, &info, sizeof(info)) < 0)
        return -EFAULT;

    return 0;
}

/* ------------------------------------------------------------------ */
/* clone / exec / exit                                                 */
/* ------------------------------------------------------------------ */

int arch_clone_tls(sched_task_t *child, sched_task_t *parent, uintptr_t tls)
{
    struct user_desc info;
    process_t *p = child->proc;
    uint32_t flags;
    int idx;

    if (!tls)
    {
        /*
         * CLONE_SETTLS with a null argument, or no CLONE_SETTLS at all:
         * the child shares the parent's entry and holds its own reference
         * on it (the descriptor is only cleared when the last sharer
         * exits).
         */
        child->tls_selector = parent->tls_selector;

        idx = tls_index(parent->tls_selector);
        if (idx >= 0 && child->proc == parent->proc)
        {
            /* A thread shares the entry: one more user.  A forked child
             * got its own LDT copy with the reference already counted. */
            spin_lock_irqsave(&p->ldt_lock, &flags);
            p->ldt_tls_refs[idx - LDT_TLS_FIRST]++;
            spin_unlock_irqrestore(&p->ldt_lock, flags);
        }
        return 0;
    }

    /* musl passes a pointer to a user_desc (the i386 clone ABI). */
    if (copy_from_user(&info, (const void *)tls, sizeof(info)) < 0)
        return -EFAULT;

    if (ldt_desc_empty(&info) || !ldt_desc_valid_for_tls(&info))
        return -EINVAL;

    spin_lock_irqsave(&p->ldt_lock, &flags);
    idx = tls_first_free(p);
    if (idx >= 0)
    {
        ldt_fill_user(&p->ldt[idx], &info);
        p->ldt_tls_refs[idx - LDT_TLS_FIRST] = 1;
        p->ldt_generation = ldt_new_generation();
        child->tls_selector = (uint16_t)LDT_SELECTOR(idx);
    }
    spin_unlock_irqrestore(&p->ldt_lock, flags);

    return idx >= 0 ? 0 : -ESRCH;
}

void arch_exec_reset_tls(sched_task_t *t)
{
    process_t *p;
    uint32_t flags;

    if (!t || !t->proc)
        return;
    p = t->proc;

    spin_lock_irqsave(&p->ldt_lock, &flags);
    memset(&p->ldt[LDT_TLS_FIRST], 0,
           LDT_TLS_COUNT * sizeof(p->ldt[0]));
    memset(p->ldt_tls_refs, 0, sizeof(p->ldt_tls_refs));
    p->ldt_generation = ldt_new_generation();
    spin_unlock_irqrestore(&p->ldt_lock, flags);

    t->tls_selector = 0;
}

void arch_thread_exit_tls(sched_task_t *t)
{
    process_t *p;
    uint32_t flags;
    int idx;

    if (!t || !t->proc)
        return;

    p = t->proc;
    idx = tls_index(t->tls_selector);

    if (idx >= 0)
    {
        spin_lock_irqsave(&p->ldt_lock, &flags);
        tls_release_locked(p, idx);
        spin_unlock_irqrestore(&p->ldt_lock, flags);
    }

    t->tls_selector = 0;
}
