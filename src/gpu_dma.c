/* Copyright (C) 2026 the GhostPatch contributors

This program is free software; you can redistribute it and/or modify it
under the terms of the GNU General Public License as published by the
Free Software Foundation; either version 3, or (at your option) any later
version.

This program is distributed in the hope that it will be useful, but
WITHOUT ANY WARRANTY; without even the implied warranty of MERCHANTABILITY
or FITNESS FOR A PARTICULAR PURPOSE. See the GNU General Public License
for more details.

You should have received a copy of the GNU General Public License along
with this program; if not, see <http://www.gnu.org/licenses/>. */

#include "gpu_dma.h"
#include "gpu_compute.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>

#include <ps5/kernel.h>

#ifndef PROT_GPU_READ
#define PROT_GPU_READ   0x10
#endif
#ifndef PROT_GPU_WRITE
#define PROT_GPU_WRITE  0x20
#endif
#define PROT_GPU_RW     (PROT_READ | PROT_WRITE | PROT_GPU_READ | PROT_GPU_WRITE)

#define GPU_RECORDS_OFF 0x2EFA570ul
#define VMSPACE_VMID    0x1ec
#define VMSPACE_VM_PMAP 0x2e8
#define GPU_GC_SUBMIT   0xC0108102u
#define GPU_GC_DISCONNECT 0xC0048116u
#define XFER_SIZE       0x10000u
#define XFER_MAX        0xF000u
#define XFER_MARK_OFF   0xF000u
#define CMD_SIZE        0x10000u
#define CMD_IB_OFF      0x1000u
#define ALIAS_MAP_LEN   0x200000u
#define ALIAS_MAP_ALIGN_LOG2 21
#define ALIAS_MAX       4096

extern unsigned long KERNEL_ADDRESS_DMAP_BASE;
extern int kernel_proc_getpaddr(pid_t pid, unsigned long vaddr,
                                unsigned long *paddr, unsigned long *plen);
extern int64_t sceKernelGetDirectMemorySize(void);
extern int sceKernelAllocateDirectMemory(int64_t, int64_t, size_t, size_t, int, int64_t *);
extern int sceKernelMapDirectMemory(void **, size_t, int, int, int64_t, size_t);
extern int sceKernelReleaseDirectMemory(int64_t, size_t);

void cr_log(const char *fmt, ...);

struct gpu_leaf {
    uint64_t entry_kva;
    uint64_t old_leaf;
    uint64_t leaf_base;
    int      shift;
};

struct gpu_alias {
    uint64_t map_base;
    size_t   map_len;
    size_t   leaf_size;
    size_t   stride;      /* 8 PTE entries = one 64-byte cache line */
    size_t   next_off;
};

struct gpu_dma {
    int      gc_fd;
    int      buf_fd;
    int      alias_fd;
    uint8_t *xfer;
    uint8_t *cmd;
    void    *fallback_map;
    int      verbose;
    int64_t  fallback_phys;
    uint64_t root;
    int      vmid;
    uint32_t seq;
    int      fatal;
    int      legacy_used;   /* legacy GPU_GC_SUBMIT may hold the gfx owner */
    gpu_compute_t *compute;
    struct gpu_alias aliases[ALIAS_MAX];
    int      alias_count;
};

static void glog(gpu_dma_t *g, const char *fmt, ...)
{
    if (!g || !g->verbose) return;
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    cr_log("%s", b);
}

void gpu_dma_set_verbose(gpu_dma_t *g, int on)
{
    if (!g) return;
    g->verbose = on;
    gpu_compute_set_verbose(g->compute, on);
}

