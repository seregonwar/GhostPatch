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

#include "gpu_compute.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <ps5/kernel.h>

#include "cr_log.h"

/* 14.42 GC ioctls (queue-create / privileged doorbell / queue-destroy /
   gfx-ring owner release, as used by GnmDriver's submit-done path). */
#define GC_IOCTL_QUEUE_CREATE   0xC0408121u
#define GC_IOCTL_QUEUE_DOORBELL 0xC010811Cu
#define GC_IOCTL_QUEUE_DESTROY  0xC00C810Eu
#define GC_IOCTL_GFX_RELEASE    0xC0048116u

/* Queue-create magic tuples and their in-kernel HQD identities. Slot 60
   (me=2, pipe=3, queue=4, VQID=0x14) and slot 61 (me=2, pipe=3, queue=5,
   VQID=0x15) are outside the 56 direct (me,pipe,queue) slots. Native games
   such as PPSA01547 reserve every direct slot 0..55 in their GC context, so
   these hidden slots are the ones left available while a game is running. */
#define GC_MAGIC1 0x0769c766u
#define GC_MAGIC2 0x72e8e3c1u
#define GC_MAGIC3 0xdb72af28u
#define GC_TOKEN  0xd245ed58u

#define GC_MAGIC2_0 0xaf1e80b7u
#define GC_MAGIC2_1 0x8b4cdd90u
#define GC_MAGIC2_2 0x99f68d6cu
#define GC_MAGIC2_3 0xe5fcc174u

#define GC_MAGIC1_SLOT 60u
#define GC_MAGIC2_SLOT 61u
#define GC_MAGIC1_VQID 0x14u
#define GC_MAGIC2_VQID 0x15u

/* Direct tuple limits enforced by the 14.42 queue-create handler. */
#define GC_QUEUE_ME_MAX   2u
#define GC_QUEUE_PIPE_MAX 4u
#define GC_QUEUE_IDX_MAX  8u
#define GC_QUEUE_SLOTS    64u
#define GC_VQID_MAX       1024u
#define GC_CTX_MAX       16

#define RING_CODE     0xcu                  /* 4096 dwords = 16 KiB */
#define RING_DWORDS   (1u << RING_CODE)
#define RING_BYTES    (RING_DWORDS * 4u)
#define RPTR_BYTES    0x1000u
#define EOP_BYTES     0x1000u
#define RING_OFF      0u
#define RPTR_OFF      (RING_OFF + RING_BYTES)
#define EOP_OFF       (RPTR_OFF + RPTR_BYTES)
#define SHM_USED      (EOP_OFF + EOP_BYTES)
/* Map one 64 KiB, 64 KiB-aligned shm window. The PS5 GPU-visible shm mmap
   path rejects the smaller 0x6000 MAP_ALIGNED(12) mapping with EINVAL, while
   64 KiB / MAP_ALIGNED(16) is the proven working geometry used by gpu_dma. */
#define SHM_BYTES     0x10000u
#define SHM_ALIGN_LOG2 16
_Static_assert(SHM_USED <= SHM_BYTES, "compute shm layout fits 64 KiB");

#define PROT_GPU_READ  0x10
#define PROT_GPU_WRITE 0x20
#define PROT_GPU_RW    (PROT_READ | PROT_WRITE | PROT_GPU_READ | PROT_GPU_WRITE)

/* FW 14.42 GC softc layout used only for diagnostics and to avoid leaving
   the game's queue-owner pointer overwritten by our queue create. The
   reported build number can vary within the 14.42 family (e.g. 0x14420001),
   so match the firmware family rather than one exact build stamp.
   Kernel addresses are expressed as offsets from KERNEL_ADDRESS_DATA_BASE
   so they remain valid if the kernel text/data base is slid at boot. The
   offsets come from the 14.42 image whose KERNEL_ADDRESS_DATA_BASE equals
   0xffffffff80ef0000. */
#define FW_1442                0x14420000u
#define FW_1442_MASK           0xffff0000u
#define GC_SOFTC_GLOBAL_OFF    0x27aa968ull /* 0xffffffff8369a968 */
#define GC_SOFTC_FALLBACK_OFF  0x2c90aa0ull /* 0xffffffff83b80aa0 */
#define GC_OWNER_OFF           0x41338ull
#define GC_GFX_OWNER_OFF       0x412b8ull
#define GC_GFX_RING_OWNER_OFF  0x41288ull
#define GC_OWNER_LIST_OFF      0x412a8ull
#define GC_OWNER_LIST_TAIL_OFF 0x412b0ull
#define GC_OWNER_WAIT_OFF      0x412c0ull
#define GC_OWNER_PID_OFF       0x41290ull
#define GC_SUSPEND_SLOTS_OFF   0x41208ull
#define GC_SUSPEND_SLOT_STRIDE 0x20ull
#define GC_SUSPEND_SLOT_COUNT  3u
#define GC_CLIENT_SLOTS_OFF    0x411d8ull
#define GC_CTX_PID_OFF         0x2cull
#define GC_CTX_QUEUE_BUSY_OFF  0x64ull
#define GC_CTX_QUEUE_TABLE_OFF 0x168ull
#define GC_CTX_SUSPEND_OFF     0x188ull
#define GC_CTX_MAIN_FLAG_OFF   0x5b0ull
#define GC_CTX_CLAIM_FLAG_OFF  0x5b3ull

/* Direct HQD programming data (no /dev/gc client context).  Register
   indexes are relative to the GC MMIO aperture stored at
   KERNEL_ADDRESS_DATA_BASE + GPU_MMIO_HANDLE_OFF; the driver's per-register
   helper selects the (me,pipe,queue) instance through GRBM_GFX_CNTL
   (register index 8226) and restores it to 0 after every access.  The
   fallback layout matches the 14.42 kernel image used by GC_SOFTC_* above. */
#define GC_MMIO_GRBM_GFX_CNTL    8226u
#define GC_MMIO_CP_PQ_STATUS     12472u
#define GC_MMIO_CP_HQD_ACTIVE    12811u
#define GC_MMIO_CP_HQD_VMID      12812u
#define GC_MMIO_CP_HQD_PQ_BASE   12817u
#define GC_MMIO_CP_HQD_PQ_RPTR   12819u
#define GC_MMIO_CP_HQD_PQ_CTRL   12826u
#define GC_MMIO_CP_HQD_DEQUEUE   12833u
#define GC_MMIO_CP_HQD_EOP_BASE  12846u
#define GC_MMIO_CP_HQD_GDS_STATE 12859u
#define GC_MMIO_CP_HQD_PQ_WPTR   12863u
#define GC_MMIO_GDS_MAX_WAVE_ID  13128u
#define GC_MQD_KERNEL_PTR_OFF    0x2c90c30ull /* qword_3D70C30 */
#define GC_MQD_GPU_PTR_OFF       0x2c90c40ull /* qword_3D70C40 */
#define GC_DOORBELL_PTR_OFF      0x2cd1bf8ull /* qword_3DB1BF8 */
#define GC_CHIP_WORD_OFF         0x287b4d8ull /* word_395B4D8 */

struct mqd_init_entry {
    uint32_t reg;
    uint32_t mqd_off;
    uint32_t value;
};

/* Static CP_HQD register/MQD initialization table from the 14.42 driver
   (sub_1032A00 / sub_1032A70). */
static const struct mqd_init_entry g_mqd_init[] = {
    { 12811u, 0x208u, 0x00000000u }, { 12812u, 0x20cu, 0x00000000u },
    { 12813u, 0x210u, 0x0be05301u }, { 12814u, 0x214u, 0x00000000u },
    { 12815u, 0x218u, 0x00000000u }, { 12816u, 0x21cu, 0x00000000u },
    { 12817u, 0x220u, 0x00000000u }, { 12818u, 0x224u, 0x00000000u },
    { 12819u, 0x228u, 0x00000000u }, { 12820u, 0x22cu, 0x00000000u },
    { 12821u, 0x230u, 0x00000000u }, { 12822u, 0x234u, 0x00000000u },
    { 12823u, 0x238u, 0x00000000u }, { 12824u, 0x23cu, 0x00000000u },
    { 12826u, 0x244u, 0x00308509u }, { 12827u, 0x248u, 0x00000000u },
    { 12828u, 0x24cu, 0x00000000u }, { 12829u, 0x250u, 0x00000000u },
    { 12830u, 0x254u, 0x00300000u }, { 12831u, 0x258u, 0x00000000u },
    { 12832u, 0x25cu, 0x00000000u }, { 12837u, 0x270u, 0x00000000u },
    { 12838u, 0x274u, 0x00000000u }, { 12839u, 0x278u, 0x00000000u },
    { 12840u, 0x27cu, 0x00000000u }, { 12841u, 0x280u, 0x40000000u },
    { 12842u, 0x284u, 0x00000000u }, { 12844u, 0x28cu, 0x00000000u },
    { 12845u, 0x290u, 0x00000000u }, { 12846u, 0x294u, 0x00000000u },
    { 12847u, 0x298u, 0x00000000u }, { 12848u, 0x29cu, 0x00000006u },
    { 12849u, 0x2a0u, 0x40000000u }, { 12850u, 0x2a4u, 0x007f8000u },
    { 12851u, 0x2a8u, 0x00000000u }, { 12852u, 0x2acu, 0x00000000u },
    { 12853u, 0x2b0u, 0x00000000u }, { 12854u, 0x2b4u, 0x00000000u },
    { 12855u, 0x2b8u, 0x00000000u }, { 12856u, 0x2bcu, 0x00000000u },
    { 12857u, 0x2c0u, 0x00000000u }, { 12858u, 0x2c4u, 0x00000000u },
    { 12859u, 0x2c8u, 0x00000000u }, { 12861u, 0x2d0u, 0x00000000u },
    { 12862u, 0x2d4u, 0x00000000u }, { 12863u, 0x2d8u, 0x00000000u },
    { 12864u, 0x2dcu, 0x00000000u }, { 12865u, 0x2e0u, 0x00000000u },
    { 12866u, 0x2e4u, 0x00000000u }, { 12867u, 0x2e8u, 0x00000000u },
    { 12868u, 0x2ecu, 0x00000000u }, { 12869u, 0x2f0u, 0x00000000u },
    { 12870u, 0x2f4u, 0x00000000u }, { 12871u, 0x2f8u, 0x00000000u },
    { 12872u, 0x2fcu, 0x00000000u }, { 12809u, 0x200u, 0x00000000u },
    { 12810u, 0x204u, 0x00000000u }, { 12843u, 0x288u, 0x00000100u },
};

