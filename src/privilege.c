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

/* PS5 self-jailbreak, adapted from seregonwar/MemDBG privilege.c (GPLv3,
   memdbg_privilege_jailbreak_self). Only the self-escalation path is kept:
   GhostPatch never attaches to or elevates another process. */

#include "privilege.h"

#include <stdint.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <ps5/kernel.h>

#include "cr_log.h"

#define CR_SYSTEM_AUTHID 0x4801000000000013ULL   /* shellcore authid */

int cr_unjail_self(void)
{
    pid_t pid = getpid();

    /* Capture every field we touch so a partial failure can be undone. */
    uint64_t b_authid = kernel_get_ucred_authid(pid);
    uint8_t  b_caps[16];
    if (kernel_get_ucred_caps(pid, b_caps) != 0) {
        cr_log("unjail: cannot read caps; skipping escalation");
        return -1;
    }
    uid_t b_uid   = kernel_get_ucred_uid(pid);
    uid_t b_ruid  = kernel_get_ucred_ruid(pid);
    uid_t b_svuid = kernel_get_ucred_svuid(pid);
    gid_t b_rgid  = kernel_get_ucred_rgid(pid);
    gid_t b_svgid = kernel_get_ucred_svgid(pid);
    intptr_t b_rootdir = kernel_get_proc_rootdir(pid);
    intptr_t b_jaildir = kernel_get_proc_jaildir(pid);

    intptr_t rootv = kernel_get_root_vnode();
    if (!rootv) {
        cr_log("unjail: root vnode unavailable; skipping escalation");
        return -1;
    }

    uint8_t caps[16];
    memset(caps, 0xff, sizeof caps);

    int fail = 0;
    fail += kernel_set_ucred_uid(pid, 0) != 0;
    fail += kernel_set_ucred_ruid(pid, 0) != 0;
    fail += kernel_set_ucred_svuid(pid, 0) != 0;
    fail += kernel_set_ucred_rgid(pid, 0) != 0;
    fail += kernel_set_ucred_svgid(pid, 0) != 0;
    fail += kernel_set_ucred_authid(pid, CR_SYSTEM_AUTHID) != 0;
    fail += kernel_set_ucred_caps(pid, caps) != 0;
    fail += kernel_set_proc_rootdir(pid, rootv) != 0;
    fail += kernel_set_proc_jaildir(pid, rootv) != 0;

    /* The jail also lives in the file-descriptor table's root/jail vnodes. */
    intptr_t fd = kernel_get_proc_filedesc(pid);
    intptr_t b_fd_rdir = 0, b_fd_jdir = 0;
    int fd_mod = 0;
    if (fd) {
        b_fd_rdir = (intptr_t)kernel_getlong(fd + KERNEL_OFFSET_FILEDESC_FD_RDIR);
        b_fd_jdir = (intptr_t)kernel_getlong(fd + KERNEL_OFFSET_FILEDESC_FD_JDIR);
        fd_mod = 1;
        fail += kernel_setlong(fd + KERNEL_OFFSET_FILEDESC_FD_RDIR, (uint64_t)rootv) != 0;
        fail += kernel_setlong(fd + KERNEL_OFFSET_FILEDESC_FD_JDIR, (uint64_t)rootv) != 0;
    } else {
        fail++;
    }

    if (fail) {
        kernel_set_ucred_authid(pid, b_authid);
        kernel_set_ucred_caps(pid, b_caps);
        kernel_set_ucred_uid(pid, b_uid);
        kernel_set_ucred_ruid(pid, b_ruid);
        kernel_set_ucred_svuid(pid, b_svuid);
        kernel_set_ucred_rgid(pid, b_rgid);
        kernel_set_ucred_svgid(pid, b_svgid);
        if (b_rootdir) kernel_set_proc_rootdir(pid, b_rootdir);
        if (b_jaildir) kernel_set_proc_jaildir(pid, b_jaildir);
        if (fd_mod && fd) {
            kernel_setlong(fd + KERNEL_OFFSET_FILEDESC_FD_RDIR, (uint64_t)b_fd_rdir);
            kernel_setlong(fd + KERNEL_OFFSET_FILEDESC_FD_JDIR, (uint64_t)b_fd_jdir);
        }
        cr_log("unjail: escalation incomplete (failures=%d), rolled back", fail);
        return -1;
    }

    cr_log("unjail: payload escaped sandbox (uid0, system authid, root=0x%lx)",
           (unsigned long)rootv);
    return 0;
}
