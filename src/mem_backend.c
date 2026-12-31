#include "mem_backend.h"

#include <pthread.h>
#include <string.h>
#include <ps5/kernel.h>
#include <ps5/mdbg.h>

#define VMSPACE_VM_PMAP 0x2e8
#define PTE_V     1ull
#define PTE_PS    0x80ull
#define PTE_FRAME 0xffffffffff000ull
#define PTE_XO    (1ull << 58)

extern unsigned long KERNEL_ADDRESS_DMAP_BASE;
extern int kernel_proc_getpaddr(pid_t pid, unsigned long vaddr,
                                unsigned long *paddr, unsigned long *plen);

static int walk_pte(pid_t pid, uint64_t va, uint64_t *pte_out, uint64_t *paddr_out)
{
    unsigned long proc = (unsigned long)kernel_get_proc(pid);
    uint64_t vmspace = 0, pml4 = 0, cr3 = 0, pte = 0;
    if (!proc) return -1;
    /* VMSPACE_VM_PMAP is the embedded struct pmap inside vmspace; its
       pm_pml4 and cr3-equivalent fields are at +0x20 and +0x28 (verified
       against the SDK's kernel_proc_getpaddr implementation). */
    if (kernel_copyout(proc + KERNEL_OFFSET_PROC_P_VMSPACE, &vmspace, 8) ||
        kernel_copyout(vmspace + VMSPACE_VM_PMAP + 0x20, &pml4, 8) ||
        kernel_copyout(vmspace + VMSPACE_VM_PMAP + 0x28, &cr3, 8))
        return -1;
    pte = cr3;
    for (int shift = 39; shift >= 12; shift -= 9) {
        uint64_t idx = (va >> shift) & 511;
        uint64_t at = pml4 - cr3 + (pte & PTE_FRAME) + idx * 8;
        if (kernel_copyout(at, &pte, 8)) return -1;
        if (!(pte & PTE_V)) return -1;
        if (shift == 12 || (shift < 39 && (pte & PTE_PS))) {
            *pte_out = pte;
            if (paddr_out) {
                uint64_t in = (1ull << shift) - 1;
                *paddr_out = (pte & PTE_FRAME & ~in) | (va & in);
            }
            return 0;
        }
    }
    return -1;
}

int cr_page_xo(pid_t pid, uint64_t va, int *is_xo)
{
    uint64_t pte = 0;
    if (walk_pte(pid, va, &pte, NULL) != 0) return -1;
    *is_xo = (pte & PTE_XO) ? 1 : 0;
    return 0;
}

int cr_pte_probe(pid_t pid, uint64_t va, uint64_t *pte_out, uint64_t *pa_out,
                 uint64_t *dpte_out)
{
    uint64_t pte = 0, pa = 0;
    if (walk_pte(pid, va, &pte, &pa) != 0) return -1;
    if (pte_out) *pte_out = pte;
    if (pa_out) *pa_out = pa;
    if (dpte_out) {
        uint64_t dpte = 0;
        *dpte_out = 0;
        if (KERNEL_ADDRESS_DMAP_BASE &&
            walk_pte(0, (uint64_t)KERNEL_ADDRESS_DMAP_BASE + pa, &dpte, NULL) == 0)
            *dpte_out = dpte;
    }
    return 0;
}

int cr_kernel_phys(uint64_t va, uint64_t *paddr, uint64_t *pte_out)
{
    uint64_t pte = 0, pa = 0;
    if (walk_pte(0, va, &pte, &pa) != 0) return -1;
    if (paddr) *paddr = pa;
    if (pte_out) *pte_out = pte;
    return 0;
}

int cr_dmap_available(void)
{
    return KERNEL_ADDRESS_DMAP_BASE != 0;
}

int cr_fw_is_1442(void)
{
    return (kernel_get_fw_version() & 0xffff0000u) == 0x14420000u;
}

/* mdbg_copyout temporarily changes the caller's authid and capabilities.
   Overlapping requests could interleave save/restore and leave the payload
   with the temporary credentials, so serialize each SDK call. */
static pthread_mutex_t g_mdbg_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Chunked because the SDK helper's internal loop stops after the first
   successful mdbg_call result; small requests keep every call well defined. */