/* Second table: selective CP_HQD overrides applied by sub_9E8010. */
static const uint32_t g_hqd_init_regs[56] = {
    12809u, 12810u, 12811u, 12812u, 12813u, 12814u, 12815u, 12816u,
    12817u, 12818u, 12819u, 12820u, 12821u, 12822u, 12823u, 12824u,
    12885u, 12826u, 12827u, 12828u, 12829u, 12830u, 12831u, 12832u,
    12833u, 12834u, 12835u, 12836u, 12837u, 12838u, 12839u, 12840u,
    12841u, 12842u, 12843u, 12844u, 12845u, 12846u, 12847u, 12848u,
    12849u, 12850u, 12851u, 12852u, 12853u, 12854u, 12855u, 12856u,
    12857u, 12858u, 12859u, 12860u, 12861u, 12862u, 12863u, 12864u,
};
static const uint32_t g_hqd_init_vals[56] = {
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x0be05301u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00308509u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00300000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000100u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000006u,
    0x40000000u, 0x007f8000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
    0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u,
};

struct gpu_compute {
    int      fd;
    int      verbose;
    int      active;
    int      shm_fd;
    uint8_t *region;
    size_t   region_len;
    uint32_t *ring;
    volatile uint32_t *rptr;
    uint8_t *eop;
    uint64_t ring_va;
    uint64_t rptr_va;
    uint64_t eop_va;
    uint32_t wptr;
    uint32_t last_start;
    uint32_t last_dwords;
    uint64_t qobj;
    uint64_t softc;
    uint64_t ctx;
    int      have_softc;
    int      have_ctx;
    uint32_t q_me;
    uint32_t q_pipe;
    uint32_t q_idx;
    uint32_t q_slot;
    uint32_t q_vqid;
    int      q_magic;
    /* Direct MMIO HQD path (no /dev/gc file descriptor or GC context). */
    int      direct;
    uint32_t vmid;
    uint64_t mmio_base;
    uint64_t doorbell_base;
    uint64_t db_offset;
    uint64_t mqd_kva;
    uint64_t mqd_gpu;
    uint8_t *mqd_buf;
    uint8_t *mqd_saved;
    int      mqd_saved_valid;
    char     last_error[192];
};

struct queue_pick {
    uint32_t me;
    uint32_t pipe;
    uint32_t idx;
    uint32_t slot;
    uint32_t vqid;
    int      magic;      /* 0 direct, 1 magic set1, 2 magic set2 */
};

struct ctx_gate {
    int      active;
    uint64_t saved;
};

/* First three dwords identify the queue either as a magic tuple or, for the
   values used here, directly as (me, pipe, queue). In direct mode dword3 is
   CP_HQD_VMID.VQID. */
struct gc_queue_create_arg {
    uint32_t word0;
    uint32_t word1;
    uint32_t word2;
    uint32_t word3;
    uint64_t ring_va;
    uint64_t rptr_va;
    uint64_t mmio_base;
    uint32_t ring_code;
    uint32_t flags;
    uint64_t eop_va;
    uint32_t eop_size;
    uint32_t reserved;
};

struct gc_queue_doorbell_arg {
    uint32_t dword0;
    uint32_t dword1;
    uint32_t dword2;
    uint32_t wptr;
};

struct gc_queue_destroy_arg {
    uint32_t dword0;
    uint32_t dword1;
    uint32_t dword2;
};

_Static_assert(sizeof(struct gc_queue_create_arg) == 0x40, "queue create arg size");
_Static_assert(sizeof(struct gc_queue_doorbell_arg) == 0x10, "doorbell arg size");
_Static_assert(sizeof(struct gc_queue_destroy_arg) == 0x0c, "queue destroy arg size");

struct owner_guard {
    int      armed;
    uint64_t softc;
    uint64_t old_owner;
};

static void qlog(gpu_compute_t *q, const char *fmt, ...)
{
    if (!q || !q->verbose) return;
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    cr_log("%s", b);
}