static void flush_range(const void *p, size_t n)
{
    if (!n) return;
    uintptr_t a = (uintptr_t)p & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)p + n;
    for (; a < end; a += 64)
        __asm__ volatile("clflush (%0)" ::"r"(a) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

/* GPU PTEs use bits 12..47 for the physical frame number; bits 48..63 are
   mapping attributes (the console reports bit 50 set on its GPU mappings).
   Compare only the PA field when validating a GPU mapping. */
static uint64_t leaf_pa_mask(int shift)
{
    uint64_t mask = (1ull << 48) - 1;          /* bits 0..47 */
    return mask & ~((1ull << shift) - 1);      /* keep bits shift..47 */
}

/* When rewriting an alias leaf, preserve the original proven behavior of
   replacing bits shift..51 while leaving bits 52..63 untouched. */
static uint64_t leaf_rewrite_mask(int shift)
{
    uint64_t mask = (1ull << 52) - 1;          /* bits 0..51 */
    return mask & ~((1ull << shift) - 1);      /* keep bits shift..51 */
}

static int pte_is_rw(uint64_t e)
{
    return (e & 1ull) && (e & (1ull << 5)) && (e & (1ull << 6));
}

/* 0: found and writable, -1: not mapped/table not understood, -2: found but
   not writable by the GPU. */
static int gpu_walk_leaf(gpu_dma_t *g, uint64_t va, struct gpu_leaf *out)
{
    uint64_t t = g->root, e;
    for (int shift = 39; shift >= 21; shift -= 9) {
        uint64_t idx = (va >> shift) & 511;
        if (kernel_copyout(t + idx * 8, &e, 8)) return -1;
        if (!(e & 1ull)) return -1;
        if (e & (1ull << 54)) {                /* huge leaf (2 MiB / 1 GiB) */
            out->entry_kva = t + idx * 8;
            out->old_leaf = e;
            out->shift = shift;
            out->leaf_base = va & ~((1ull << shift) - 1);
            return pte_is_rw(e) ? 0 : -2;
        }
        uint64_t next = e & 0x0000FFFFFFFFFFC0ull;
        if (!next || next >= 0x1000000000ull) return -1;
        t = KERNEL_ADDRESS_DMAP_BASE + next;
    }
    /* last-level table: 64 KiB leaves at +0, or 8 KiB leaves at +0x800 when
       the 64 KiB entry has GPTE_MORE (bit 56). */
    uint64_t tbl = t;
    if (kernel_copyout(tbl + ((va >> 16) & 31) * 8, &e, 8)) return -1;
    if (!(e & 1ull)) return -1;
    if (e & (1ull << 56)) {
        uint64_t e8;
        uint64_t off = 0x800 + ((va >> 13) & 255) * 8;
        if (kernel_copyout(tbl + off, &e8, 8)) return -1;
        if (!(e8 & 1ull)) return -1;
        out->entry_kva = tbl + off;
        out->old_leaf = e8;
        out->shift = 13;
        out->leaf_base = va & ~0x1fffull;
        return pte_is_rw(e8) ? 0 : -2;
    }
    out->entry_kva = tbl + ((va >> 16) & 31) * 8;
    out->old_leaf = e;
    out->shift = 16;
    out->leaf_base = va & ~0xffffull;
    return pte_is_rw(e) ? 0 : -2;
}

static int read_own_gpu(gpu_dma_t *g)
{
    unsigned long proc = (unsigned long)kernel_get_proc(getpid());
    uint64_t vmspace = 0, rec[8] = {0};
    int vmid = -1;
    if (!proc || kernel_copyout(proc + KERNEL_OFFSET_PROC_P_VMSPACE, &vmspace, 8) ||
        kernel_copyout(vmspace + VMSPACE_VMID, &vmid, 4))
        return -1;
    if (vmid < 1 || vmid > 15) return -1;
    if (kernel_copyout(KERNEL_ADDRESS_DATA_BASE + GPU_RECORDS_OFF + (uint64_t)vmid * 0x100,
                       rec, sizeof rec))
        return -1;
    if ((int)rec[0] != vmid || rec[7] < 0xffff800000000000ull || (rec[7] & 0xfff))
        return -1;
    g->vmid = vmid;
    g->root = rec[7];
    return 0;
}

static int check_gpu_mapping(gpu_dma_t *g, uint64_t va, const char *name)
{
    unsigned long pa = 0, plen = 0;
    if (kernel_proc_getpaddr(getpid(), (unsigned long)va, &pa, &plen)) {
        cr_log("GPU mapping check %s 0x%llx: CPU paddr walk failed", name,
               (unsigned long long)va);
        return -1;
    }
    struct gpu_leaf leaf;
    int wr = gpu_walk_leaf(g, va, &leaf);
    if (wr != 0) {
        cr_log("GPU mapping check %s 0x%llx: walk failed (%d)", name,
               (unsigned long long)va, wr);
        return -1;
    }
    uint64_t in = ((uint64_t)1 << leaf.shift) - 1;
    uint64_t gphys = (leaf.old_leaf & leaf_pa_mask(leaf.shift)) | (va & in);
    uint64_t cphys = (uint64_t)pa;
    if ((gphys & ~in) != (cphys & ~in)) {
        cr_log("GPU mapping check %s 0x%llx: MISMATCH CPU phys 0x%llx GPU phys 0x%llx "
               "shift %d leaf 0x%016llx", name, (unsigned long long)va,
               (unsigned long long)cphys, (unsigned long long)gphys, leaf.shift,
               (unsigned long long)leaf.old_leaf);
        return -1;
    }
    glog(g, "GPU mapping check %s 0x%llx: OK phys 0x%llx shift %d leaf 0x%016llx",
         name, (unsigned long long)va, (unsigned long long)cphys, leaf.shift,
         (unsigned long long)leaf.old_leaf);
    return 0;
}

static int compute_check_va(void *ud, uint64_t va, const char *what)
{
    return check_gpu_mapping((gpu_dma_t *)ud, va, what);
}

static void *map_shm(gpu_dma_t *g, int fd, size_t len, off_t off, int align_log2)
{
    (void)g;
    void *p = mmap(NULL, len, PROT_GPU_RW, MAP_SHARED | MAP_ALIGNED(align_log2), fd, off);
    if (p == MAP_FAILED) {
        cr_log("GPU shm mmap(%zu) failed: errno %d", len, errno);
        return NULL;
    }
    memset(p, 0, len);
    return p;
}

gpu_dma_t *gpu_dma_open(int allow_devgc)
{
    /* Every kernel structure used below (GPU records, VMID, GC softc, compute
       queue magic tuples) is specific to the 14.42 kernel layout. */
    uint32_t fw = kernel_get_fw_version();
    if ((fw & 0xffff0000u) != 0x14420000u) {
        cr_log("GPU DMA backend disabled: firmware 0x%08x is not 14.42", fw);
        return NULL;
    }

    gpu_dma_t *g = (gpu_dma_t *)calloc(1, sizeof *g);
    if (!g) return NULL;
    g->gc_fd = g->buf_fd = g->alias_fd = -1;
    g->fallback_phys = -1;

    g->buf_fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0777);
    if (g->buf_fd < 0 || ftruncate(g->buf_fd, 2 * 0x10000) != 0) {
        cr_log("GPU shm_open(buf) failed: errno %d", errno);
        goto fail;
    }
    g->xfer = (uint8_t *)map_shm(g, g->buf_fd, XFER_SIZE, 0, 16);
    g->cmd = (uint8_t *)map_shm(g, g->buf_fd, CMD_SIZE, 0x10000, 16);
    if (!g->xfer || !g->cmd) goto fail;
    cr_log("GPU buffers: xfer 0x%llx, cmd 0x%llx", (unsigned long long)(uintptr_t)g->xfer,
           (unsigned long long)(uintptr_t)g->cmd);

    g->alias_fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0777);
    if (g->alias_fd < 0 || ftruncate(g->alias_fd, ALIAS_MAP_LEN) != 0) {
        cr_log("GPU shm_open(alias) failed: errno %d", errno);
        goto fail;
    }

    if (read_own_gpu(g) != 0) {
        /* Mapping GPU-visible memory normally creates the GPU address space.
           If the record is still empty, ask the direct-memory mapper to set it
           up; this is what the older GPU probes relied on. */
        void *map = NULL;
        int64_t phys = -1;
        if (!sceKernelAllocateDirectMemory(0, sceKernelGetDirectMemorySize(), 0x10000,
                                           0x4000, 12, &phys) &&
            !sceKernelMapDirectMemory(&map, 0x10000, PROT_GPU_RW, 0, phys, 0x4000)) {
            memset(map, 0, 0x10000);
            g->fallback_map = map;
            g->fallback_phys = phys;
            cr_log("GPU fallback direct memory: va 0x%llx phys 0x%llx",
                   (unsigned long long)(uintptr_t)map, (unsigned long long)phys);
        }
        if (read_own_gpu(g) != 0) {
            cr_log("GPU address space not found (no VMID/record)");
            goto fail;
        }
    }
    cr_log("GPU ready: vmid %d, root 0x%llx", g->vmid,
              (unsigned long long)g->root);
    check_gpu_mapping(g, (uint64_t)(uintptr_t)g->xfer, "xfer");
    check_gpu_mapping(g, (uint64_t)(uintptr_t)g->cmd, "cmd");

    /* First try the direct hardware HQD path. It does not open /dev/gc, so
       the 14.42 driver never runs its destructive primary-ring reset while a
       game owns the GPU. */
    g->compute = gpu_compute_open_direct(g->verbose, (uint32_t)g->vmid,
                                         compute_check_va, g);
    if (g->compute) {
        cr_log("GPU open: direct MMIO compute queue (no /dev/gc)");
        return g;
    }
    cr_log("GPU open: direct compute queue unavailable");
    if (!allow_devgc) {
        cr_log("GPU open: legacy /dev/gc open disabled");
        goto fail;
    }

    g->gc_fd = open("/dev/gc", O_RDWR);
    if (g->gc_fd < 0) {
        cr_log("GPU open /dev/gc failed: errno %d (%s)", errno, strerror(errno));
        goto fail;
    }
    cr_log("GPU open: /dev/gc fd %d", g->gc_fd);

    /* Legacy /dev/gc compute queue path (requires the caller to have made the
       GPU idle and switched the temporary GC authid when a game is running). */
    g->compute = gpu_compute_open(g->gc_fd, g->verbose, compute_check_va, g);
    cr_log("GPU compute queue backend: %s", g->compute ? "ready (legacy)" : "unavailable");
    return g;

