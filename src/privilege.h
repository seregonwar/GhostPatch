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

#ifndef CR_PRIVILEGE_H
#define CR_PRIVILEGE_H

/* Escalate this payload's own process: uid/gid 0, the system authority id,
   full capabilities, and escape the filesystem sandbox (process rootdir/jaildir
   and the file-descriptor table's root/jail vnodes). This is what lets the
   payload reach the running game's files under /mnt/sandbox/pfsmnt instead of
   only its own jail. Returns 0 on success, -1 on failure with the credential
   state rolled back to what it was.

   Adapted from the PS5 self-jailbreak in seregonwar/MemDBG
   (src/privilege/privilege.c, GPLv3). */
int cr_unjail_self(void);

#endif /* CR_PRIVILEGE_H */