static void qerr(gpu_compute_t *q, const char *fmt, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    cr_log("%s", b);
    if (q) snprintf(q->last_error, sizeof q->last_error, "%s", b);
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

static int kread64(uint64_t addr, uint64_t *out)
{
    return kernel_copyout((intptr_t)addr, out, sizeof *out) == 0 ? 0 : -1;
}

static int kread32(uint64_t addr, uint32_t *out)
{
    return kernel_copyout((intptr_t)addr, out, sizeof *out) == 0 ? 0 : -1;
}

static int kread8(uint64_t addr, uint8_t *out)
{
    return kernel_copyout((intptr_t)addr, out, sizeof *out) == 0 ? 0 : -1;
}

static int kwrite64(uint64_t addr, uint64_t value)
{
    return kernel_copyin(&value, (intptr_t)addr, sizeof value) == 0 ? 0 : -1;
}

static int kwrite32(uint64_t addr, uint32_t value)
{
    return kernel_copyin(&value, (intptr_t)addr, sizeof value) == 0 ? 0 : -1;
}

static int kernel_ptr_ok(uint64_t p)
{
    return (p >> 48) == 0xffffu;
}

#define GPU_MMIO_HANDLE_OFF    0x2efa538ull
#define GPU_GRBM_STATUS_REG    0x2004u

int gpu_compute_grbm_status(uint32_t *status)
{
    if (!status) return -1;
    uint64_t data_base = (uint64_t)(uintptr_t)KERNEL_ADDRESS_DATA_BASE;
    uint64_t mmio = 0;
    if (kread64(data_base + GPU_MMIO_HANDLE_OFF, &mmio) != 0 ||
        !kernel_ptr_ok(mmio))
        return -1;
    return kernel_copyout((intptr_t)(mmio + (uint64_t)GPU_GRBM_STATUS_REG * 4u),
                          status, sizeof *status) == 0 ? 0 : -1;
}

/* The generic /dev/gc ioctl entry checks ctx+0x188 (the context's suspend
   slot) and, only when it is non-NULL, calls own_gfx_ring(). own_gfx_ring()
   waits for the running game to release gfx ownership, which native games
   hold for their whole lifetime. Temporarily hide only OUR context's suspend
   pointer around the privileged queue ioctls: own_gfx_ring() is skipped and
   the ioctl runs without taking, releasing, or clobbering the game's gfx
   ownership. The pointer is restored immediately afterwards. Our own ctx is
   private to this process, unlike the global softc flag/gfx-owner fields. */
static struct ctx_gate ctx_gate_enter(gpu_compute_t *q)
{
    struct ctx_gate g = { 0, 0 };
    if (!q || !q->have_ctx || !q->ctx) return g;
    uint64_t slot = 0;
    if (kread64(q->ctx + GC_CTX_SUSPEND_OFF, &slot) != 0 || !slot) return g;
    if (kwrite64(q->ctx + GC_CTX_SUSPEND_OFF, 0) != 0) {
        qlog(q, "GPU compute: could not hide ctx suspend slot 0x%llx",
             (unsigned long long)slot);
        return g;
    }
    g.active = 1;
    g.saved = slot;
    return g;
}

static void ctx_gate_leave(gpu_compute_t *q, struct ctx_gate g)
{
    if (!g.active || !q || !q->ctx) return;
    if (kwrite64(q->ctx + GC_CTX_SUSPEND_OFF, g.saved) != 0)
        qerr(q, "GPU compute: failed to restore ctx suspend slot 0x%llx",
             (unsigned long long)g.saved);
}

static void owner_guard_begin(gpu_compute_t *q, struct owner_guard *g)
{
    memset(g, 0, sizeof *g);
    if (!q->have_softc) return;

    g->softc = q->softc;
    if (kread64(q->softc + GC_OWNER_OFF, &g->old_owner) != 0) return;
    g->armed = 1;

    /* A main-application context may only create/destroy queues while the
       softc owner is empty or itself. Temporarily clear the current owner so
       our privileged create/destroy is not silently turned into a no-op;
       owner_guard_end always puts the game's owner back. */
    if (g->old_owner) {
        if (kwrite64(q->softc + GC_OWNER_OFF, 0) == 0)
            qlog(q, "GPU compute: temporarily cleared GC owner 0x%llx",
                 (unsigned long long)g->old_owner);
        else
            qlog(q, "GPU compute: could not clear GC owner 0x%llx",
                 (unsigned long long)g->old_owner);
    }
}

static void owner_guard_end(gpu_compute_t *q, struct owner_guard *g)
{
    if (!g->armed) return;
    if (kwrite64(g->softc + GC_OWNER_OFF, g->old_owner) != 0)
        qerr(q, "GPU compute: failed to restore GC owner 0x%llx",
             (unsigned long long)g->old_owner);
    else
        qlog(q, "GPU compute: restored GC owner 0x%llx",
             (unsigned long long)g->old_owner);
}

static void discover_kernel_context(gpu_compute_t *q)
{
    uint32_t fw = kernel_get_fw_version();
    if ((fw & FW_1442_MASK) != FW_1442) {
        qlog(q, "GPU compute: fw 0x%08x is not 14.42; skipping softc owner guards",
             fw);
        return;
    }

    uint64_t data_base = (uint64_t)(uintptr_t)KERNEL_ADDRESS_DATA_BASE;
    uint64_t global_addr = data_base + GC_SOFTC_GLOBAL_OFF;
    uint64_t ptr = 0;
    if (kread64(global_addr, &ptr) == 0 && kernel_ptr_ok(ptr))
        q->softc = ptr;
    else
        q->softc = data_base + GC_SOFTC_FALLBACK_OFF;
    q->have_softc = 1;
    qlog(q, "GPU compute: data_base 0x%llx softc 0x%llx (global@0x%llx -> 0x%llx)",
         (unsigned long long)data_base, (unsigned long long)q->softc,
         (unsigned long long)global_addr, (unsigned long long)ptr);

    uint32_t pid = (uint32_t)getpid();
    for (unsigned i = 0; i < 6; i++) {
        uint64_t ctx = 0;
        if (kread64(q->softc + GC_CLIENT_SLOTS_OFF + i * 8u, &ctx) != 0 ||
            !kernel_ptr_ok(ctx))
            continue;
        uint32_t cpid = 0;
        if (kread32(ctx + GC_CTX_PID_OFF, &cpid) == 0 && cpid == pid) {
            q->ctx = ctx;
            q->have_ctx = 1;
            break;
        }
    }

    if (q->have_ctx) {
        uint32_t vmid = 0;
        uint8_t main_flag = 0, claim = 0;
        uint64_t owner = 0, gfx_owner = 0, suspend = 0;
        (void)kread32(q->ctx, &vmid);
        (void)kread8(q->ctx + GC_CTX_MAIN_FLAG_OFF, &main_flag);
        (void)kread8(q->ctx + GC_CTX_CLAIM_FLAG_OFF, &claim);
        (void)kread64(q->softc + GC_OWNER_OFF, &owner);
        (void)kread64(q->softc + GC_GFX_OWNER_OFF, &gfx_owner);
        (void)kread64(q->ctx + GC_CTX_SUSPEND_OFF, &suspend);
        cr_log("GPU compute: ctx 0x%llx vmid %u main_flag %u claim %u "
               "suspend 0x%llx gc_owner 0x%llx gfx_owner 0x%llx",
               (unsigned long long)q->ctx, vmid, main_flag, claim,
               (unsigned long long)suspend,
               (unsigned long long)owner, (unsigned long long)gfx_owner);
    } else {
        uint64_t gfx_owner = 0;
        uint64_t slots[6] = {0};
        (void)kread64(q->softc + GC_GFX_OWNER_OFF, &gfx_owner);
        for (unsigned i = 0; i < 6; i++)
            (void)kread64(q->softc + GC_CLIENT_SLOTS_OFF + i * 8u, &slots[i]);
        cr_log("GPU compute: own GC ctx not found (pid %d softc 0x%llx gfx_owner "
               "0x%llx slots %llx %llx %llx %llx %llx %llx)",
               (int)getpid(), (unsigned long long)q->softc,
               (unsigned long long)gfx_owner,
               (unsigned long long)slots[0], (unsigned long long)slots[1],
               (unsigned long long)slots[2], (unsigned long long)slots[3],
               (unsigned long long)slots[4], (unsigned long long)slots[5]);
    }
}

static void vqid_set(uint32_t bits[GC_VQID_MAX / 32], uint32_t v)
{
    if (v < GC_VQID_MAX) bits[v >> 5] |= 1u << (v & 31u);
}

static int vqid_is_set(const uint32_t bits[GC_VQID_MAX / 32], uint32_t v)
{
    return v < GC_VQID_MAX && (bits[v >> 5] & (1u << (v & 31u))) != 0;
}

static void scan_one_ctx(gpu_compute_t *q, uint64_t ctx, int is_ours,
                         uint64_t *busy_mask,
                         uint32_t used_vqid[GC_VQID_MAX / 32])
{
    uint32_t busy[GC_QUEUE_SLOTS];
    memset(busy, 0, sizeof busy);
    if (kernel_copyout((intptr_t)(ctx + GC_CTX_QUEUE_BUSY_OFF), busy, sizeof busy) != 0) {
        qlog(q, "GPU compute: cannot read ctx 0x%llx busy table",
             (unsigned long long)ctx);
        return;
    }
    uint64_t mask = 0;
    for (uint32_t s = 0; s < GC_QUEUE_SLOTS; s++) {
        if (busy[s]) {
            mask |= 1ull << s;
            /* Observed 14.42 direct queues use VQID = slot + 1. Mark it so a
               direct fallback tuple never reuses an active VQID. */
            if (s < GC_MAGIC1_SLOT) vqid_set(used_vqid, s + 1u);
        }
    }
    if (!mask) return;
    *busy_mask |= mask;

    uint32_t pid = 0;
    uint8_t main_flag = 0;
    (void)kread32(ctx + GC_CTX_PID_OFF, &pid);
    (void)kread8(ctx + GC_CTX_MAIN_FLAG_OFF, &main_flag);
    if (!is_ours) {
        cr_log("GPU compute: other ctx 0x%llx pid %u main %u busy 0x%016llx "
               "(direct %u/56, magic1 %s, magic2 %s)",
               (unsigned long long)ctx, pid, main_flag, (unsigned long long)mask,
               (unsigned)(__builtin_popcountll(mask & 0x00ffffffffffffffull)),
               (mask & (1ull << GC_MAGIC1_SLOT)) ? "busy" : "free",
               (mask & (1ull << GC_MAGIC2_SLOT)) ? "busy" : "free");
    }

    /* If a magic slot is marked busy, inspect its queue object for diagnostics
       and reserve its VQID. Normally games never touch slots 60/61. */
    uint64_t table = 0;
    int have_table = kread64(ctx + GC_CTX_QUEUE_TABLE_OFF, &table) == 0 &&
                     kernel_ptr_ok(table);
    for (uint32_t s = GC_MAGIC1_SLOT; s <= GC_MAGIC2_SLOT; s++) {
        if (!(mask & (1ull << s)) || !have_table) continue;
        uint64_t qobj = 0;
        if (kread64(table + (uint64_t)s * 8u, &qobj) != 0 || !kernel_ptr_ok(qobj))
            continue;
        uint32_t me = 0, pipe = 0, idx = 0, vqid = 0, flags = 0;
        (void)kread32(qobj + 0x00, &me);
        (void)kread32(qobj + 0x04, &pipe);
        (void)kread32(qobj + 0x08, &idx);
        (void)kread32(qobj + 0x4c, &vqid);
        (void)kread32(qobj + 0x50, &flags);
        vqid_set(used_vqid, vqid & (GC_VQID_MAX - 1u));
        cr_log("GPU compute:   magic slot %u tuple (%u,%u,%u) vqid 0x%x flags 0x%x",
               s, me, pipe, idx, vqid, flags);
    }
}

static uint64_t scan_active_queues(gpu_compute_t *q,
                                   uint32_t used_vqid[GC_VQID_MAX / 32])
{
    memset(used_vqid, 0, sizeof(uint32_t) * (GC_VQID_MAX / 32));
    vqid_set(used_vqid, GC_MAGIC1_VQID);
    vqid_set(used_vqid, GC_MAGIC2_VQID);
    if (!q || !q->have_softc) return 0;

    uint64_t ctxs[GC_CTX_MAX];
    int n = 0;
    if (q->have_ctx && q->ctx && n < GC_CTX_MAX)
        ctxs[n++] = q->ctx;
    for (unsigned i = 0; i < 6 && n < GC_CTX_MAX; i++) {
        uint64_t c = 0;
        if (kread64(q->softc + GC_CLIENT_SLOTS_OFF + (uint64_t)i * 8u, &c) == 0 &&
            kernel_ptr_ok(c))
            ctxs[n++] = c;
    }
    uint64_t owner = 0;
    if (n < GC_CTX_MAX &&
        kread64(q->softc + GC_OWNER_OFF, &owner) == 0 &&
        kernel_ptr_ok(owner))
        ctxs[n++] = owner;
    if (n < GC_CTX_MAX &&
        kread64(q->softc + GC_GFX_OWNER_OFF, &owner) == 0 &&
        kernel_ptr_ok(owner))
        ctxs[n++] = owner;

    uint64_t busy_mask = 0;
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++) {
            if (ctxs[j] == ctxs[i]) { dup = 1; break; }
        }
        if (dup) continue;
        int ours = q->have_ctx && ctxs[i] == q->ctx;
        scan_one_ctx(q, ctxs[i], ours, &busy_mask, used_vqid);
    }
    return busy_mask;
}

static int pick_queue_tuple(gpu_compute_t *q, struct queue_pick *out)
{
    uint32_t used_vqid[GC_VQID_MAX / 32];
    uint64_t busy = scan_active_queues(q, used_vqid);

    struct queue_pick best;
    memset(&best, 0, sizeof best);

    /* Prefer the kernel's hidden magic queues (slots 60/61). Games reserve all
       56 direct tuples (0..55) in their own GC context; these two slots stay
       outside that range and are free while a native game runs. */
    if (!(busy & (1ull << GC_MAGIC1_SLOT))) {
        best.me = 2; best.pipe = 3; best.idx = 4;
        best.slot = GC_MAGIC1_SLOT; best.vqid = GC_MAGIC1_VQID; best.magic = 1;
    } else if (!(busy & (1ull << GC_MAGIC2_SLOT))) {
        best.me = 2; best.pipe = 3; best.idx = 5;
        best.slot = GC_MAGIC2_SLOT; best.vqid = GC_MAGIC2_VQID; best.magic = 2;
    } else {
        int best_score = -1;
        for (uint32_t me = 1; me <= GC_QUEUE_ME_MAX; me++) {
            for (uint32_t pipe = 0; pipe < GC_QUEUE_PIPE_MAX; pipe++) {
                if (me == 2 && pipe == 3) continue; /* magic-only range */
                for (uint32_t idx = 0; idx < GC_QUEUE_IDX_MAX; idx++) {
                    uint32_t slot = (me - 1u) * 32u + pipe * 8u + idx;
                    if (busy & (1ull << slot)) continue;
                    int group = (int)((me - 1u) * 32u + pipe * 8u);
                    uint64_t group_mask = 0xffull << group;
                    int score = 0;
                    if ((busy & group_mask) == 0) score += 100;
                    score += (int)idx * 2;
                    if (me == 1) score += 3;
                    if (score > best_score) {
                        best_score = score;
                        best.me = me;
                        best.pipe = pipe;
                        best.idx = idx;
                        best.slot = slot;
                    }
                }
            }
        }
        if (best_score < 0) {
            qerr(q, "GPU compute: no free HQD slot (busy 0x%016llx)",
                 (unsigned long long)busy);
            return -1;
        }
        uint32_t vqid = best.slot + 1u;
        if (vqid >= GC_VQID_MAX || vqid_is_set(used_vqid, vqid)) {
            vqid = GC_VQID_MAX;
            for (uint32_t v = 0x39; v < GC_VQID_MAX; v++) {
                if (!vqid_is_set(used_vqid, v)) { vqid = v; break; }
            }
            for (uint32_t v = 0; vqid == GC_VQID_MAX && v < GC_VQID_MAX; v++) {
                if (!vqid_is_set(used_vqid, v)) { vqid = v; break; }
            }
        }
        if (vqid == GC_VQID_MAX) {
            qerr(q, "GPU compute: no free VQID");
            return -1;
        }
        best.vqid = vqid;
        best.magic = 0;
    }

    *out = best;
    cr_log("GPU compute: picked %s slot %u tuple (%u,%u,%u) vqid 0x%x "
           "(busy 0x%016llx)",
           best.magic ? "magic" : "direct", best.slot,
           best.me, best.pipe, best.idx, best.vqid,
           (unsigned long long)busy);
    return 0;
}

