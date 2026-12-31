#include "xolist.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <ps5/kernel.h>

#include "mem_backend.h"

#define SELF_ORBIS_MAGIC    0x1D3D154F
#define SELF_PROSPERO_MAGIC 0xEEF51454

struct cr_self_header {
    uint32_t magic;
    uint8_t  version, mode, endian, attributes;
    uint32_t key_type;
    uint16_t header_size, metadata_size;
    uint64_t file_size;
    uint16_t segment_count, flags;
    uint8_t  pad[4];
} __attribute__((packed));

struct cr_self_segment_header {
    uint64_t flags;
    uint64_t offset;
    uint64_t compressed_size;
    uint64_t uncompressed_size;
} __attribute__((packed));

static uint64_t list_va(void)
{
    return (uint64_t)KERNEL_ADDRESS_DATA_BASE + CR_XOLIST_OFF;
}

int cr_xolist_count(void)
{
    /* CR_XOLIST_OFF is a 14.42 kernel offset: never dereference it on other
       firmware families (e.g. 10.01). */
    if (!cr_fw_is_1442()) return -1;
    uint64_t l = list_va();
    uint32_t n = 0;
    uint64_t id = 0;
    if (kernel_copyout(l, &n, 4) || n == 0 || n > CR_XOLIST_MAX) return -1;
    for (uint32_t i = 0; i < n; i++) {
        if (kernel_copyout(l + 8 + (uint64_t)i * 8, &id, 8) || (id >> 60) != 4 || !id)
            return -1;
    }
    if (n < CR_XOLIST_MAX) {
        if (kernel_copyout(l + 8 + (uint64_t)n * 8, &id, 8) || id) return -1;
    }
    return (int)n;
}

int cr_xolist_ids(uint64_t *ids, int max)
{
    int n = cr_xolist_count();
    if (n < 0) return -1;
    int out = n < max ? n : max;
    uint64_t l = list_va();
    for (int i = 0; i < out; i++)
        if (kernel_copyout(l + 8 + (uint64_t)i * 8, &ids[i], 8)) return -1;
    return out;
}

int cr_xolist_find(uint64_t id, int *slot)
{
    int n = cr_xolist_count();
    if (n < 0) return -1;
    uint64_t l = list_va();
    for (int i = 0; i < n; i++) {
        uint64_t v = 0;
        if (kernel_copyout(l + 8 + (uint64_t)i * 8, &v, 8)) return -1;
        if (v == id) {
            if (slot) *slot = i;
            return 1;
        }
    }
    return 0;
}


int cr_game_authid(pid_t pid, uint64_t *id, char *err, size_t err_cap)
{
    if (err && err_cap) err[0] = '\0';
    uint64_t a = kernel_get_ucred_authid(pid);
    if ((a >> 60) != 4 || !a) {
        if (err && err_cap)
            snprintf(err, err_cap, "ucred authid 0x%llx is not a program id",
                     (unsigned long long)a);
        return -1;
    }
    *id = a;
    return 0;
}

int cr_self_program_id(const char *path, uint64_t *id, char *err, size_t err_cap)
{
    if (err && err_cap) err[0] = '\0';
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        if (err && err_cap) snprintf(err, err_cap, "cannot open %s: errno %d", path, errno);
        return -1;
    }
    struct cr_self_header h;
    Elf64_Ehdr e;
    off_t at = sizeof h;
    if (pread(fd, &h, sizeof h, 0) != (ssize_t)sizeof h ||
        (h.magic != SELF_PROSPERO_MAGIC && h.magic != SELF_ORBIS_MAGIC) ||
        h.segment_count == 0 || h.segment_count > 64) {
        if (err && err_cap) snprintf(err, err_cap, "%s is not a SELF", path);
        close(fd);
        return -1;
    }
    at += (off_t)h.segment_count * (off_t)sizeof(struct cr_self_segment_header);
    if (pread(fd, &e, sizeof e, at) != (ssize_t)sizeof e ||
        memcmp(e.e_ident, ELFMAG, 4) != 0 || e.e_phnum == 0 || e.e_phnum > 64) {
        if (err && err_cap) snprintf(err, err_cap, "%s: bad ELF headers in SELF", path);
        close(fd);
        return -1;
    }
    at += (off_t)sizeof e + (off_t)e.e_phnum * (off_t)sizeof(Elf64_Phdr);
    at = (at + 15) & ~(off_t)15;
    uint64_t v = 0;
    if (pread(fd, &v, sizeof v, at) != (ssize_t)sizeof v || (v >> 60) != 4 || !v) {
        if (err && err_cap) snprintf(err, err_cap, "%s: program id not found or invalid", path);
        close(fd);
        return -1;
    }
    close(fd);
    *id = v;
    return 0;
}