fail:
    if (g->fallback_map) {
        munmap(g->fallback_map, 0x10000);
        sceKernelReleaseDirectMemory(g->fallback_phys, 0x10000);
    }
    if (g->cmd) munmap(g->cmd, CMD_SIZE);
    if (g->xfer) munmap(g->xfer, XFER_SIZE);
    if (g->alias_fd >= 0) close(g->alias_fd);
    if (g->buf_fd >= 0) close(g->buf_fd);
    if (g->gc_fd >= 0) close(g->gc_fd);
    free(g);
    return NULL;
}

static void release_legacy_gfx(gpu_dma_t *g, const char *where)
{
    if (!g || !g->legacy_used || g->gc_fd < 0) return;
    /* Every /dev/gc stage-2 ioctl takes the GC gfx-ring owner
       (softc+0x412b8). GnmDriver releases it right after submit with
       0xC0048116; do the same so an idle payload cannot leave a game sleeping
       on "other process uses gfx". */
    uint32_t dummy = 0;
    errno = 0;
    int rc = ioctl(g->gc_fd, GPU_GC_DISCONNECT, &dummy);
    int ierr = errno;
    if (rc == 0) {
        glog(g, "GPU legacy gfx owner released (%s)", where);
        g->legacy_used = 0;
    } else {
        cr_log("GPU legacy gfx release failed (%s): rc=%d errno=%d (%s)",
               where, rc, ierr, strerror(ierr));
    }
}