static int verify_queue_object(gpu_compute_t *q)
{
    if (!q->have_ctx) return 0;

    uint64_t table = 0, qobj = 0;
    if (kread64(q->ctx + GC_CTX_QUEUE_TABLE_OFF, &table) != 0 ||
        !kernel_ptr_ok(table) ||
        kread64(table + (uint64_t)q->q_slot * 8u, &qobj) != 0 ||
        !kernel_ptr_ok(qobj)) {
        qerr(q, "GPU compute: create returned success but ctx queue slot %u is empty "
                "(queue-owner gate?)", q->q_slot);
        return -1;
    }

    q->qobj = qobj;
    uint32_t busy = 0;
    (void)kread32(q->ctx + GC_CTX_QUEUE_BUSY_OFF + (uint64_t)q->q_slot * 4u, &busy);
    qlog(q, "GPU compute: queue object 0x%llx busy=%u", (unsigned long long)qobj, busy);

    if (q->verbose) {
        uint64_t rptr = 0, ring = 0, eop = 0, db_base = 0;
        uint32_t code = 0, eop_code = 0, db_off = 0;
        (void)kread64(qobj + 0x38, &rptr);
        (void)kread64(qobj + 0x40, &ring);
        (void)kread64(qobj + 0x58, &eop);
        (void)kread64(qobj + 0x68, &db_base);
        (void)kread32(qobj + 0x48, &code);
        (void)kread32(qobj + 0x60, &eop_code);
        (void)kread32(qobj + 0x70, &db_off);
        qlog(q, "GPU compute: qobj ring=0x%llx code=%u rptr=0x%llx eop=0x%llx "
                "eop_code=%u doorbell_base=0x%llx doorbell_field=0x%x",
             (unsigned long long)ring, code, (unsigned long long)rptr,
             (unsigned long long)eop, eop_code, (unsigned long long)db_base, db_off);
    }
    return 0;
}

/* ---- direct MMIO HQD path (no /dev/gc client context) ---------------- */

static int kread_buf(uint64_t addr, void *buf, size_t len)
{
    uint8_t *out = (uint8_t *)buf;
    for (size_t done = 0; done < len; ) {
        size_t chunk = len - done;
        if (chunk > 0x1000) chunk = 0x1000;
        if (kernel_copyout((intptr_t)(addr + done), out + done, chunk) != 0)
            return -1;
        done += chunk;
    }
    return 0;
}

static int kwrite_buf(uint64_t addr, const void *buf, size_t len)
{
    const uint8_t *in = (const uint8_t *)buf;
    for (size_t done = 0; done < len; ) {
        size_t chunk = len - done;
        if (chunk > 0x1000) chunk = 0x1000;
        if (kernel_copyin(in + done, (intptr_t)(addr + done), chunk) != 0)
            return -1;
        done += chunk;
    }
    return 0;
}

static int kbuf_matches(uint64_t addr, const void *buf, size_t len)
{
    const uint8_t *want = (const uint8_t *)buf;
    uint8_t tmp[256];
    for (size_t done = 0; done < len; ) {
        size_t chunk = len - done;
        if (chunk > sizeof tmp) chunk = sizeof tmp;
        if (kernel_copyout((intptr_t)(addr + done), tmp, chunk) != 0)
            return 0;
        if (memcmp(tmp, want + done, chunk) != 0) return 0;
        done += chunk;
    }
    return 1;
}

static int direct_mmio_r32(gpu_compute_t *q, uint32_t index, uint32_t *out)
{
    return kernel_copyout((intptr_t)(q->mmio_base + (uint64_t)index * 4u),
                          out, sizeof *out) == 0 ? 0 : -1;
}

static int direct_mmio_w32(gpu_compute_t *q, uint32_t index, uint32_t value)
{
    return kernel_copyin(&value,
                         (intptr_t)(q->mmio_base + (uint64_t)index * 4u),
                         sizeof value) == 0 ? 0 : -1;
}

static uint32_t direct_tuple(const gpu_compute_t *q)
{
    return (q->q_idx << 8) | (q->q_me * 4u) | q->q_pipe;
}

/* Same semantics as the driver's sub_DE6410/sub_DE6480: select the
   (me,pipe,queue) instance through GRBM_GFX_CNTL, access one register, then
   reset the selector. The caller holds the GC client processes paused so no
   other process can interleave a different selector value. */
static int cp_reg_read(gpu_compute_t *q, uint32_t tuple, uint32_t reg,
                       uint32_t *out)
{
    int rc = direct_mmio_w32(q, GC_MMIO_GRBM_GFX_CNTL, tuple);
    if (rc == 0)
        rc = direct_mmio_r32(q, reg, out);
    if (direct_mmio_w32(q, GC_MMIO_GRBM_GFX_CNTL, 0) != 0)
        rc = -1;
    return rc;
}

static int cp_reg_write(gpu_compute_t *q, uint32_t tuple, uint32_t reg,
                        uint32_t value)
{
    int rc = direct_mmio_w32(q, GC_MMIO_GRBM_GFX_CNTL, tuple);
    if (rc == 0)
        rc = direct_mmio_w32(q, reg, value);
    if (direct_mmio_w32(q, GC_MMIO_GRBM_GFX_CNTL, 0) != 0)
        rc = -1;
    return rc;
}

struct gc_client_pause {
    pid_t pids[GC_CTX_MAX];
    int   count;
    int   failed;
};

static void gc_clients_pause(gpu_compute_t *q, struct gc_client_pause *p)
{
    memset(p, 0, sizeof *p);
    if (!q || !q->have_softc || !q->softc) {
        p->failed = 1;
        return;
    }

    uint64_t ctxs[GC_CTX_MAX];
    int n = 0;
    for (unsigned i = 0; i < 6 && n < GC_CTX_MAX; i++) {
        uint64_t c = 0;
        if (kread64(q->softc + GC_CLIENT_SLOTS_OFF + (uint64_t)i * 8u, &c) == 0 &&
            kernel_ptr_ok(c))
            ctxs[n++] = c;
    }
    uint64_t c = 0;
    if (n < GC_CTX_MAX && kread64(q->softc + GC_OWNER_OFF, &c) == 0 &&
        kernel_ptr_ok(c))
        ctxs[n++] = c;
    if (n < GC_CTX_MAX && kread64(q->softc + GC_GFX_OWNER_OFF, &c) == 0 &&
        kernel_ptr_ok(c))
        ctxs[n++] = c;

    pid_t self = getpid();
    for (int i = 0; i < n; i++) {
        int dup = 0;
        for (int j = 0; j < i; j++)
            if (ctxs[j] == ctxs[i]) { dup = 1; break; }
        if (dup) continue;
        uint32_t vmid = 0, pid = 0;
        if (kread32(ctxs[i], &vmid) != 0 || vmid < 1 || vmid > 15)
            continue;
        if (kread32(ctxs[i] + GC_CTX_PID_OFF, &pid) != 0 || pid <= 1 ||
            (pid_t)pid == self)
            continue;
        if (kill((pid_t)pid, 0) != 0 && errno == ESRCH)
            continue;
        int seen = 0;
        for (int j = 0; j < p->count; j++)
            if (p->pids[j] == (pid_t)pid) { seen = 1; break; }
        if (!seen && p->count < (int)(sizeof p->pids / sizeof p->pids[0]))
            p->pids[p->count++] = (pid_t)pid;
    }

    int stopped = 0;
    for (int i = 0; i < p->count; i++) {
        if (kill(p->pids[i], SIGSTOP) == 0) {
            stopped++;
        } else if (errno != ESRCH) {
            p->failed = 1;
            cr_log("GPU compute: SIGSTOP pid %d failed: errno %d (%s)",
                   (int)p->pids[i], errno, strerror(errno));
        }
    }
    if (stopped)
        usleep(5000); /* let any in-flight driver ioctl leave the kernel */
    if (p->count)
        qlog(q, "GPU compute: paused %d GC client process(es) for %d ms",
             stopped, stopped ? 5 : 0);
}

static void gc_clients_resume(struct gc_client_pause *p)
{
    for (int i = 0; i < p->count; i++)
        (void)kill(p->pids[i], SIGCONT);
}

static int direct_eop_order(uint32_t eop_size)
{
    if (!eop_size || (eop_size & (eop_size - 1u)))
        return -1;
    unsigned lg = 0;
    while ((1u << lg) < eop_size)
        lg++;
    if (lg < 2)
        return 0;
    if (lg - 2 > 28)
        return -1;
    return (int)(lg - 2);
}