int cr_mdbg_read(pid_t pid, uint64_t va, void *buf, size_t len)
{
    uint8_t *out = (uint8_t *)buf;
    if (!buf || !len) return -1;
    for (size_t done = 0; done < len; ) {
        size_t chunk = len - done;
        if (chunk > 0x1000) chunk = 0x1000;
        pthread_mutex_lock(&g_mdbg_mtx);
        int rc = mdbg_copyout(pid, (intptr_t)(va + done), out + done, chunk);
        pthread_mutex_unlock(&g_mdbg_mtx);
        if (rc != 0) return -1;
        done += chunk;
    }
    return 0;
}

/* On 10.01 the XO bit is enforced by the CPU through the process page table
   (bit 58), while the same physical frame is also mapped in the kernel direct
   map without the XO bit. kernel_copyin/copyout through that DMA alias reach
   the page safely and the game's CPU keeps executing it normally. This was
   verified on 10.01 hardware.

   Do NOT extend this to 14.42: static analysis of the decrypted 14.42 PUP
   (kernel J04049958 and hypervisor) shows NPTXO is enabled. The hypervisor
   marks userland XO/text-container guest-physical pages with the XO
   attribute in the nested page tables (npt_xo.cpp / NPTXO_LOAD_AREA_*), so a
   direct-map access aliases the same guest-physical frame and still faults
   at nested-page-table level even when the guest DMAP PTE looks normal. Keep
   the strict refusal on 14.42 and on any firmware where the direct-map XO
   behaviour has not been proven. */
static int fw_dmap_xo_allowed(void)
{
    return (kernel_get_fw_version() & 0xffff0000u) == 0x10010000u;
}

int cr_dmap_xo_capable(void)
{
    return fw_dmap_xo_allowed();
}

/* 1 when the physical page can be accessed without trapping. The process PTE
   XO bit is allowed only on the 10.01 family, and the direct-map alias PTE
   itself must never be marked XO. */
static int dmap_page_safe(pid_t pid, uint64_t va)
{
    uint64_t pte = 0, paddr = 0;
    if (!KERNEL_ADDRESS_DMAP_BASE) return 0;
    if (walk_pte(pid, va, &pte, &paddr) != 0) return 0;
    if ((pte & PTE_XO) && !fw_dmap_xo_allowed()) return 0;
    uint64_t dpte = 0;
    if (walk_pte(0, KERNEL_ADDRESS_DMAP_BASE + paddr, &dpte, NULL) != 0) return 0;
    if (dpte & PTE_XO) return 0;
    return 1;
}

static int dmap_transfer(pid_t pid, uint64_t va, void *buf, size_t len, int is_write)
{
    if (!KERNEL_ADDRESS_DMAP_BASE) return -1;
    if (!len) return 0;
    uint64_t end = va + len;
    if (end < va) return -1;
    if (is_write) {
        /* Validate every page touched by the write before copying any byte.
           A refused last page must not leave the first pages partially
           written, because the caller may not be able to roll the entry
           back once the write call reports failure. */
        for (uint64_t p = va & ~0xfffull; p < end; ) {
            if (!dmap_page_safe(pid, p)) return -1;
            if (end - p <= 0x1000) break;
            p += 0x1000;
        }
    }
    uint8_t *ub = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        /* Refuse the whole chunk before touching any page of it if any page
           in the chunk is inaccessible or cannot be verified. */
        size_t probe = len - done;
        if (probe > 0x4000) probe = 0x4000;
        for (size_t o = 0; o < probe; o += 0x1000) {
            if (!dmap_page_safe(pid, va + done + o)) return -1;
        }
        unsigned long pa = 0, plen = 0;
        if (kernel_proc_getpaddr(pid, (unsigned long)(va + done), &pa, &plen) || !plen)
            return -1;
        size_t chunk = len - done;
        if (chunk > plen) chunk = plen;
        if (chunk > probe) chunk = probe;
        if (!chunk) return -1;
        if (is_write) {
            if (kernel_copyin(ub + done, (intptr_t)(KERNEL_ADDRESS_DMAP_BASE + pa), chunk))
                return -1;
        } else {
            if (kernel_copyout((intptr_t)(KERNEL_ADDRESS_DMAP_BASE + pa), ub + done, chunk))
                return -1;
        }
        done += chunk;
    }
    return 0;
}

int cr_dmap_read(pid_t pid, uint64_t va, void *buf, size_t len)
{
    return dmap_transfer(pid, va, buf, len, 0);
}

int cr_dmap_write(pid_t pid, uint64_t va, const void *buf, size_t len)
{
    return dmap_transfer(pid, va, (void *)buf, len, 1);
}