void gpu_dma_close(gpu_dma_t *g)
{
    if (!g) return;
    if (g->fatal) {
        /* GPU may still hold the alias: do not free it under the engine. The
           process is about to exit, which releases the GPU address space. */
        return;
    }
    release_legacy_gfx(g, "close");
    for (int i = 0; i < g->alias_count; i++)
        munmap((void *)(uintptr_t)g->aliases[i].map_base, g->aliases[i].map_len);
    if (g->compute) {
        gpu_compute_close(g->compute);
        g->compute = NULL;
    }
    if (g->fallback_map) {
        munmap(g->fallback_map, 0x10000);
        sceKernelReleaseDirectMemory(g->fallback_phys, 0x10000);
    }
    if (g->cmd) munmap(g->cmd, CMD_SIZE);
    if (g->xfer) munmap(g->xfer, XFER_SIZE);
    if (g->alias_fd >= 0) close(g->alias_fd);
    if (g->buf_fd >= 0) close(g->buf_fd);
    if (g->gc_fd >= 0) close(g->gc_fd);
    free(g);
}

void gpu_dma_reset(gpu_dma_t *g)
{
    if (!g || g->fatal) return;
    for (int i = 0; i < g->alias_count; i++)
        munmap((void *)(uintptr_t)g->aliases[i].map_base, g->aliases[i].map_len);
    g->alias_count = 0;
}