static void direct_restore_mqd(gpu_compute_t *q)
{
    if (!q || !q->direct || !q->mqd_saved || !q->mqd_saved_valid)
        return;
    if (kwrite_buf(q->mqd_kva, q->mqd_saved, 4096) != 0)
        qerr(q, "GPU compute: direct MQD snapshot restore failed at 0x%llx",
             (unsigned long long)q->mqd_kva);
    else
        qlog(q, "GPU compute: direct MQD snapshot restored");
    q->mqd_saved_valid = 0;
}

/* Build the 4 KiB MQD image exactly as the 14.42 queue-create path does:
   apply the static register/MQD init table, then mirror the per-queue fields
   that the driver changes for our ring/rptr/eop/doorbell/vmid. */
static int direct_fill_mqd(gpu_compute_t *q, uint32_t v16)
{
    if (!q->mqd_buf) return -1;
    int eop_order = direct_eop_order(EOP_BYTES);
    if (eop_order < 0) return -1;
    uint8_t *m = q->mqd_buf;
    memset(m, 0, 4096);

    for (size_t i = 0; i < sizeof g_mqd_init / sizeof g_mqd_init[0]; i++) {
        uint32_t off = g_mqd_init[i].mqd_off & ~3u;
        if (off + 4u <= 4096u)
            memcpy(m + off, &g_mqd_init[i].value, 4);
    }

    uint32_t v13 = ((uint32_t)eop_order - 1u) | 0x02000000u;
    uint32_t v17 = ((q->q_vqid << 16) & 0x03FF0000u) |
                   q->vmid | (q->vmid << 8);
    uint32_t db_index = (uint32_t)(q->db_offset >> 2);
    uint32_t db_ctrl = (4u * db_index) | 0x40000000u;
    uint32_t x;

    x = (uint32_t)(q->eop_va >> 8);  memcpy(m + 660, &x, 4);
    x = (uint32_t)(q->eop_va >> 40); memcpy(m + 664, &x, 4);
    memcpy(m + 668, &v13, 4);
    x = (uint32_t)q->mqd_gpu;        memcpy(m + 512, &x, 4);
    x = (uint32_t)(q->mqd_gpu >> 32); memcpy(m + 516, &x, 4);
    x = 0x02000000u;                 memcpy(m + 648, &x, 4);
    x = (uint32_t)(q->ring_va >> 8); memcpy(m + 544, &x, 4);
    x = (uint32_t)(q->ring_va >> 40); memcpy(m + 548, &x, 4);
    memcpy(m + 580, &v16, 4);
    x = (uint32_t)q->rptr_va;        memcpy(m + 556, &x, 4);
    x = (uint32_t)(q->rptr_va >> 32); memcpy(m + 560, &x, 4);
    memcpy(m + 572, &db_ctrl, 4);
    memcpy(m + 524, &v17, 4);

    x = 0xFFFFFFFFu;
    memcpy(m + 92, &x, 4);
    memcpy(m + 96, &x, 4);
    memcpy(m + 104, &x, 4);
    memcpy(m + 108, &x, 4);

    x = 2u; /* sub_1032A00 tail */
    memcpy(m + 428, &x, 4);
    return 0;
}

static int direct_queue_destroy(gpu_compute_t *q, int restore_mqd);

static int direct_queue_activate(gpu_compute_t *q)
{
    if (!q || !q->direct) return -1;
    uint32_t tuple = direct_tuple(q);
    int eop_order = direct_eop_order(EOP_BYTES);
    if (eop_order < 0) {
        qerr(q, "GPU compute: bad EOP size");
        return -1;
    }

    uint64_t data_base = (uint64_t)(uintptr_t)KERNEL_ADDRESS_DATA_BASE;
    uint16_t chip_word = 0;
    if (kernel_copyout((intptr_t)(data_base + GC_CHIP_WORD_OFF),
                       &chip_word, sizeof chip_word) != 0) {
        qerr(q, "GPU compute: cannot read GC chip revision");
        return -1;
    }
    int gen3 = (((uint32_t)chip_word - 5082u) & 0xFFFDu) == 0;
    uint32_t v23 = gen3 ? (q->q_idx == 0 ? 1u : 0u) : 1u;

    uint32_t v13 = ((uint32_t)eop_order - 1u) | 0x02000000u;
    uint32_t v17 = ((q->q_vqid << 16) & 0x03FF0000u) |
                   q->vmid | (q->vmid << 8);
    uint32_t db_index = (uint32_t)(q->db_offset >> 2);
    uint32_t db_ctrl = (4u * db_index) | 0x40000000u;

    struct gc_client_pause pause;
    gc_clients_pause(q, &pause);
    if (pause.failed) {
        qerr(q, "GPU compute: could not pause all GC clients; refusing direct queue setup");
        gc_clients_resume(&pause);
        return -1;
    }

    int rc = -1;
    uint32_t pq_status = 0;
    int pq_locked = 0;
    int done = 0;

    if (direct_mmio_r32(q, GC_MMIO_CP_PQ_STATUS, &pq_status) != 0) {
        qerr(q, "GPU compute: cannot read CP_PQ_STATUS");
        goto out;
    }

    uint32_t active = 0;
    if (cp_reg_read(q, tuple, GC_MMIO_CP_HQD_ACTIVE, &active) != 0) {
        qerr(q, "GPU compute: cannot read CP_HQD_ACTIVE for slot %u", q->q_slot);
        goto out;
    }
    if (active & 1u) {
        qerr(q, "GPU compute: HQD slot %u is already active (0x%x)",
             q->q_slot, active);
        goto out;
    }

    if (direct_mmio_w32(q, GC_MMIO_CP_PQ_STATUS, pq_status | 1u) != 0) {
        qerr(q, "GPU compute: cannot lock CP_PQ_STATUS");
        goto out;
    }
    pq_locked = 1;

    /* sub_9E7910/sub_9E8010: static register table. */
    for (size_t i = 0; i < sizeof g_mqd_init / sizeof g_mqd_init[0]; i++) {
        if (cp_reg_write(q, tuple, g_mqd_init[i].reg, g_mqd_init[i].value) != 0) {
            qerr(q, "GPU compute: direct register init failed at 0x%x",
                 g_mqd_init[i].reg);
            goto out;
        }
    }

    uint32_t pqc = 0;
    if (cp_reg_read(q, tuple, GC_MMIO_CP_HQD_PQ_CTRL, &pqc) != 0) {
        qerr(q, "GPU compute: cannot read CP_HQD_PQ_CONTROL");
        goto out;
    }
    uint32_t v14 = (pqc & 0xDDFFFFC0u) |
                   (q->vmid ? 0u : 0xC0000000u) |
                   (RING_CODE - 1u);
    uint32_t v16 = v14 | 0x32000000u; /* driver a1 == NULL variant */

    if (direct_fill_mqd(q, v16) != 0 ||
        kwrite_buf(q->mqd_kva, q->mqd_buf, 4096) != 0 ||
        !kbuf_matches(q->mqd_kva, q->mqd_buf, 4096)) {
        qerr(q, "GPU compute: MQD write/verify failed at 0x%llx",
             (unsigned long long)q->mqd_kva);
        goto out;
    }

    uint32_t v = 0;
    if (cp_reg_read(q, tuple, 12419u, &v) != 0 ||
        cp_reg_write(q, tuple, 12419u, v & 0x7FFFFFFFu) != 0) {
        qerr(q, "GPU compute: CP_PQ_WPTR_POLL_CNTL access failed");
        goto out;
    }
    if (cp_reg_read(q, tuple, 12824u, &v) != 0 ||
        cp_reg_write(q, tuple, 12824u, v & 0x7FFFFFFFu) != 0 ||
        cp_reg_write(q, tuple, 12824u, v & 0x3FFFFFFFu) != 0 ||
        cp_reg_write(q, tuple, GC_MMIO_CP_HQD_DEQUEUE, 0) != 0 ||
        cp_reg_write(q, tuple, 12419u, 0) != 0) {
        qerr(q, "GPU compute: direct queue reset sequence failed");
        goto out;
    }

    if (cp_reg_write(q, tuple, GC_MMIO_CP_HQD_EOP_BASE,
                     (uint32_t)(q->eop_va >> 8)) != 0 ||
        cp_reg_write(q, tuple, 12847u, (uint32_t)(q->eop_va >> 40)) != 0 ||
        cp_reg_write(q, tuple, 12848u, v13) != 0 ||
        cp_reg_write(q, tuple, 12849u, 0) != 0 ||
        cp_reg_write(q, tuple, 12850u, 0) != 0 ||
        cp_reg_write(q, tuple, 12861u, 0) != 0 ||
        cp_reg_write(q, tuple, 12849u, 0x80000000u) != 0 ||
        cp_reg_write(q, tuple, 12841u, 0) != 0) {
        qerr(q, "GPU compute: direct EOP setup failed");
        goto out;
    }

    if (cp_reg_write(q, tuple, 12809u, (uint32_t)q->mqd_gpu) != 0 ||
        cp_reg_write(q, tuple, 12810u, (uint32_t)(q->mqd_gpu >> 32)) != 0 ||
        cp_reg_write(q, tuple, 12843u, 0x02000000u) != 0 ||
        cp_reg_write(q, tuple, GC_MMIO_CP_HQD_PQ_BASE,
                     (uint32_t)(q->ring_va >> 8)) != 0 ||
        cp_reg_write(q, tuple, 12818u, (uint32_t)(q->ring_va >> 40)) != 0 ||
        cp_reg_write(q, tuple, GC_MMIO_CP_HQD_PQ_CTRL, v16) != 0 ||
        cp_reg_write(q, tuple, 12820u, (uint32_t)q->rptr_va) != 0 ||
        cp_reg_write(q, tuple, 12821u, (uint32_t)(q->rptr_va >> 32)) != 0 ||
        cp_reg_write(q, tuple, 12824u, db_ctrl) != 0 ||
        cp_reg_write(q, tuple, 12815u, 0) != 0 ||
        cp_reg_write(q, tuple, 12816u, 0) != 0 ||
        cp_reg_write(q, tuple, GC_MMIO_CP_HQD_VMID, v17) != 0) {
        qerr(q, "GPU compute: direct queue base setup failed");
        goto out;
    }

    for (size_t i = 0; i < sizeof g_hqd_init_regs / sizeof g_hqd_init_regs[0]; i++) {
        uint32_t reg = g_hqd_init_regs[i];
        uint32_t bit = reg - 12813u;
        if (bit <= 0x1Bu && ((267370499u >> bit) & 1u)) {
            if (cp_reg_write(q, tuple, reg, g_hqd_init_vals[i]) != 0) {
                qerr(q, "GPU compute: direct HQD override 0x%x failed", reg);
                goto out;
            }
        }
    }

    if (cp_reg_write(q, tuple, 11798u, 0xFFFFFFFFu) != 0 ||
        cp_reg_write(q, tuple, 11799u, 0xFFFFFFFFu) != 0 ||
        cp_reg_write(q, tuple, 11801u, 0xFFFFFFFFu) != 0 ||
        cp_reg_write(q, tuple, 11802u, 0xFFFFFFFFu) != 0 ||
        cp_reg_write(q, tuple, 12866u, 0) != 0 ||
        cp_reg_write(q, tuple, 12865u, 0) != 0 ||
        cp_reg_write(q, tuple, 12867u, 0) != 0 ||
        cp_reg_write(q, tuple, GC_MMIO_GDS_MAX_WAVE_ID,
                     gen3 ? 2047u : 1279u) != 0 ||
        cp_reg_write(q, tuple, GC_MMIO_CP_HQD_PQ_RPTR, 0) != 0 ||
        cp_reg_write(q, tuple, GC_MMIO_CP_HQD_PQ_WPTR, 0) != 0 ||
        cp_reg_write(q, tuple, 12864u, 0) != 0 ||
        cp_reg_write(q, tuple, GC_MMIO_CP_HQD_GDS_STATE, v23) != 0) {
        qerr(q, "GPU compute: direct queue final setup failed");
        goto out;
    }

    q->wptr = 0;
    q->last_start = 0;
    q->last_dwords = 0;
    if (cp_reg_write(q, tuple, GC_MMIO_CP_HQD_ACTIVE, 1u) != 0) {
        uint32_t chk = 0;
        if (cp_reg_read(q, tuple, GC_MMIO_CP_HQD_ACTIVE, &chk) == 0 &&
            (chk & 1u))
            q->active = 1;
        qerr(q, "GPU compute: CP_HQD_ACTIVE write failed");
        goto out;
    }
    q->active = 1;
    done = 1;

out:
    if (pq_locked) {
        uint32_t cur = 0;
        if (direct_mmio_r32(q, GC_MMIO_CP_PQ_STATUS, &cur) == 0)
            (void)direct_mmio_w32(q, GC_MMIO_CP_PQ_STATUS, cur & ~1u);
        else
            (void)direct_mmio_w32(q, GC_MMIO_CP_PQ_STATUS, pq_status & ~1u);
    }
    gc_clients_resume(&pause);
    if (!done) {
        if (q->active)
            (void)direct_queue_destroy(q, 1);
        else
            direct_restore_mqd(q);
        rc = -1;
    } else {
        rc = 0;
        cr_log("GPU compute: direct HQD active (slot %u tuple me=%u pipe=%u "
               "queue=%u vqid=0x%x vmid=%u mqd=0x%llx/0x%llx db=0x%llx+0x%llx "
               "chip=0x%x gen=%d)",
               q->q_slot, q->q_me, q->q_pipe, q->q_idx, q->q_vqid, q->vmid,
               (unsigned long long)q->mqd_kva, (unsigned long long)q->mqd_gpu,
               (unsigned long long)q->doorbell_base,
               (unsigned long long)q->db_offset, chip_word, gen3 ? 3 : 2);
    }
    return rc;
}

