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

#ifndef PATCH_ENGINE_H
#define PATCH_ENGINE_H

#include <stddef.h>
#include <stdint.h>

#include "game_patch.h"

/* Memory access used while planning and applying a patch. The console helper
   backs it with GPU DMA (so execute-only code can be read/written); the host
   tests back it with a plain byte buffer. */
typedef struct {
    void *ctx;
    /* 0 on success, -1 on failure. */
    int (*read)(void *ctx, uint64_t va, void *buf, size_t len);
    int (*write)(void *ctx, uint64_t va, const void *buf, size_t len);
    /* 0 on success and *is_xo set; -1 when the protection cannot be told. */
    int (*page_xo)(void *ctx, uint64_t va, int *is_xo);
} gp_mem_ops_t;

typedef void (*gp_log_fn)(void *ctx, const char *line);

typedef struct {
    int      line;
    int      kind;
    uint64_t site_va;      /* address the line resolved to (hook/call/address) */
    uint64_t va;           /* where these bytes are written */
    uint8_t  bytes[GP_VALUE_MAX + GP_PATTERN_MAX + 5];
    int      len;
} gp_write_t;

typedef struct {
    uint64_t    base;
    uint64_t    size;
    gp_write_t *writes;
    int         count;
    int         cap;
    int         xo_writes;
} gp_plan_t;

typedef struct {
    int  writes;
    int  xo_writes;
    int  bytes;
    int  dry_run;
} gp_result_t;

/* Resolve every line of one <Metadata> against a module, check bounds and
   conflicts, and optionally refuse execute-only targets (allow_code = 0).
   Reads the module for mask/call resolution. No writes are made here. */
int gp_plan_build(const gp_mem_ops_t *ops, uint64_t base, uint64_t size,
                  const gp_meta_t *meta, const gp_line_t *lines, int line_count,
                  int allow_code, gp_log_fn log, void *log_ctx,
                  gp_plan_t *plan, char *err, size_t err_cap);

/* Write the planned bytes (cave before hook for jump32), read each range first
   and verify after; roll back everything already written on failure. With
   dry_run set, only preflight reads are done. */
int gp_plan_apply(const gp_mem_ops_t *ops, gp_plan_t *plan, int dry_run,
                  gp_log_fn log, void *log_ctx,
                  gp_result_t *res, char *err, size_t err_cap);

void gp_plan_free(gp_plan_t *plan);

#endif /* PATCH_ENGINE_H */