int gpu_dma_fatal(const gpu_dma_t *g)
{
    return !g || g->fatal;
}

static int alias_new(gpu_dma_t *g)
{
    if (g->alias_count >= ALIAS_MAX) {
        cr_log("GPU alias table full");
        return -1;
    }
    struct gpu_leaf leaf;
    memset(&leaf, 0, sizeof leaf);
    void *p = map_shm(g, g->alias_fd, ALIAS_MAP_LEN, 0, ALIAS_MAP_ALIGN_LOG2);
    if (!p) return -1;
    int wr = gpu_walk_leaf(g, (uint64_t)(uintptr_t)p, &leaf);
    if (wr != 0 || leaf.leaf_base != (uint64_t)(uintptr_t)p) {
        cr_log("GPU alias mapping 0x%llx: leaf walk failed (%d base 0x%llx)",
               (unsigned long long)(uintptr_t)p, wr, (unsigned long long)leaf.leaf_base);
        munmap(p, ALIAS_MAP_LEN);
        return -1;
    }
    size_t leaf_size = (size_t)1 << leaf.shift;
    size_t stride = leaf_size * 8;     /* one leaf per 64-byte PTE cache line */
    if (leaf.shift > 16 || stride > ALIAS_MAP_LEN) {
        cr_log("GPU alias leaf shift %d too large for cache-line pool", leaf.shift);
        munmap(p, ALIAS_MAP_LEN);
        return -1;
    }
    struct gpu_alias *a = &g->aliases[g->alias_count++];
    a->map_base = (uint64_t)(uintptr_t)p;
    a->map_len = ALIAS_MAP_LEN;
    a->leaf_size = leaf_size;
    a->stride = stride;
    a->next_off = 0;
    glog(g, "alias pool 0x%llx: leaf shift %d (size 0x%zx), stride 0x%zx, slots %zu",
         (unsigned long long)a->map_base, leaf.shift, leaf_size, stride,
         ALIAS_MAP_LEN / stride);
    return 0;
}

/* Take the next never-used GPU leaf, one per 64-byte PTE cache line, so the
   GPU's page-table cache cannot hold a stale entry for a leaf we rewrite. */
static int alias_next_leaf(gpu_dma_t *g, struct gpu_leaf *leaf, uint64_t *va)
{
    for (;;) {
        if (g->alias_count > 0) {
            struct gpu_alias *a = &g->aliases[g->alias_count - 1];
            if (a->next_off < a->map_len) {
                uint64_t v = a->map_base + a->next_off;
                if (gpu_walk_leaf(g, v, leaf) == 0 && leaf->leaf_base == v &&
                    ((size_t)1 << leaf->shift) == a->leaf_size) {
                    a->next_off += a->stride;
                    *va = v;
                    return 0;
                }
                cr_log("GPU alias leaf vanished at 0x%llx (shift %d base 0x%llx)",
                       (unsigned long long)v, leaf->shift, (unsigned long long)leaf->leaf_base);
                return -1;
            }
        }
        if (alias_new(g) != 0) return -1;
    }
}