static int direct_queue_destroy(gpu_compute_t *q, int restore_mqd)
{
    if (!q || !q->direct) return -1;
    if (!q->active) {
        if (restore_mqd) direct_restore_mqd(q);
        return 0;
    }

    struct gc_client_pause pause;
    gc_clients_pause(q, &pause);

    uint32_t tuple = direct_tuple(q);
    uint32_t pq_status = 0;
    int pq_locked = 0;
    if (direct_mmio_r32(q, GC_MMIO_CP_PQ_STATUS, &pq_status) == 0 &&
        direct_mmio_w32(q, GC_MMIO_CP_PQ_STATUS, pq_status | 1u) == 0)
        pq_locked = 1;

    uint32_t active = 0;
    int alive = 0;
    int active_known = 0;
    if (cp_reg_read(q, tuple, GC_MMIO_CP_HQD_ACTIVE, &active) == 0) {
        active_known = 1;
        if (active & 1u) {
            alive = 1;
            if (cp_reg_write(q, tuple, GC_MMIO_CP_HQD_DEQUEUE, 2u) != 0)
                qerr(q, "GPU compute: direct dequeue request failed");
            int cleared = 0;
            for (int i = 0; i < 1000; i++) {
                uint32_t a = 0;
                if (cp_reg_read(q, tuple, GC_MMIO_CP_HQD_ACTIVE, &a) == 0 &&
                    !(a & 1u)) {
                    cleared = 1;
                    break;
                }
                usleep(1000);
            }
            if (!cleared)
                qerr(q, "GPU compute: direct HQD slot %u did not deactivate",
                     q->q_slot);
            else
                alive = 0;
            uint32_t dbc = 0;
            if (cp_reg_read(q, tuple, 12824u, &dbc) == 0) {
                (void)cp_reg_write(q, tuple, 12824u, dbc & 0x7FFFFFFFu);
                (void)cp_reg_write(q, tuple, 12824u, 0);
            }
            (void)cp_reg_write(q, tuple, GC_MMIO_CP_HQD_DEQUEUE, 0);
            (void)cp_reg_write(q, tuple, GC_MMIO_CP_HQD_PQ_WPTR, 0);
            (void)cp_reg_write(q, tuple, 12864u, 0);
            (void)cp_reg_write(q, tuple, GC_MMIO_CP_HQD_PQ_RPTR, 0);
        }
    }

    if (pq_locked) {
        uint32_t cur = 0;
        if (direct_mmio_r32(q, GC_MMIO_CP_PQ_STATUS, &cur) == 0)
            (void)direct_mmio_w32(q, GC_MMIO_CP_PQ_STATUS, cur & ~1u);
        else
            (void)direct_mmio_w32(q, GC_MMIO_CP_PQ_STATUS, pq_status & ~1u);
    }
    gc_clients_resume(&pause);

    if (!active_known || alive) {
        qerr(q, "GPU compute: leaving direct HQD state intact after failed dequeue");
        return -1;
    }
    q->active = 0;
    q->wptr = 0;
    if (restore_mqd)
        direct_restore_mqd(q);
    return 0;
}

static int discover_softc_direct(gpu_compute_t *q)
{
    uint32_t fw = kernel_get_fw_version();
    if ((fw & FW_1442_MASK) != FW_1442) return -1;
    uint64_t data_base = (uint64_t)(uintptr_t)KERNEL_ADDRESS_DATA_BASE;
    uint64_t global_addr = data_base + GC_SOFTC_GLOBAL_OFF;
    uint64_t ptr = 0;
    if (kread64(global_addr, &ptr) == 0 && kernel_ptr_ok(ptr))
        q->softc = ptr;
    else
        q->softc = data_base + GC_SOFTC_FALLBACK_OFF;
    q->have_softc = 1;
    qlog(q, "GPU compute: direct softc 0x%llx (global@0x%llx -> 0x%llx)",
         (unsigned long long)q->softc, (unsigned long long)global_addr,
         (unsigned long long)ptr);
    return 0;
}

static int direct_queue_open(gpu_compute_t *q, uint32_t vmid)
{
    uint64_t data_base = (uint64_t)(uintptr_t)KERNEL_ADDRESS_DATA_BASE;
    uint64_t mmio = 0, mqd_k = 0, mqd_g = 0, db = 0;
    if (kread64(data_base + GPU_MMIO_HANDLE_OFF, &mmio) != 0 ||
        !kernel_ptr_ok(mmio)) {
        qerr(q, "GPU compute: GC MMIO handle unavailable");
        return -1;
    }
    if (kread64(data_base + GC_MQD_KERNEL_PTR_OFF, &mqd_k) != 0 ||
        !kernel_ptr_ok(mqd_k) ||
        kread64(data_base + GC_MQD_GPU_PTR_OFF, &mqd_g) != 0 || !mqd_g ||
        kread64(data_base + GC_DOORBELL_PTR_OFF, &db) != 0 ||
        !kernel_ptr_ok(db)) {
        qerr(q, "GPU compute: GC MQD/doorbell mappings unavailable "
                "(c30=0x%llx c40=0x%llx db=0x%llx)",
             (unsigned long long)mqd_k, (unsigned long long)mqd_g,
             (unsigned long long)db);
        return -1;
    }

    struct queue_pick pick;
    if (pick_queue_tuple(q, &pick) != 0)
        return -1;
    if (!pick.magic) {
        qerr(q, "GPU compute: direct queue requires a free magic HQD slot "
                "(picked slot %u)", pick.slot);
        return -1;
    }

    q->q_me = pick.me;
    q->q_pipe = pick.pipe;
    q->q_idx = pick.idx;
    q->q_slot = pick.slot;
    q->q_vqid = pick.vqid;
    q->q_magic = pick.magic;
    q->vmid = vmid;
    q->mmio_base = mmio;
    q->doorbell_base = db;
    q->mqd_kva = mqd_k + (uint64_t)pick.slot * 0x1000u;
    q->mqd_gpu = mqd_g + (uint64_t)pick.slot * 0x1000u;
    uint32_t db_index = 2u * pick.slot + (vmid ? 4096u : 0u);
    q->db_offset = (uint64_t)db_index * 4u;

    q->mqd_buf = (uint8_t *)malloc(4096);
    q->mqd_saved = (uint8_t *)malloc(4096);
    if (!q->mqd_buf || !q->mqd_saved) {
        qerr(q, "GPU compute: out of memory for direct MQD buffers");
        return -1;
    }
    if (kread_buf(q->mqd_kva, q->mqd_saved, 4096) != 0) {
        qerr(q, "GPU compute: cannot snapshot MQD page 0x%llx",
             (unsigned long long)q->mqd_kva);
        return -1;
    }
    q->mqd_saved_valid = 1;
    if (direct_queue_activate(q) != 0)
        return -1;
    return 0;
}

