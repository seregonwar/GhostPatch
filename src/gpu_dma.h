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

#ifndef GPU_DMA_H
#define GPU_DMA_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

/* GPU DMA backend for firmware 14.42 (and the same 14.x layout).
   It maps a fresh GPU-visible shm page, rewrites that page's GPU PTE to
   point at the target physical frame, submits a PM4 DMA_DATA copy, waits
   for a PM4 marker, and restores the PTE. The preferred path programs a
   hidden compute HQD directly through the kernel's GC MMIO mapping and rings
   its doorbell without opening /dev/gc, so a running game is neither reset
   nor asked to release gfx ownership. If allow_devgc is non-zero and the
   direct path is unavailable, it falls back to the legacy /dev/gc path
   (GC compute ioctls, then GPU_GC_SUBMIT). Every transfer uses a
   never-before-used GPU leaf, so a stale GPU TLB entry cannot redirect a
   later transfer. The CPU never touches an execute-only page directly. */

typedef struct gpu_dma gpu_dma_t;

/* allow_devgc: permit the legacy /dev/gc open when the direct MMIO queue is
   unavailable. Callers must only pass non-zero when the GPU is idle (or no
   game is running); `gpu_dma_open(0)` never opens /dev/gc. */
gpu_dma_t *gpu_dma_open(int allow_devgc);
void gpu_dma_close(gpu_dma_t *g);
/* Unmap the alias mappings accumulated by transfers, keeping the GPU
   session open. Safe only between completed operations. */
void gpu_dma_reset(gpu_dma_t *g);
void gpu_dma_set_verbose(gpu_dma_t *g, int on);

int gpu_dma_read_va(gpu_dma_t *g, pid_t pid, uint64_t va, void *buf, size_t len);
int gpu_dma_write_va(gpu_dma_t *g, pid_t pid, uint64_t va, const void *buf, size_t len);
int gpu_dma_page_xo(gpu_dma_t *g, pid_t pid, uint64_t va, int *is_xo);

/* true when a transfer timed out or the PTE could not be restored: the helper
   should exit without freeing GPU memory or touching the GPU again. */
int gpu_dma_fatal(const gpu_dma_t *g);

#endif /* GPU_DMA_H */