static void build_cmd(gpu_dma_t *g, uint64_t src, uint64_t dst, uint32_t len,
                      uint64_t mark_va, uint32_t seq)
{
    uint32_t *w = (uint32_t *)(void *)g->cmd;
    size_t n = 0;
    w[n++] = 0xC0055000u;            /* PM4_TYPE3(DMA_DATA, 6) */
    w[n++] = 0x8C00C000u;            /* cache/sync bits used by 14.x ElNino */
    w[n++] = (uint32_t)src;
    w[n++] = (uint32_t)(src >> 32);
    w[n++] = (uint32_t)dst;
    w[n++] = (uint32_t)(dst >> 32);
    w[n++] = len & 0x3FFFFFFu;
    w[n++] = 0xC0033700u;            /* PM4_TYPE3(WRITE_DATA, 4) */
    w[n++] = (5u << 8) | (1u << 20); /* memory, wait for write */
    w[n++] = (uint32_t)mark_va;
    w[n++] = (uint32_t)(mark_va >> 32);
    w[n++] = seq;
    w[n++] = 0xC0001000u;            /* PM4_TYPE3(NOP, 1) */
    w[n++] = 0;
    uint32_t *ibd = (uint32_t *)(void *)(g->cmd + CMD_IB_OFF);
    uint64_t cmd_va = (uint64_t)(uintptr_t)g->cmd;
    ibd[0] = 0xC0023F00u;            /* IT_INDIRECT_BUFFER */
    ibd[1] = (uint32_t)cmd_va;
    ibd[2] = (uint32_t)(cmd_va >> 32);
    ibd[3] = (uint32_t)n;
    flush_range(g->cmd, n * 4);
    flush_range(g->cmd + CMD_IB_OFF, 16);
}

/* ACB-style IT_DMA_DATA (7 dwords) + IT_RELEASE_MEM EOP cache-flush marker
   (8 dwords) + NOP trailer (2 dwords), placed directly in the compute HQD
   ring. Selectors 0 are memory for both source and destination (same layout
   as sceAgcAcbDmaData's dword1/dword6 split); write_confirm/wait_for_previous
   order the completion marker after the copy. The release-mem marker uses
   action 0x14 (cache-flush event), event index 5, gcr_cntl 0x703, cache
   policy 3 and data_sel 1 (32-bit write): the same packet that fenced the
   console-proven copy_eop sequence on the graphics ring. */
static size_t build_compute_batch(uint32_t *w, uint64_t src, uint64_t dst,
                                  uint32_t len, uint64_t mark_va, uint32_t seq)
{
    const uint32_t src_sel = 0u, dst_sel = 0u;
    const uint32_t src_cache = 0u, dst_cache = 0u;
    uint32_t control = ((src_cache & 3u) << 13) |
                       ((dst_sel & 3u) << 20) |
                       ((dst_cache & 3u) << 25) |
                       ((src_sel & 3u) << 29);
    uint32_t command = (len & 0x3ffffffu) |
                       ((src_sel & 4u) << 24) |
                       ((dst_sel & 4u) << 25) |
                       ((src_sel & 8u) << 25) |
                       ((dst_sel & 8u) << 26) |
                       (1u << 30) |            /* wait_for_previous */
                       (1u << 31);             /* write_confirm */
    size_t n = 0;
    w[n++] = 0xC0055000u;                      /* IT_DMA_DATA, 7 dwords */
    w[n++] = control;
    w[n++] = (uint32_t)src;
    w[n++] = (uint32_t)(src >> 32);
    w[n++] = (uint32_t)dst;
    w[n++] = (uint32_t)(dst >> 32);
    w[n++] = command;
    w[n++] = 0xC0064900u;                      /* IT_RELEASE_MEM, 8 dwords */
    w[n++] = 0x06703514u;                      /* action 0x14, idx 5, gcr 0x703, policy 3 */
    w[n++] = 0x20000000u;                      /* data_sel 1 (32-bit marker write) */
    w[n++] = (uint32_t)mark_va & ~3u;
    w[n++] = (uint32_t)(mark_va >> 32);
    w[n++] = seq;
    w[n++] = 0;
    w[n++] = 0;
    w[n++] = 0xC0001000u;                      /* NOP trailer */
    w[n++] = 0;
    return n;
}