/* ---- legacy /dev/gc ioctl path --------------------------------------- */

static int queue_destroy(gpu_compute_t *q);

/* Every stage-2 GC ioctl passes through gc own_gfx_ring (softc+0x412b8).
   GnmDriver releases that ownership right after submit with ioctl 0xC0048116
   (gc_imdone_main). Do the same after each of our queue ioctls so an idle
   payload can never leave a game sleeping in "other process uses gfx". */
static void release_gfx_owner(gpu_compute_t *q)
{
    if (!q || !q->have_softc || !q->have_ctx) return;
    uint64_t owner = 0;
    if (kread64(q->softc + GC_GFX_OWNER_OFF, &owner) != 0) return;
    if (owner != q->ctx) {
        qlog(q, "GPU compute: not gfx owner before release (owner 0x%llx)",
             (unsigned long long)owner);
        return;
    }

    uint32_t arg = 0;
    errno = 0;
    int rc = ioctl(q->fd, GC_IOCTL_GFX_RELEASE, &arg);
    int ierr = errno;
    uint64_t after = 0;
    (void)kread64(q->softc + GC_GFX_OWNER_OFF, &after);
    if (rc != 0) {
        qerr(q, "GPU compute: gfx owner release failed: rc=%d errno=%d (%s) "
                "owner=0x%llx", rc, ierr, strerror(ierr),
             (unsigned long long)after);
    } else if (after == q->ctx) {
        qerr(q, "GPU compute: gfx owner 0x%llx did not clear after release",
             (unsigned long long)after);
    } else {
        qlog(q, "GPU compute: released gfx owner 0x%llx -> 0x%llx",
             (unsigned long long)owner, (unsigned long long)after);
    }
}

static int queue_create(gpu_compute_t *q)
{
    if (q->direct)
        return direct_queue_activate(q);

    struct queue_pick pick;
    if (pick_queue_tuple(q, &pick) != 0)
        return -1;
    q->q_me = pick.me;
    q->q_pipe = pick.pipe;
    q->q_idx = pick.idx;
    q->q_slot = pick.slot;
    q->q_vqid = pick.vqid;
    q->q_magic = pick.magic;

    struct owner_guard og;
    owner_guard_begin(q, &og);

    struct gc_queue_create_arg arg;
    memset(&arg, 0, sizeof arg);
    if (q->q_magic == 1) {
        arg.word0 = GC_MAGIC1;
        arg.word1 = GC_MAGIC2;
        arg.word2 = GC_MAGIC3;
        arg.word3 = GC_TOKEN;
    } else if (q->q_magic == 2) {
        arg.word0 = GC_MAGIC2_0;
        arg.word1 = GC_MAGIC2_1;
        arg.word2 = GC_MAGIC2_2;
        arg.word3 = GC_MAGIC2_3;
    } else {
        arg.word0 = q->q_me;
        arg.word1 = q->q_pipe;
        arg.word2 = q->q_idx;
        arg.word3 = q->q_vqid;
    }
    arg.ring_va = q->ring_va;
    arg.rptr_va = q->rptr_va;
    arg.mmio_base = 0;
    arg.ring_code = RING_CODE;
    arg.flags = 0;
    arg.eop_va = q->eop_va;
    arg.eop_size = EOP_BYTES;

    struct ctx_gate gate = ctx_gate_enter(q);
    errno = 0;
    int rc = ioctl(q->fd, GC_IOCTL_QUEUE_CREATE, &arg);
    int ierr = errno;
    ctx_gate_leave(q, gate);
    owner_guard_end(q, &og);
    if (!gate.active) release_gfx_owner(q);

    if (rc != 0) {
        qerr(q, "GPU compute: queue create ioctl failed: rc=%d errno=%d (%s)",
             rc, ierr, strerror(ierr));
        return -1;
    }

    q->active = 1;
    q->wptr = 0;
    q->last_start = 0;
    q->last_dwords = 0;
    if (verify_queue_object(q) != 0) {
        (void)queue_destroy(q);
        return -1;
    }

    cr_log("GPU compute: queue ready (%s tuple me=%u pipe=%u queue=%u "
           "slot=%u vqid=0x%x) ring=0x%llx rptr=0x%llx eop=0x%llx",
           q->q_magic ? "magic" : "direct",
           q->q_me, q->q_pipe, q->q_idx, q->q_slot, q->q_vqid,
           (unsigned long long)q->ring_va, (unsigned long long)q->rptr_va,
           (unsigned long long)q->eop_va);
    return 0;
}

static int queue_destroy(gpu_compute_t *q)
{
    if (q->direct)
        return direct_queue_destroy(q, 0);

    struct gc_queue_destroy_arg arg;
    if (q->q_magic == 1) {
        arg.dword0 = GC_MAGIC1; arg.dword1 = GC_MAGIC2; arg.dword2 = GC_MAGIC3;
    } else if (q->q_magic == 2) {
        arg.dword0 = GC_MAGIC2_0; arg.dword1 = GC_MAGIC2_1; arg.dword2 = GC_MAGIC2_2;
    } else {
        arg.dword0 = q->q_me; arg.dword1 = q->q_pipe; arg.dword2 = q->q_idx;
    }
    struct owner_guard og;
    owner_guard_begin(q, &og);
    struct ctx_gate gate = ctx_gate_enter(q);
    errno = 0;
    int rc = ioctl(q->fd, GC_IOCTL_QUEUE_DESTROY, &arg);
    int ierr = errno;
    ctx_gate_leave(q, gate);
    owner_guard_end(q, &og);
    if (!gate.active) release_gfx_owner(q);
    q->active = 0;
    q->qobj = 0;
    if (rc != 0) {
        qerr(q, "GPU compute: queue destroy ioctl failed: rc=%d errno=%d (%s)",
             rc, ierr, strerror(ierr));
        return -1;
    }
    return 0;
}

static int queue_reset_ring(gpu_compute_t *q)
{
    qlog(q, "GPU compute: resetting queue ring at wptr=%u", q->wptr);
    if (q->active)
        (void)queue_destroy(q);

    memset((void *)q->ring, 0, RING_BYTES);
    memset((void *)q->rptr, 0, RPTR_BYTES);
    memset(q->eop, 0, EOP_BYTES);
    flush_range(q->ring, RING_BYTES);
    flush_range((const void *)q->rptr, RPTR_BYTES);
    flush_range(q->eop, EOP_BYTES);
    q->wptr = 0;

    return queue_create(q);
}

static int compute_alloc_ring(gpu_compute_t *q, int verbose,
                              gpu_compute_check_va_fn check_va, void *check_ud)
{
    q->verbose = verbose;
    q->shm_fd = -1;

    q->shm_fd = shm_open(SHM_ANON, O_RDWR | O_CREAT, 0777);
    if (q->shm_fd < 0 || ftruncate(q->shm_fd, (off_t)SHM_BYTES) != 0) {
        qerr(q, "GPU compute: shm setup failed: errno %d (%s)", errno, strerror(errno));
        return -1;
    }

    q->region = (uint8_t *)mmap(NULL, SHM_BYTES, PROT_GPU_RW,
                                MAP_SHARED | MAP_ALIGNED(SHM_ALIGN_LOG2),
                                q->shm_fd, 0);
    if (q->region == MAP_FAILED) {
        q->region = NULL;
        qerr(q, "GPU compute: shm mmap(0x%x align 2^%d) failed: errno %d (%s)",
             SHM_BYTES, SHM_ALIGN_LOG2, errno, strerror(errno));
        return -1;
    }
    q->region_len = SHM_BYTES;
    memset(q->region, 0, SHM_BYTES);
    flush_range(q->region, SHM_USED);

    q->ring = (uint32_t *)(void *)(q->region + RING_OFF);
    q->rptr = (volatile uint32_t *)(void *)(q->region + RPTR_OFF);
    q->eop = q->region + EOP_OFF;
    q->ring_va = (uint64_t)(uintptr_t)q->ring;
    q->rptr_va = (uint64_t)(uintptr_t)q->rptr;
    q->eop_va = (uint64_t)(uintptr_t)q->eop;

    if ((q->ring_va & 0xff) != 0 || (q->rptr_va & 0x3f) != 0 || (q->eop_va & 0xff) != 0) {
        qerr(q, "GPU compute: bad buffer alignments ring=0x%llx rptr=0x%llx eop=0x%llx",
             (unsigned long long)q->ring_va, (unsigned long long)q->rptr_va,
             (unsigned long long)q->eop_va);
        return -1;
    }

    if (check_va) {
        if (check_va(check_ud, q->ring_va, "compute ring") != 0 ||
            check_va(check_ud, q->rptr_va, "compute rptr") != 0 ||
            check_va(check_ud, q->eop_va, "compute eop") != 0) {
            qerr(q, "GPU compute: GPU mapping check failed; not creating queue");
            return -1;
        }
    }
    return 0;
}

