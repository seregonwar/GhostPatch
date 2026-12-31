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
   Two implementations share the same ring/PM4 submission code:
   - direct MMIO (preferred): programs a free hidden HQD slot through the
     kernel's GC MMIO mapping and MQD/doorbell globals; no /dev/gc open and no
     GC client/gfx-owner state is touched, so a running game is not reset.
   - legacy /dev/gc ioctl path (fallback): creates a GC client context and
     queues through GC_IOCTL_QUEUE_CREATE / DOORBELL, temporarily hiding our
     context's suspend slot so the kernel does not wait on the game's gfx
     owner. */

typedef struct gpu_compute gpu_compute_t;

/* Optional GPU-VA check supplied by gpu_dma: returns 0 when va is a readable
   and writable GPU mapping in our VMID. */
typedef int (*gpu_compute_check_va_fn)(void *user, uint64_t va, const char *what);

gpu_compute_t *gpu_compute_open(int gc_fd, int verbose,
                                gpu_compute_check_va_fn check_va, void *check_ud);
/* Direct MMIO queue: no /dev/gc open, programs a hidden HQD slot using vmid
   and the driver's MQD/doorbell globals. Returns NULL when the direct path is
   unavailable on this firmware/state. */
gpu_compute_t *gpu_compute_open_direct(int verbose, uint32_t vmid,
                                       gpu_compute_check_va_fn check_va,
                                       void *check_ud);
void gpu_compute_close(gpu_compute_t *q);
void gpu_compute_set_verbose(gpu_compute_t *q, int on);

/* Read GC GRBM_STATUS via the kernel's mapped register aperture. Returns 0
   and fills *status on success, -1 when the aperture cannot be read. Bit 31
   is GUI_ACTIVE; opening the legacy /dev/gc path while it is set triggers
   the kernel's GC primary-ring reset sequence, so legacy callers pause the
   game until it clears. The direct MMIO HQD path does not need /dev/gc. */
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
