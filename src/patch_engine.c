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

#include "patch_engine.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SCAN_CHUNK 0x8000u

static void elog(gp_log_fn log, void *ctx, const char *fmt, ...)
{
    if (!log) return;
    char b[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    log(ctx, b);
}

static int in_module(uint64_t base, uint64_t size, uint64_t va, uint64_t len)
{
    if (va < base || len > size) return 0;
    uint64_t off = va - base;
    return off <= size - len;
}

/* Locate the first match of a pattern in [base, base+size). Blocks that cannot
   be read are retried page by page, so an unmapped page in the module does not
   hide a match elsewhere. */
static int scan_pattern(const gp_mem_ops_t *ops, uint64_t base, uint64_t size,
                        const uint8_t *pat, const uint8_t *wild, int pat_len,
                        uint64_t *out, char *err, size_t err_cap)
{
    uint8_t *buf = (uint8_t *)malloc(SCAN_CHUNK + GP_PATTERN_MAX);
    if (!buf) {
        snprintf(err, err_cap, "out of memory");
        return -1;
    }
    int rc = -1;
    uint64_t pos = 0;
    while (pos < size) {
        uint64_t block = size - pos < SCAN_CHUNK ? size - pos : SCAN_CHUNK;
        uint64_t want = block + (uint64_t)pat_len - 1;
        if (want > size - pos) want = size - pos;
        if (ops->read(ops->ctx, base + pos, buf, (size_t)want) == 0) {
            long at = gp_find(buf, (size_t)want, pat, wild, pat_len);
            if (at >= 0) {
                *out = base + pos + (uint64_t)at;
                rc = 0;
                break;
            }
        } else {
            for (uint64_t sub = 0; sub < block; sub += 0x1000) {
                uint64_t w = block - sub < 0x1000 ? block - sub : 0x1000;
                uint64_t rem = size - (pos + sub);
                w += (uint64_t)pat_len - 1;
                if (w > rem) w = rem;
                if (ops->read(ops->ctx, base + pos + sub, buf, (size_t)w) != 0) continue;
                long at = gp_find(buf, (size_t)w, pat, wild, pat_len);
                if (at >= 0) {
                    *out = base + pos + sub + (uint64_t)at;
                    rc = 0;
                    break;
                }
            }
            if (rc == 0) break;
        }
        if (block >= size - pos) break;
        pos += block;
    }
    free(buf);
    if (rc) snprintf(err, err_cap, "pattern not found");
    return rc;
}

static int write_add(gp_plan_t *plan, int line, int kind, uint64_t site_va,
                     uint64_t va, const uint8_t *bytes, int len,
                     char *err, size_t err_cap)
{
    if (len <= 0 || len > (int)sizeof(plan->writes[0].bytes)) {
        snprintf(err, err_cap, "line %d: value too long", line);
        return -1;
    }
    if (!in_module(plan->base, plan->size, va, (uint64_t)len)) {
        snprintf(err, err_cap, "line %d: target 0x%llx outside module", line,
                 (unsigned long long)va);
        return -1;
    }
    for (int i = 0; i < plan->count; i++) {
        gp_write_t *o = &plan->writes[i];
        int overlap = va < o->va + (uint64_t)o->len && o->va < va + (uint64_t)len;
        if (!overlap) continue;
        if (va == o->va && len == o->len && !memcmp(bytes, o->bytes, (size_t)len))
            return 0; /* identical repeated write */
        snprintf(err, err_cap, "line %d overlaps line %d (0x%llx / 0x%llx)", line, o->line,
                 (unsigned long long)va, (unsigned long long)o->va);
        return -1;
    }
    if (plan->count == plan->cap) {
        int cap = plan->cap ? plan->cap * 2 : 16;
        gp_write_t *p = (gp_write_t *)realloc(plan->writes, (size_t)cap * sizeof *p);
        if (!p) {
            snprintf(err, err_cap, "out of memory");
            return -1;
        }
        plan->writes = p;
        plan->cap = cap;
    }
    gp_write_t *w = &plan->writes[plan->count++];
    memset(w, 0, sizeof *w);
    w->line = line;
    w->kind = kind;
    w->site_va = site_va;
    w->va = va;
    w->len = len;
    memcpy(w->bytes, bytes, (size_t)len);
    return 0;
}

static int check_pages(const gp_mem_ops_t *ops, int allow_code,
                       int line, uint64_t va, int len, int *xo_hits,
                       char *err, size_t err_cap)
{
    (void)allow_code;
    if (!ops->page_xo) return 0;
    uint64_t end = va + (uint64_t)len;
    int xo = 0;
    for (uint64_t p = va & ~0xfffull; p < end; p += 0x1000) {
        int x = 0;
        if (ops->page_xo(ops->ctx, p, &x) != 0) {
            snprintf(err, err_cap, "line %d: cannot read memory protection at 0x%llx", line,
                     (unsigned long long)p);
            return -1;
        }
        if (x) xo = 1;
    }
    if (xo) {
        (*xo_hits)++;
        if (!allow_code) {
            snprintf(err, err_cap,
                     "line %d: target 0x%llx is execute-only (set allow_code=1 to write code)",
                     line, (unsigned long long)va);
            return -1;
        }
    }
    return 0;
}

int gp_plan_build(const gp_mem_ops_t *ops, uint64_t base, uint64_t size,
                  const gp_meta_t *meta, const gp_line_t *lines, int line_count,
                  int allow_code, gp_log_fn log, void *log_ctx,
                  gp_plan_t *plan, char *err, size_t err_cap)
{
    (void)meta;
    memset(plan, 0, sizeof *plan);
    plan->base = base;
    plan->size = size;
    if (err && err_cap) err[0] = '\0';
    if (!ops || !ops->read || !ops->write || !lines || line_count <= 0) {
        snprintf(err, err_cap, "invalid patch plan arguments");
        return -1;
    }
    for (int li = 0; li < line_count; li++) {
        const gp_line_t *l = &lines[li];
        int line = li + 1;
        if (l->kind == GP_WRITE) {
            uint64_t va = base + l->offset;
            if (check_pages(ops, allow_code, line, va, l->value_len, &plan->xo_writes,
                            err, err_cap) != 0) goto fail;
            if (write_add(plan, line, l->kind, va, va, l->value, l->value_len, err, err_cap) != 0)
                goto fail;
            elog(log, log_ctx, "line %d: write %d bytes at 0x%llx", line, l->value_len,
                 (unsigned long long)va);
        } else if (l->kind == GP_MASK) {
            uint64_t match = 0;
            char serr[128];
            if (scan_pattern(ops, base, size, l->pat, l->wild, l->pat_len, &match, serr,
                             sizeof serr) != 0) {
                snprintf(err, err_cap, "line %d: %s", line, serr);
                goto fail;
            }
            int64_t t = (int64_t)match + l->match_offset;
            if (t < 0 || !in_module(base, size, (uint64_t)t, (uint64_t)l->value_len)) {
                snprintf(err, err_cap, "line %d: match 0x%llx + offset %lld outside module",
                         line, (unsigned long long)match, (long long)l->match_offset);
                goto fail;
            }
            uint64_t va = (uint64_t)t;
            if (check_pages(ops, allow_code, line, va, l->value_len, &plan->xo_writes,
                            err, err_cap) != 0) goto fail;
            if (write_add(plan, line, l->kind, match, va, l->value, l->value_len, err, err_cap) != 0)
                goto fail;
            elog(log, log_ctx, "line %d: mask matched 0x%llx, write %d bytes at 0x%llx", line,
                 (unsigned long long)match, l->value_len, (unsigned long long)va);
        } else if (l->kind == GP_JUMP32) {
            uint64_t match = 0, cave = 0;
            char serr[128];
            if (scan_pattern(ops, base, size, l->pat, l->wild, l->pat_len, &match, serr,
                             sizeof serr) != 0) {
                snprintf(err, err_cap, "line %d: hook %s", line, serr);
                goto fail;
            }
            int64_t h = (int64_t)match + l->match_offset;
            if (h < 0 || !in_module(base, size, (uint64_t)h, (uint64_t)l->jump_size)) {
                snprintf(err, err_cap, "line %d: hook outside module", line);
                goto fail;
            }
            uint64_t site = (uint64_t)h;
            if (scan_pattern(ops, base, size, l->tpat, l->twild, l->tpat_len, &cave, serr,
                             sizeof serr) != 0) {
                snprintf(err, err_cap, "line %d: cave %s", line, serr);
                goto fail;
            }
            uint8_t site_bytes[GP_PATTERN_MAX];
            uint8_t cave_bytes[GP_VALUE_MAX + 5];
            if (gp_jump32(site, cave, l->jump_size, l->value, l->value_len,
                          site_bytes, cave_bytes) != 0) {
                snprintf(err, err_cap, "line %d: jump32 out of range", line);
                goto fail;
            }
            int cave_len = l->value_len + 5;
            if (!in_module(base, size, cave, (uint64_t)cave_len)) {
                snprintf(err, err_cap, "line %d: cave outside module", line);
                goto fail;
            }
            /* cave first, hook last, so no thread can run a half detour */
            if (check_pages(ops, allow_code, line, cave, cave_len, &plan->xo_writes,
                            err, err_cap) != 0) goto fail;
            if (check_pages(ops, allow_code, line, site, l->jump_size, &plan->xo_writes,
                            err, err_cap) != 0) goto fail;
            if (write_add(plan, line, l->kind, site, cave, cave_bytes, cave_len, err, err_cap) != 0)
                goto fail;
            if (write_add(plan, line, l->kind, site, site, site_bytes, l->jump_size, err, err_cap) != 0)
                goto fail;
            elog(log, log_ctx, "line %d: jump32 hook 0x%llx -> cave 0x%llx", line,
                 (unsigned long long)site, (unsigned long long)cave);
        } else if (l->kind == GP_CALL) {
            uint64_t site = 0;
            if (l->by_pattern) {
                char serr[128];
                if (scan_pattern(ops, base, size, l->pat, l->wild, l->pat_len, &site, serr,
                                 sizeof serr) != 0) {
                    snprintf(err, err_cap, "line %d: call %s", line, serr);
                    goto fail;
                }
                int64_t s = (int64_t)site + l->match_offset;
                if (s < 0) {
                    snprintf(err, err_cap, "line %d: call site outside module", line);
                    goto fail;
                }
                site = (uint64_t)s;
            } else {
                site = base + l->offset;
            }
            if (!in_module(base, size, site, 5)) {
                snprintf(err, err_cap, "line %d: call site outside module", line);
                goto fail;
            }
            uint8_t op[5];
            if (ops->read(ops->ctx, site, op, sizeof op) != 0) {
                snprintf(err, err_cap, "line %d: cannot read call site 0x%llx", line,
                         (unsigned long long)site);
                goto fail;
            }
            if (op[0] != 0xE8 && op[0] != 0xE9) {
                snprintf(err, err_cap, "line %d: no call/jmp at 0x%llx (opcode %02x)", line,
                         (unsigned long long)site, op[0]);
                goto fail;
            }
            int32_t rel;
            memcpy(&rel, op + 1, 4);
            uint64_t target = (uint64_t)((int64_t)site + 5 + rel);
            if (check_pages(ops, allow_code, line, target, l->value_len,
                            &plan->xo_writes, err, err_cap) != 0) goto fail;
            if (write_add(plan, line, l->kind, site, target, l->value, l->value_len,
                          err, err_cap) != 0) goto fail;
            elog(log, log_ctx, "line %d: patchCall 0x%llx -> 0x%llx", line,
                 (unsigned long long)site, (unsigned long long)target);
        } else {
            snprintf(err, err_cap, "line %d: unsupported patch kind %d", line, l->kind);
            goto fail;
        }
    }
    if (plan->count == 0) {
        snprintf(err, err_cap, "nothing to apply");
        goto fail;
    }
    return 0;

fail:
    gp_plan_free(plan);
    return -1;
}

static int rollback(const gp_mem_ops_t *ops, gp_plan_t *plan, uint8_t **orig, int upto,
                    gp_log_fn log, void *log_ctx)
{
    int failed = 0;
    for (int i = upto; i >= 0; i--) {
        if (ops->write(ops->ctx, plan->writes[i].va, orig[i], (size_t)plan->writes[i].len) != 0) {
            failed++;
            elog(log, log_ctx, "rollback FAILED at 0x%llx", (unsigned long long)plan->writes[i].va);
        }
    }
    return failed;
}

int gp_plan_apply(const gp_mem_ops_t *ops, gp_plan_t *plan, int dry_run,
                  gp_log_fn log, void *log_ctx,
                  gp_result_t *res, char *err, size_t err_cap)
{
    if (err && err_cap) err[0] = '\0';
    if (res) memset(res, 0, sizeof *res);
    int n = plan->count;
    uint8_t **orig = (uint8_t **)calloc((size_t)n, sizeof *orig);
    if (!orig) {
        snprintf(err, err_cap, "out of memory");
        return -1;
    }
    for (int i = 0; i < n; i++) {
        orig[i] = (uint8_t *)malloc((size_t)plan->writes[i].len);
        if (!orig[i]) {
            snprintf(err, err_cap, "out of memory");
            goto fail;
        }
        if (ops->read(ops->ctx, plan->writes[i].va, orig[i], (size_t)plan->writes[i].len) != 0) {
            snprintf(err, err_cap, "cannot read target 0x%llx (%d bytes)",
                     (unsigned long long)plan->writes[i].va, plan->writes[i].len);
            goto fail;
        }
    }
    int bytes = 0;
    for (int i = 0; i < n; i++) bytes += plan->writes[i].len;
    if (dry_run) {
        for (int i = 0; i < n; i++)
            elog(log, log_ctx, "DRY would write %d bytes at 0x%llx", plan->writes[i].len,
                 (unsigned long long)plan->writes[i].va);
        if (res) {
            res->writes = n;
            res->xo_writes = plan->xo_writes;
            res->bytes = bytes;
            res->dry_run = 1;
        }
        for (int i = 0; i < n; i++) free(orig[i]);
        free(orig);
        return 0;
    }
    int applied = -1;
    for (int i = 0; i < n; i++) {
        if (ops->write(ops->ctx, plan->writes[i].va, plan->writes[i].bytes,
                       (size_t)plan->writes[i].len) != 0) {
            snprintf(err, err_cap, "write failed at 0x%llx", (unsigned long long)plan->writes[i].va);
            goto rollback_now;
        }
        applied = i;
    }
    uint8_t *chk = (uint8_t *)malloc(GP_VALUE_MAX + GP_PATTERN_MAX + 5);
    if (!chk) {
        snprintf(err, err_cap, "out of memory");
        goto rollback_now;
    }
    for (int i = 0; i < n; i++) {
        if (ops->read(ops->ctx, plan->writes[i].va, chk, (size_t)plan->writes[i].len) != 0 ||
            memcmp(chk, plan->writes[i].bytes, (size_t)plan->writes[i].len) != 0) {
            snprintf(err, err_cap, "read-back mismatch at 0x%llx",
                     (unsigned long long)plan->writes[i].va);
            free(chk);
            goto rollback_now;
        }
    }
    free(chk);
    elog(log, log_ctx, "applied %d writes (%d bytes, %d on execute-only pages)", n, bytes,
         plan->xo_writes);
    if (res) {
        res->writes = n;
        res->xo_writes = plan->xo_writes;
        res->bytes = bytes;
        res->dry_run = 0;
    }
    for (int i = 0; i < n; i++) free(orig[i]);
    free(orig);
    return 0;

rollback_now:;
    int rb_fail = rollback(ops, plan, orig, applied < 0 ? -1 : applied, log, log_ctx);
    if (rb_fail) {
        size_t len = strlen(err);
        snprintf(err + len, len < err_cap ? err_cap - len : 0,
                 " (rollback failed on %d writes - restart the console)", rb_fail);
    }
fail:
    for (int i = 0; i < n; i++) free(orig[i]);
    free(orig);
    return -1;
}

void gp_plan_free(gp_plan_t *plan)
{
    if (!plan) return;
    free(plan->writes);
    memset(plan, 0, sizeof *plan);
}