static int gpu_transfer(gpu_dma_t *g, pid_t pid, uint64_t va, void *buf,
                        size_t len, int is_write)
{
    if (!g || g->fatal) return -1;
    uint8_t *ub = (uint8_t *)buf;
    size_t done = 0;
    glog(g, "GPU %s start pid=%d va=0x%llx len=%zu", is_write ? "write" : "read",
         (int)pid, (unsigned long long)va, len);
    while (done < len) {
        unsigned long pa = 0, plen = 0;
        if (kernel_proc_getpaddr(pid, (unsigned long)(va + done), &pa, &plen) || !plen) {
            cr_log("GPU paddr walk failed at 0x%llx (pid %d)",
                   (unsigned long long)(va + done), (int)pid);
            return -1;
        }
        struct gpu_leaf leaf;
        uint64_t leaf_va = 0;
        if (alias_next_leaf(g, &leaf, &leaf_va) != 0) return -1;
        size_t lsize = (size_t)1 << leaf.shift;
        size_t poff = (size_t)(pa & (lsize - 1));
        size_t chunk = len - done;
        if (chunk > plen) chunk = plen;
        if (chunk > lsize - poff) chunk = lsize - poff;
        if (chunk > XFER_MAX) chunk = XFER_MAX;
        if (!chunk) {
            cr_log("GPU chunk length became zero at 0x%llx", (unsigned long long)(va + done));
            return -1;
        }
        glog(g, "GPU chunk va=0x%llx pa=0x%llx plen=0x%lx leaf_va=0x%llx shift=%d "
             "poff=0x%zx chunk=0x%zx", (unsigned long long)(va + done),
             (unsigned long long)pa, plen, (unsigned long long)leaf_va, leaf.shift, poff, chunk);

        uint64_t xfer_va = (uint64_t)(uintptr_t)g->xfer;
        uint64_t mark_va = xfer_va + XFER_MARK_OFF;
        volatile uint32_t *mark = (volatile uint32_t *)(void *)(g->xfer + XFER_MARK_OFF);
        if (is_write) {
            memcpy(g->xfer, ub + done, chunk);
            flush_range(g->xfer, chunk);
        }
        *mark = 0;
        flush_range((const void *)mark, 4);
        uint32_t seq = ++g->seq;
        if (!seq) seq = ++g->seq;

        uint64_t alias_va = leaf_va + poff;
        uint64_t pmask = leaf_rewrite_mask(leaf.shift);
        uint64_t new_leaf = (leaf.old_leaf & ~pmask) | ((uint64_t)pa & pmask);
        glog(g, "GPU PTE @0x%llx old=0x%016llx new=0x%016llx alias=0x%llx",
             (unsigned long long)leaf.entry_kva, (unsigned long long)leaf.old_leaf,
             (unsigned long long)new_leaf, (unsigned long long)alias_va);
        if (kernel_copyin(&new_leaf, leaf.entry_kva, 8)) {
            cr_log("GPU kernel_copyin PTE failed");
            return -1;
        }
        uint64_t chk = 0;
        if (kernel_copyout(leaf.entry_kva, &chk, 8) || chk != new_leaf) {
            cr_log("GPU PTE read-back mismatch: wrote 0x%016llx read 0x%016llx",
                   (unsigned long long)new_leaf, (unsigned long long)chk);
            g->fatal = 1;
            return -1;
        }
        uint64_t copy_src = is_write ? xfer_va : alias_va;
        uint64_t copy_dst = is_write ? alias_va : xfer_va;
        int via_compute = 0;
        int submitted = 0;

        if (g->compute && gpu_compute_ready(g->compute)) {
            uint32_t batch[16];
            size_t batch_n = build_compute_batch(batch, copy_src, copy_dst,
                                                 (uint32_t)chunk, mark_va, seq);
            if (gpu_compute_submit(g->compute, batch, batch_n) == 0) {
                submitted = 1;
                via_compute = 1;
                glog(g, "GPU compute submit ok (%zu dwords)", batch_n);
            } else if (g->gc_fd >= 0) {
                cr_log("GPU compute submit failed: %s; trying legacy /dev/gc submit",
                       gpu_compute_last_error(g->compute));
            }
        }

        if (!submitted) {
            if (g->gc_fd < 0) {
                cr_log("GPU compute submit failed: %s; no legacy /dev/gc fallback",
                       gpu_compute_last_error(g->compute));
                if (kernel_copyin(&leaf.old_leaf, leaf.entry_kva, 8)) {
                    cr_log("GPU PTE restore failed after compute error");
                    g->fatal = 1;
                } else {
                    glog(g, "GPU PTE restored after compute error");
                }
                return -1;
            }
            build_cmd(g, copy_src, copy_dst, (uint32_t)chunk, mark_va, seq);
            struct {
                uint32_t pipe_id;
                uint32_t count;
                uint64_t cmd_buf;
            } sub = { 0, 1, (uint64_t)(uintptr_t)(g->cmd + CMD_IB_OFF) };
            int rc = -1, ierr = 0;
            for (int attempt = 0; attempt < 3; attempt++) {
                errno = 0;
                rc = ioctl(g->gc_fd, GPU_GC_SUBMIT, &sub);
                ierr = errno;
                if (rc == 0) break;
                if (attempt < 2 && (ierr == 35 || ierr == 16 || ierr == 11)) {
                    cr_log("GPU ioctl submit busy: rc %d errno %d (%s), retrying %d/2",
                           rc, ierr, strerror(ierr), attempt + 1);
                    usleep(200000);
                    continue;
                }
                break;
            }
            if (rc != 0) {
                cr_log("GPU ioctl submit failed: rc %d errno %d (%s)", rc, ierr, strerror(ierr));
                if (kernel_copyin(&leaf.old_leaf, leaf.entry_kva, 8)) {
                    cr_log("GPU PTE restore failed after ioctl error");
                    g->fatal = 1;
                } else {
                    glog(g, "GPU PTE restored after ioctl error");
                }
                return -1;
            }
            g->legacy_used = 1;
            glog(g, "GPU ioctl submit ok");
            release_legacy_gfx(g, "submit");
        }
        int waited = 0;
        while (waited < 5000) {
            flush_range((const void *)mark, 4);
            if (*mark == seq) break;
            usleep(1000);
            waited++;
        }
        if (*mark != seq) {
            cr_log("GPU DMA marker timeout (%s path) at 0x%llx after %d ms "
                   "(mark=0x%x want=0x%x)",
                   via_compute ? "compute" : "legacy",
                   (unsigned long long)(va + done), waited, (unsigned)*mark, seq);
            if (via_compute && g->compute) gpu_compute_dump(g->compute);
            g->fatal = 1;       /* leave PTE alone; the process will exit */
            return -1;
        }
        glog(g, "GPU marker ok via %s path after %d ms",
             via_compute ? "compute" : "legacy", waited);
        if (kernel_copyin(&leaf.old_leaf, leaf.entry_kva, 8) ||
            kernel_copyout(leaf.entry_kva, &chk, 8) || chk != leaf.old_leaf) {
            cr_log("GPU PTE restore failed: wrote 0x%016llx read 0x%016llx",
                   (unsigned long long)leaf.old_leaf, (unsigned long long)chk);
            g->fatal = 1;
            return -1;
        }
        glog(g, "GPU PTE restored");
        if (!is_write) {
            flush_range(g->xfer, chunk);
            memcpy(ub + done, g->xfer, chunk);
        }
        done += chunk;
    }
    glog(g, "GPU %s done va=0x%llx len=%zu", is_write ? "write" : "read",
         (unsigned long long)va, len);
    return 0;
}

int gpu_dma_read_va(gpu_dma_t *g, pid_t pid, uint64_t va, void *buf, size_t len)
{
    return gpu_transfer(g, pid, va, buf, len, 0);
}

int gpu_dma_write_va(gpu_dma_t *g, pid_t pid, uint64_t va, const void *buf, size_t len)
{
    return gpu_transfer(g, pid, va, (void *)buf, len, 1);
}

int gpu_dma_page_xo(gpu_dma_t *g, pid_t pid, uint64_t va, int *is_xo)
{
    (void)g;
    const uint64_t PTE_V = 1, PTE_PS = 0x80, PTE_FRAME = 0xffffffffff000ull;
    const uint64_t PTE_XO = 1ull << 58;
    unsigned long proc = (unsigned long)kernel_get_proc(pid);
    uint64_t vmspace = 0, pml4 = 0, cr3 = 0, pte = 0;
    if (!proc) return -1;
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
            *is_xo = (pte & PTE_XO) ? 1 : 0;
            return 0;
        }
    }
    return -1;
}
