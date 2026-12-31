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

#ifndef GPU_COMPUTE_H
#define GPU_COMPUTE_H

#include <stddef.h>
#include <stdint.h>

/* Direct compute queue (ring + doorbell) backend for FW 14.42.
   It picks a direct (me, pipe, queue) HQD slot that is not active in any GC
   client context, writes PM4 directly into a GPU-visible 16 KiB PQ ring and
   rings the queue through the privileged doorbell ioctl while temporarily
   hiding our context's suspend slot so the kernel does not wait on the
   running game's persistent gfx owner. */

typedef struct gpu_compute gpu_compute_t;

/* Optional GPU-VA check supplied by gpu_dma: returns 0 when va is a readable
   and writable GPU mapping in our VMID. */
typedef int (*gpu_compute_check_va_fn)(void *user, uint64_t va, const char *what);

gpu_compute_t *gpu_compute_open(int gc_fd, int verbose,
                                gpu_compute_check_va_fn check_va, void *check_ud);
void gpu_compute_close(gpu_compute_t *q);
void gpu_compute_set_verbose(gpu_compute_t *q, int on);

/* Read GC GRBM_STATUS via the kernel's mapped register aperture. Returns 0
   and fills *status on success, -1 when the aperture cannot be read. Bit 31
   is GUI_ACTIVE; opening /dev/gc while it is set triggers the kernel's GC
   primary-ring reset sequence, so callers pause the game until it clears. */
int  gpu_compute_grbm_status(uint32_t *status);
int  gpu_compute_ready(const gpu_compute_t *q);

/* Submit one contiguous batch of PM4 dwords. The caller must have observed
   completion of the previous submission before calling again. Batches are
   placed at the next ring position; when the ring is about to fill, the
   queue is destroyed and recreated to reset its read/write pointers. */
int  gpu_compute_submit(gpu_compute_t *q, const uint32_t *pm4, size_t dwords);
const char *gpu_compute_last_error(const gpu_compute_t *q);
/* Log queue pointer/state and the last submitted ring dwords after a timeout. */
void gpu_compute_dump(const gpu_compute_t *q);

#endif /* GPU_COMPUTE_H */