gpu_compute_t *gpu_compute_open(int gc_fd, int verbose,
                                gpu_compute_check_va_fn check_va, void *check_ud)
{
    if (gc_fd < 0) return NULL;

    /* Queue-create magic tuples, ioctls and HQD slots below are specific to
       the 14.42 GC driver. Do not send them to any other firmware. */
    uint32_t fw = kernel_get_fw_version();
    if ((fw & FW_1442_MASK) != FW_1442) {
        cr_log("GPU compute: firmware 0x%08x is not 14.42; GPU DMA backend disabled",
               fw);
        return NULL;
    }

    gpu_compute_t *q = (gpu_compute_t *)calloc(1, sizeof *q);
    if (!q) return NULL;
    q->fd = gc_fd;
    q->direct = 0;

    if (compute_alloc_ring(q, verbose, check_va, check_ud) != 0) {
        gpu_compute_close(q);
        return NULL;
    }

    discover_kernel_context(q);

    if (queue_create(q) != 0) {
        gpu_compute_close(q);
        return NULL;
    }

    return q;
}

/* Open a compute queue without opening /dev/gc: program a free hidden HQD
   slot directly through the kernel's GC MMIO mapping. No GC client context,
   gfx-owner handoff or primary-ring reinitialization is involved. */
gpu_compute_t *gpu_compute_open_direct(int verbose, uint32_t vmid,
                                       gpu_compute_check_va_fn check_va,
                                       void *check_ud)
{
    uint32_t fw = kernel_get_fw_version();
    if ((fw & FW_1442_MASK) != FW_1442) {
        cr_log("GPU compute: firmware 0x%08x is not 14.42; direct queue disabled",
               fw);
        return NULL;
    }

    gpu_compute_t *q = (gpu_compute_t *)calloc(1, sizeof *q);
    if (!q) return NULL;
    q->fd = -1;
    q->direct = 1;
    q->vmid = vmid;

    if (compute_alloc_ring(q, verbose, check_va, check_ud) != 0) {
        gpu_compute_close(q);
        return NULL;
    }

    if (discover_softc_direct(q) != 0 || direct_queue_open(q, vmid) != 0) {
        gpu_compute_close(q);
        return NULL;
    }

    return q;
}

/* The 14.42 kernel's GC context teardown walks the softc gfx-owner stack
   (softc+0x412a8/0x412b0) and, for a non-owner client with a live suspend
   slot, installs the closing context as gfx owner instead of the next owner,
   leaving the running game with a stale owner pointer and corrupted flags.
   Detach ourselves cleanly before close(): pop our context from the owner
   stack, restore the remaining owner (or clear if none), free our suspend
   slot and zero ctx+0x188 so close() skips that teardown path entirely. */
static void session_detach(gpu_compute_t *q)
{
    if (!q || !q->have_softc || !q->have_ctx || !q->ctx) return;
    uint64_t softc = q->softc;
    uint64_t ctx = q->ctx;
    uint64_t head = 0, next = 0;
    if (kread64(softc + GC_OWNER_LIST_OFF, &head) != 0) return;
    if (head != ctx) {
        qlog(q, "GPU compute: ctx 0x%llx is not owner-list head 0x%llx; "
                "leaving kernel teardown", (unsigned long long)ctx,
             (unsigned long long)head);
        return;
    }
    (void)kread64(softc + GC_OWNER_LIST_TAIL_OFF, &next);
    if (!kernel_ptr_ok(next)) next = 0;

    (void)kwrite64(softc + GC_OWNER_LIST_OFF, next);
    (void)kwrite64(softc + GC_OWNER_LIST_TAIL_OFF, 0);
    if (next) {
        uint32_t next_pid = 0;
        (void)kread32(next + GC_CTX_PID_OFF, &next_pid);
        (void)kwrite64(softc + GC_GFX_OWNER_OFF, next);
        (void)kwrite64(softc + GC_GFX_RING_OWNER_OFF, next);
        (void)kwrite32(softc + GC_OWNER_PID_OFF, next_pid);
    } else {
        (void)kwrite64(softc + GC_GFX_OWNER_OFF, 0);
        (void)kwrite64(softc + GC_GFX_RING_OWNER_OFF, 0);
        (void)kwrite32(softc + GC_OWNER_PID_OFF, 0);
        (void)kwrite64(softc + 0x412a0ull, 0);
    }

    uint64_t slot = 0;
    if (kread64(ctx + GC_CTX_SUSPEND_OFF, &slot) == 0 && slot) {
        int valid = 0;
        for (unsigned i = 0; i < GC_SUSPEND_SLOT_COUNT; i++) {
            if (slot == softc + GC_SUSPEND_SLOTS_OFF + i * GC_SUSPEND_SLOT_STRIDE) {
                valid = 1;
                (void)kwrite32(slot, 0);
                break;
            }
        }
        if (valid)
            (void)kwrite64(ctx + GC_CTX_SUSPEND_OFF, 0);
    }
}

void gpu_compute_close(gpu_compute_t *q)
{
    if (!q) return;
    if (q->direct) {
        if (q->active) {
            if (direct_queue_destroy(q, 1) != 0) {
                /* Keep the ring/rptr/eop mappings alive: hardware may still
                   reference them. Leaking this queue is safer than unmapping
                   pages an active HQD can still fetch. */
                cr_log("GPU compute: direct queue close failed; leaving queue "
                       "buffers mapped until restart");
                return;
            }
        } else {
            direct_restore_mqd(q);
        }
    } else if (q->active) {
        (void)queue_destroy(q);
    }
    session_detach(q);
    if (q->region && q->region != MAP_FAILED)
        munmap(q->region, q->region_len);
    if (q->shm_fd >= 0)
        close(q->shm_fd);
    free(q->mqd_buf);
    free(q->mqd_saved);
    free(q);
}

void gpu_compute_set_verbose(gpu_compute_t *q, int on)
{
    if (q) q->verbose = on;
}

int gpu_compute_ready(const gpu_compute_t *q)
{
    return q && q->active && q->ring != NULL;
}

const char *gpu_compute_last_error(const gpu_compute_t *q)
{
    if (!q || !q->last_error[0]) return "no error";
    return q->last_error;
}

int gpu_compute_submit(gpu_compute_t *q, const uint32_t *pm4, size_t dwords)
{
    if (!q || !q->active || !q->ring || !pm4 || dwords == 0 || dwords >= RING_DWORDS) {
        if (q) qerr(q, "GPU compute: invalid submit state/request");
        return -1;
    }

    if ((size_t)q->wptr + dwords >= RING_DWORDS) {
        if (queue_reset_ring(q) != 0)
            return -1;
    }

    if ((size_t)q->wptr + dwords >= RING_DWORDS) {
        qerr(q, "GPU compute: ring full after reset (wptr=%u dwords=%zu)",
             q->wptr, dwords);
        return -1;
    }

    uint32_t start = q->wptr;
    memcpy((void *)(q->ring + start), pm4, dwords * sizeof(uint32_t));
    flush_range(q->ring + start, dwords * sizeof(uint32_t));

    uint32_t next_wptr = start + (uint32_t)dwords;
    if (q->direct) {
        uint64_t db = (uint64_t)next_wptr;
        __sync_synchronize();
        if (kernel_copyin(&db,
                          (intptr_t)(q->doorbell_base + q->db_offset),
                          sizeof db) != 0) {
            qerr(q, "GPU compute: direct doorbell write failed at 0x%llx",
                 (unsigned long long)(q->doorbell_base + q->db_offset));
            return -1;
        }
        q->wptr = next_wptr;
        q->last_start = start;
        q->last_dwords = (uint32_t)dwords;
        qlog(q, "GPU compute: direct doorbell ok ring[%u..%u) wptr=%u",
             start, next_wptr, q->wptr);
        return 0;
    }
    struct gc_queue_doorbell_arg db;
    if (q->q_magic == 1) {
        db.dword0 = GC_MAGIC1; db.dword1 = GC_MAGIC2; db.dword2 = GC_MAGIC3;
    } else if (q->q_magic == 2) {
        db.dword0 = GC_MAGIC2_0; db.dword1 = GC_MAGIC2_1; db.dword2 = GC_MAGIC2_2;
    } else {
        db.dword0 = q->q_me; db.dword1 = q->q_pipe; db.dword2 = q->q_idx;
    }
    db.wptr = next_wptr;

    struct ctx_gate gate = ctx_gate_enter(q);
    errno = 0;
    int rc = ioctl(q->fd, GC_IOCTL_QUEUE_DOORBELL, &db);
    int ierr = errno;
    ctx_gate_leave(q, gate);
    if (!gate.active) release_gfx_owner(q);
    if (rc != 0) {
        qerr(q, "GPU compute: doorbell ioctl failed: ring[%u..%u) rc=%d errno=%d (%s)",
             start, next_wptr, rc, ierr, strerror(ierr));
        return -1;
    }

    q->wptr = next_wptr;
    q->last_start = start;
    q->last_dwords = (uint32_t)dwords;
    qlog(q, "GPU compute: doorbell ok ring[%u..%u) wptr=%u",
         start, next_wptr, q->wptr);
    return 0;
}

void gpu_compute_dump(const gpu_compute_t *q)
{
    if (!q) return;
    uint32_t rptr = q->rptr ? *q->rptr : 0;
    uint32_t q_active = 0xffffffffu;
    if (q->qobj)
        (void)kread32(q->qobj + 0x80, &q_active);
    cr_log("GPU compute diag: active=%d wptr=%u last=[%u..%u) rptr_report=0x%x "
           "qobj=0x%llx q_active=%u err=%s",
           q->active, q->wptr, q->last_start, q->last_start + q->last_dwords,
           rptr, (unsigned long long)q->qobj, q_active, gpu_compute_last_error(q));

    uint32_t start = q->last_start, count = q->last_dwords;
    if (q->ring && count && start + count <= RING_DWORDS) {
        char line[384];
        size_t off = 0;
        off += (size_t)snprintf(line + off, sizeof line - off, "GPU compute ring[%u]:", start);
        for (uint32_t i = 0; i < count && i < 16 && off + 10 < sizeof line; i++)
            off += (size_t)snprintf(line + off, sizeof line - off, " %08x",
                                    q->ring[start + i]);
        cr_log("%s", line);
    }
}
