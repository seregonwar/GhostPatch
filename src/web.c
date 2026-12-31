#include "web.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <ps5/kernel.h>

#include "cr_log.h"
#include "game_patch.h"
#include "patch_engine.h"
#include "gpu_compute.h"
#include "gpu_dma.h"
#include "mem_backend.h"
#include "target.h"
#include "version.h"
#include "web_index.h"
#include "xolist.h"

#define PATCH_FILE_MAX (4u * 1024u * 1024u)
#define PATCH_MAX_ENTRIES 128
#define PATCH_MAX_FILES 32

static const char *const g_roots[] = {
    CR_PATCH_ROOT,
    CR_LEGACY_DATA_DIR "/patches",
    "/data/cheatrunner/patches",
    "/data/elf-arsenal/patches",
};
#define ROOT_COUNT ((int)(sizeof g_roots / sizeof g_roots[0]))

/* ---- JSON/string builder --------------------------------------------- */

typedef struct {
    char  *buf;
    size_t len, cap;
    int    oom;
} sb_t;

static void sb_init(sb_t *s)
{
    s->cap = 4096;
    s->len = 0;
    s->oom = 0;
    s->buf = (char *)malloc(s->cap);
    if (!s->buf) s->oom = 1;
    else s->buf[0] = '\0';
}

static void sb_free(sb_t *s)
{
    free(s->buf);
    s->buf = NULL;
    s->len = s->cap = 0;
}

static int sb_reserve(sb_t *s, size_t extra)
{
    if (s->oom) return -1;
    if (s->len + extra + 1 <= s->cap) return 0;
    size_t cap = s->cap;
    while (cap < s->len + extra + 1) cap *= 2;
    char *n = (char *)realloc(s->buf, cap);
    if (!n) { s->oom = 1; return -1; }
    s->buf = n;
    s->cap = cap;
    return 0;
}

static void sb_putm(sb_t *s, const char *p, size_t n)
{
    if (sb_reserve(s, n) != 0) return;
    memcpy(s->buf + s->len, p, n);
    s->len += n;
    s->buf[s->len] = '\0';
}

static void sb_puts(sb_t *s, const char *p)
{
    if (p) sb_putm(s, p, strlen(p));
}

static void sb_printf(sb_t *s, const char *fmt, ...)
{
    char tmp[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n > 0) sb_putm(s, tmp, (size_t)n < sizeof tmp ? (size_t)n : sizeof tmp - 1);
}

static void sb_json_str(sb_t *s, const char *p)
{
    sb_puts(s, "\"");
    for (const unsigned char *q = (const unsigned char *)(p ? p : ""); *q; q++) {
        switch (*q) {
        case '"': sb_puts(s, "\\\""); break;
        case '\\': sb_puts(s, "\\\\"); break;
        case '\n': sb_puts(s, "\\n"); break;
        case '\r': sb_puts(s, "\\r"); break;
        case '\t': sb_puts(s, "\\t"); break;
        default:
            if (*q < 0x20) sb_printf(s, "\\u%04x", *q);
            else sb_putm(s, (const char *)q, 1);
        }
    }
    sb_puts(s, "\"");
}

/* ---- small helpers --------------------------------------------------- */

static char *read_text_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long n = ftell(f);
    if (n <= 0 || (unsigned long)n > PATCH_FILE_MAX) { fclose(f); return NULL; }
    if (fseek(f, 0, SEEK_SET) != 0) { fclose(f); return NULL; }
    char *b = (char *)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    if (fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    b[n] = '\0';
    fclose(f);
    if (len_out) *len_out = (size_t)n;
    return b;
}

static int ends_with_ci(const char *s, const char *suf)
{
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && strcasecmp(s + a - b, suf) == 0;
}

static int allowed_xml_path(const char *path)
{
    if (!path || !*path || strstr(path, "..") || strlen(path) >= 500) return 0;
    if (!ends_with_ci(path, ".xml")) return 0;
    for (int i = 0; i < ROOT_COUNT; i++) {
        size_t n = strlen(g_roots[i]);
        if (!strncmp(path, g_roots[i], n) && path[n] == '/') return 1;
    }
    return 0;
}

static int url_decode(const char *src, char *out, size_t cap)
{
    size_t o = 0;
    if (!cap) return -1;
    for (const char *p = src; *p && o + 1 < cap; p++) {
        if (*p == '+') out[o++] = ' ';
        else if (*p == '%' && isxdigit((unsigned char)p[1]) && isxdigit((unsigned char)p[2])) {
            int h = isdigit((unsigned char)p[1]) ? p[1] - '0' : (tolower((unsigned char)p[1]) - 'a' + 10);
            int l = isdigit((unsigned char)p[2]) ? p[2] - '0' : (tolower((unsigned char)p[2]) - 'a' + 10);
            out[o++] = (char)(h << 4 | l);
            p += 2;
        } else {
            out[o++] = *p;
        }
    }
    out[o] = '\0';
    return 0;
}

static int param_get(const char *query, const char *key, char *out, size_t cap)
{
    if (out && cap) out[0] = '\0';
    if (!query) return 0;
    size_t klen = strlen(key);
    const char *p = query;
    while (*p) {
        const char *amp = strchr(p, '&');
        size_t len = amp ? (size_t)(amp - p) : strlen(p);
        if (len > klen && !strncmp(p, key, klen) && p[klen] == '=') {
            char raw[1024];
            size_t vlen = len - klen - 1;
            if (vlen >= sizeof raw) vlen = sizeof raw - 1;
            memcpy(raw, p + klen + 1, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, cap);
            return 1;
        }
        if (!amp) break;
        p = amp + 1;
    }
    return 0;
}

static int parse_int_param(const char *query, const char *key, int def)
{
    char v[32];
    if (!param_get(query, key, v, sizeof v) || !v[0]) return def;
    return atoi(v);
}

static uint64_t parse_hex_param(const char *query, const char *key, int *ok)
{
    char v[64];
    *ok = 0;
    if (!param_get(query, key, v, sizeof v) || !v[0]) return 0;
    char *end = NULL;
    uint64_t x = strtoull(v, &end, 0);
    if (end == v) return 0;
    *ok = 1;
    return x;
}

static void clflush_range(const void *p, size_t n)
{
    const volatile uint8_t *b = (const volatile uint8_t *)p;
    for (size_t i = 0; i < n; i += 64)
        __asm__ volatile("clflush (%0)" ::"r"(b + i) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

/* ---- on-demand GPU state ---------------------------------------------
   Open the GPU DMA session for one request, then close it when idle so the
   payload never holds a queue or /dev/gc context while a game runs. The
   14.42 primary path programs a hidden HQD directly through MMIO; the
   /dev/gc path is only a legacy fallback. */

static gpu_dma_t *g_gpu;
static int g_gpu_fatal;
static pthread_mutex_t g_gpu_mtx = PTHREAD_MUTEX_INITIALIZER;

/* Legacy /dev/gc fallback only: opening /dev/gc while
   GRBM_STATUS.GUI_ACTIVE is set makes the 14.42 driver run its
   primary-ring/microcode reset sequence, which destroys the running game's
   graphics state. Stop the game briefly until the GPU drains (GUI_ACTIVE
   clears), perform the open, then resume the game. If the GPU does not
   drain, refuse the open rather than resetting the game. The primary path
   (direct MMIO HQD setup) never opens /dev/gc and does not call this. */
static int gpu_pause_game_for_open(pid_t pid)
{
    uint32_t st = 0;
    int have_st = gpu_compute_grbm_status(&st) == 0;
    cr_log("GPU open: game pid %d, pausing (%s0x%08x) to open /dev/gc safely",
           (int)pid, have_st ? "GRBM_STATUS " : "GRBM_STATUS unavailable ",
           have_st ? st : 0u);
    if (kill(pid, SIGSTOP) != 0) {
        cr_log("GPU open: SIGSTOP pid %d failed: errno %d (%s); aborting open",
               (int)pid, errno, strerror(errno));
        return -1;
    }
    int idle = 0;
    for (int i = 0; i < 250; i++) {
        if (gpu_compute_grbm_status(&st) == 0 && (st & 0x80000000u) == 0) {
            idle = 1;
            break;
        }
        usleep(2000);
    }
    if (!idle) {
        cr_log("GPU open: GRBM_STATUS 0x%08x did not go idle after pausing pid %d; "
               "aborting open to avoid GPU reset", st, (int)pid);
        (void)kill(pid, SIGCONT);
        return -1;
    }
    cr_log("GPU open: GRBM_STATUS 0x%08x idle, opening /dev/gc", st);
    return 0;
}

/* Caller holds g_gpu_mtx. */
static int gpu_ready_locked(void)
{
    if (g_gpu_fatal) return -1;
    if (g_gpu) return 0;

    cr_target_t t;
    char terr[160] = "";
    int have_game = cr_target_resolve(&t, terr, sizeof terr) == 0;

    /* Preferred 14.42 path: program a hidden compute HQD directly through
       the GC MMIO/MQD globals. This never opens /dev/gc, so the driver's
       primary-ring reset cannot run and the game keeps GPU ownership. */
    if (cr_fw_is_1442()) {
        g_gpu = gpu_dma_open(0);
        if (g_gpu) {
            cr_log("GPU open: direct MMIO compute queue ready");
            return 0;
        }
        cr_log("GPU open: direct MMIO compute queue unavailable%s",
               have_game ? " while a game is running" : "");
    }

    /* Legacy /dev/gc fallback. Only here do we need the game paused until
       GRBM_STATUS.GUI_ACTIVE clears before opening the device. */
    pid_t pause_pid = 0;
    if (have_game) {
        if (gpu_pause_game_for_open(t.pid) != 0)
            return -1;
        pause_pid = t.pid;
    } else {
        uint32_t st = 0;
        if (gpu_compute_grbm_status(&st) != 0 || (st & 0x80000000u) != 0) {
            cr_log("GPU open: legacy /dev/gc refused with GPU active "
                   "(GRBM_STATUS 0x%08x)", st);
            return -1;
        }
    }

    /* Make gc_open pick its non-reset proc-gen 1 branch (driver helper
       sub_A01FC0 checks this authid class) while opening /dev/gc. */
    uint64_t saved_authid = kernel_get_ucred_authid(getpid());
    int auth_switched = 0;
    if (saved_authid &&
        kernel_set_ucred_authid(getpid(), 0x4800000000000021ULL) == 0)
        auth_switched = 1;
    else
        cr_log("GPU open: temporary GC authid switch unavailable");

    g_gpu = gpu_dma_open(1);

    if (auth_switched &&
        kernel_set_ucred_authid(getpid(), saved_authid) != 0)
        cr_log("GPU open: failed to restore authid 0x%llx",
               (unsigned long long)saved_authid);
    if (pause_pid > 0) {
        if (kill(pause_pid, SIGCONT) != 0)
            cr_log("GPU open: SIGCONT pid %d failed: errno %d (%s)",
                   (int)pause_pid, errno, strerror(errno));
    }
    if (!g_gpu) {
        cr_log("GPU open failed");
        return -1;
    }
    return 0;
}

static void gpu_finish_locked(void)
{
    if (!g_gpu) return;
    if (gpu_dma_fatal(g_gpu)) {
        g_gpu_fatal = 1;
        cr_log("GPU DMA is in a fatal state: restart the PS5 before more GPU work");
        return;
    }
    /* Close the GPU session when idle: destroy any compute queue, release the
       legacy gfx owner if it was ever taken, unmap shm, and drop /dev/gc so
       the payload cannot block a game that starts later. */
    gpu_dma_close(g_gpu);
    g_gpu = NULL;
}

enum {
    CR_BACKEND_AUTO = 0,
    CR_BACKEND_GPU = 1,
    CR_BACKEND_DMAP = 2,
    CR_BACKEND_MDBG = 3,
};

static int backend_from_name(const char *s)
{
    if (!s || !s[0] || !strcasecmp(s, "auto")) return CR_BACKEND_AUTO;
    if (!strcasecmp(s, "gpu")) return CR_BACKEND_GPU;
    if (!strcasecmp(s, "dmap") || !strcasecmp(s, "cpu")) return CR_BACKEND_DMAP;
    if (!strcasecmp(s, "mdbg")) return CR_BACKEND_MDBG;
    return -1;
}

typedef struct {
    gpu_dma_t *gpu;
    pid_t      pid;
    int        use_dmap;
} memctx_t;

static int mread(void *ctx, uint64_t va, void *buf, size_t len)
{
    memctx_t *m = (memctx_t *)ctx;
    if (m->use_dmap) {
        /* On 10.01 (the only firmware where DMAP may touch XO pages) try
           Sony's debug read first, with the DMAP alias as fallback. On
           14.42 DMAP only serves non-XO pages; NPTXO-protected text is
           refused by dmap_page_safe(). */
        if (cr_dmap_xo_capable() &&
            cr_mdbg_read(m->pid, va, buf, len) == 0)
            return 0;
        return cr_dmap_read(m->pid, va, buf, len);
    }
    return gpu_dma_read_va(m->gpu, m->pid, va, buf, len);
}
static int mwrite(void *ctx, uint64_t va, const void *buf, size_t len)
{
    memctx_t *m = (memctx_t *)ctx;
    if (m->use_dmap) return cr_dmap_write(m->pid, va, buf, len);
    return gpu_dma_write_va(m->gpu, m->pid, va, buf, len);
}
static int mxo(void *ctx, uint64_t va, int *is_xo)
{
    memctx_t *m = (memctx_t *)ctx;
    return cr_page_xo(m->pid, va, is_xo);
}

/* ---- patch scanning / applying -------------------------------------- */

typedef struct {
    char paths[PATCH_MAX_FILES][512];
    int  count;
} filelist_t;

static void scan_xml_dir(const char *dir, int depth, filelist_t *list)
{
    if (depth > 3 || list->count >= PATCH_MAX_FILES) return;
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && list->count < PATCH_MAX_FILES) {
        if (e->d_name[0] == '.') continue;
        char p[512];
        if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p) continue;
        struct stat st;
        if (stat(p, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            scan_xml_dir(p, depth + 1, list);
        } else if (S_ISREG(st.st_mode) && ends_with_ci(e->d_name, ".xml")) {
            int dup = 0;
            for (int i = 0; i < list->count; i++)
                if (!strcmp(list->paths[i], p)) { dup = 1; break; }
            if (!dup) snprintf(list->paths[list->count++], 512, "%s", p);
        }
    }
    closedir(d);
}

static void target_json(sb_t *sb, const cr_target_t *t)
{
    sb_puts(sb, "{\"running\":true,\"pid\":");
    sb_printf(sb, "%d", (int)t->pid);
    sb_puts(sb, ",\"titleId\":"); sb_json_str(sb, t->title);
    sb_puts(sb, ",\"version\":"); sb_json_str(sb, t->version);
    sb_puts(sb, ",\"exe\":"); sb_json_str(sb, t->exe_path);
    sb_printf(sb, ",\"base\":\"0x%llx\",\"size\":\"0x%llx\"}",
              (unsigned long long)t->base, (unsigned long long)t->size);
}

static void handle_status(const char *query, sb_t *sb, int *status)
{
    (void)query;
    *status = 200;
    cr_target_t t;
    char err[160] = "";
    int running = cr_target_resolve(&t, err, sizeof err) == 0;
    sb_puts(sb, "{\"ok\":true,\"version\":");
    sb_json_str(sb, CR_VERSION);
    sb_printf(sb, ",\"firmware\":\"0x%08x\"", kernel_get_fw_version());
    int gpu_supported = cr_fw_is_1442();
    sb_puts(sb, ",\"gpu\":");
    if (!gpu_supported) sb_puts(sb, "\"unsupported\"");
    else if (g_gpu_fatal) sb_puts(sb, "\"fatal\"");
    else if (g_gpu) sb_puts(sb, "\"ready\"");
    else sb_puts(sb, "\"idle\"");
    sb_puts(sb, ",\"gpuFatal\":");
    sb_puts(sb, g_gpu_fatal ? "true" : "false");
    sb_printf(sb, ",\"gpuSupported\":%s,\"dmap\":%s,\"dmapXo\":%s",
              gpu_supported ? "true" : "false",
              cr_dmap_available() ? "true" : "false",
              cr_dmap_xo_capable() ? "true" : "false");
    sb_puts(sb, ",\"game\":");
    if (running) target_json(sb, &t);
    else {
        sb_puts(sb, "{\"running\":false,\"error\":");
        sb_json_str(sb, err);
        sb_puts(sb, "}");
    }
    sb_puts(sb, "}");
}

static void handle_patches(const char *query, sb_t *sb, int *status)
{
    (void)query;
    *status = 200;
    cr_target_t t;
    char err[160] = "";
    if (cr_target_resolve(&t, err, sizeof err) != 0) {
        sb_puts(sb, "{\"ok\":false,\"error\":");
        sb_json_str(sb, err);
        sb_puts(sb, "}");
        return;
    }
    filelist_t *files = (filelist_t *)calloc(1, sizeof *files);
    if (!files) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    for (int r = 0; r < ROOT_COUNT; r++) scan_xml_dir(g_roots[r], 0, files);

    sb_puts(sb, "{\"ok\":true,\"target\":");
    target_json(sb, &t);
    sb_puts(sb, ",\"patchDirs\":[");
    for (int r = 0; r < ROOT_COUNT; r++) {
        if (r) sb_puts(sb, ",");
        sb_json_str(sb, g_roots[r]);
    }
    sb_puts(sb, "],\"patches\":[");
    int emitted = 0;
    for (int f = 0; f < files->count && emitted < PATCH_MAX_ENTRIES; f++) {
        char *xml = read_text_file(files->paths[f], NULL);
        if (!xml) continue;
        gp_strip_comments(xml);
        if (!strstr(xml, "<TitleID") || !gp_title_ok(xml, t.title)) {
            free(xml);
            continue;
        }
        int nmeta = gp_count(xml);
        for (int i = 0; i < nmeta && emitted < PATCH_MAX_ENTRIES; i++) {
            gp_meta_t m;
            if (gp_meta(xml, i, &m) != 0) continue;
            gp_line_t *lines = NULL;
            char lerr[160] = "";
            int nl = gp_lines(xml, i, &lines, lerr, sizeof lerr);
            int version_ok = gp_version_ok(m.app_ver, t.version[0] ? t.version : NULL, NULL);
            int elf_ok = gp_elf_ok(m.app_elf, t.exe_path);
            int is_mod = gp_elf_is_module(m.app_elf);
            if (emitted) sb_puts(sb, ",");
            emitted++;
            sb_puts(sb, "{\"file\":");
            sb_json_str(sb, files->paths[f]);
            sb_printf(sb, ",\"index\":%d,\"name\":", i);
            sb_json_str(sb, m.name[0] ? m.name : m.title);
            sb_puts(sb, ",\"title\":"); sb_json_str(sb, m.title);
            sb_puts(sb, ",\"author\":"); sb_json_str(sb, m.author);
            sb_puts(sb, ",\"note\":"); sb_json_str(sb, m.note);
            sb_puts(sb, ",\"appVer\":"); sb_json_str(sb, m.app_ver);
            sb_puts(sb, ",\"appElf\":"); sb_json_str(sb, m.app_elf);
            sb_printf(sb, ",\"hasImageBase\":%s,\"imageBase\":\"0x%llx\"",
                      m.has_imagebase ? "true" : "false",
                      (unsigned long long)m.imagebase);
            sb_printf(sb, ",\"lines\":%d,\"valid\":%s,\"error\":",
                      nl > 0 ? nl : 0, nl > 0 ? "true" : "false");
            sb_json_str(sb, nl > 0 ? "" : lerr);
            sb_printf(sb, ",\"versionMatch\":%s,\"elfMatch\":%s,\"module\":%s,\"compatible\":%s}",
                      version_ok ? "true" : "false", elf_ok ? "true" : "false",
                      is_mod ? "true" : "false",
                      (nl > 0 && version_ok && elf_ok && !is_mod) ? "true" : "false");
            free(lines);
        }
        free(xml);
    }
    sb_puts(sb, "]}");
    free(files);
}

static void engine_log(void *ctx, const char *line)
{
    (void)ctx;
    cr_log("patch: %s", line);
}

static int apply_one(const char *file, int meta_index, int dry_run, int allow_code,
                     int req_backend, int verbose, gp_result_t *res, char *msg, size_t msg_cap,
                     const char **used_backend)
{
    if (used_backend) *used_backend = "?";
    if (msg && msg_cap) msg[0] = '\0';
    if (!allowed_xml_path(file)) {
        snprintf(msg, msg_cap, "patch file not in an allowed patch folder");
        return -1;
    }
    cr_target_t t;
    char terr[160] = "";
    if (cr_target_resolve(&t, terr, sizeof terr) != 0) {
        snprintf(msg, msg_cap, "%s", terr);
        return -1;
    }
    char *xml = read_text_file(file, NULL);
    if (!xml) {
        snprintf(msg, msg_cap, "cannot read patch file");
        return -1;
    }
    gp_strip_comments(xml);
    if (!gp_title_ok(xml, t.title)) {
        snprintf(msg, msg_cap, "patch is not for title %s", t.title);
        free(xml);
        return -1;
    }
    int nmeta = gp_count(xml);
    if (meta_index < 0 || meta_index >= nmeta) {
        snprintf(msg, msg_cap, "metadata index %d out of range (%d entries)", meta_index, nmeta);
        free(xml);
        return -1;
    }
    gp_meta_t meta;
    if (gp_meta(xml, meta_index, &meta) != 0) {
        snprintf(msg, msg_cap, "cannot read metadata %d", meta_index);
        free(xml);
        return -1;
    }
    if (gp_elf_is_module(meta.app_elf)) {
        snprintf(msg, msg_cap, "%s is a module; only the main executable is supported", meta.app_elf);
        free(xml);
        return -1;
    }
    if (!gp_version_ok(meta.app_ver, t.version[0] ? t.version : NULL, NULL)) {
        snprintf(msg, msg_cap, "AppVer %s does not match game %s",
                 meta.app_ver[0] ? meta.app_ver : "?", t.version[0] ? t.version : "?");
        free(xml);
        return -1;
    }
    if (!gp_elf_ok(meta.app_elf, t.exe_path)) {
        snprintf(msg, msg_cap, "AppElf %s does not match %s",
                 meta.app_elf[0] ? meta.app_elf : "?", t.exe_path);
        free(xml);
        return -1;
    }
    char lerr[256] = "";
    gp_line_t *lines = NULL;
    int nlines = gp_lines(xml, meta_index, &lines, lerr, sizeof lerr);
    if (nlines <= 0) {
        snprintf(msg, msg_cap, "patch parse failed: %s", lerr);
        free(xml);
        return -1;
    }
    cr_log("apply %s [%d] \"%s\" title=%s ver=%s dry_run=%d allow_code=%d backend=%s",
           file, meta_index, meta.name, t.title, t.version[0] ? t.version : "?",
           dry_run, allow_code,
           req_backend == CR_BACKEND_GPU ? "gpu" : req_backend == CR_BACKEND_DMAP ? "dmap" : "auto");

    int gpu_supported = cr_fw_is_1442();
    if (req_backend == CR_BACKEND_GPU && !gpu_supported) {
        snprintf(msg, msg_cap,
                 "GPU DMA backend is only available on firmware 14.42 (this console is 0x%08x); use backend=dmap",
                 kernel_get_fw_version());
        free(lines);
        free(xml);
        return -1;
    }
    pthread_mutex_lock(&g_gpu_mtx);
    int rc = -1;
    int use_dmap = 0, use_gpu = 0;
    if (req_backend == CR_BACKEND_DMAP) {
        use_dmap = 1;
    } else if (req_backend == CR_BACKEND_AUTO && !gpu_supported) {
        /* The GPU DMA backend is 14.42-only: on other firmwares the direct
           map is the only backend. */
        use_dmap = 1;
    } else if (req_backend == CR_BACKEND_AUTO) {
        /* Prefer DMAP: a running game owns the GPU graphics pipe, so a GPU
           submit blocks and fails (errno 35). Explicit backend=gpu still
           forces the GPU path; GPU remains the fallback when DMAP is absent. */
        if (cr_dmap_available()) use_dmap = 1;
        else if (gpu_ready_locked() == 0) use_gpu = 1;
    } else if (gpu_ready_locked() == 0) {
        use_gpu = 1;
    }
    if (req_backend == CR_BACKEND_GPU && !use_gpu) {
        snprintf(msg, msg_cap, "GPU DMA unavailable%s", g_gpu_fatal ? " (fatal; restart PS5)" : "");
    } else if (use_dmap && !cr_dmap_available()) {
        snprintf(msg, msg_cap, "DMAP base unavailable");
    } else if (!use_gpu && !use_dmap) {
        snprintf(msg, msg_cap, "no memory backend available");
    } else {
        memctx_t mc = { use_gpu ? g_gpu : NULL, t.pid, use_dmap };
        gp_mem_ops_t ops = { &mc, mread, mwrite, mxo };
        gp_plan_t plan;
        char perr[256] = "";
        if (use_gpu) gpu_dma_set_verbose(g_gpu, verbose);
        if (gp_plan_build(&ops, t.base, t.size, &meta, lines, nlines, allow_code,
                          engine_log, NULL, &plan, perr, sizeof perr) != 0) {
            cr_log("plan failed: %s", perr);
            snprintf(msg, msg_cap, "plan failed: %s", perr);
        } else if (use_dmap && plan.xo_writes && !cr_dmap_xo_capable()) {
            /* 14.42 (and any firmware without the verified DMAP XO alias):
               refuse execute-only targets up front, exactly as before. */
            snprintf(msg, msg_cap,
                     "DMAP cannot touch execute-only pages (%d writes); %s",
                     plan.xo_writes,
                     gpu_supported
                         ? "use GPU backend explicitly or apply only non-XO data patches"
                         : "the GPU backend is unavailable on this firmware, so only non-XO data patches can be applied");
            gp_plan_free(&plan);
        } else {
            if (used_backend) *used_backend = use_dmap ? "dmap" : "gpu";
            char aerr[256] = "";
            if (gp_plan_apply(&ops, &plan, dry_run, engine_log, NULL, res, aerr, sizeof aerr) == 0) {
                rc = 0;
                cr_log("%s [%s]: %d writes, %d bytes, %d XO",
                       dry_run ? "dry-run OK" : "apply OK", use_dmap ? "dmap" : "gpu",
                       res->writes, res->bytes, res->xo_writes);
                snprintf(msg, msg_cap, "%s [%s]: %d writes, %d bytes, %d on XO pages",
                         dry_run ? "Dry-run OK" : "Applied", use_dmap ? "dmap" : "gpu",
                         res->writes, res->bytes, res->xo_writes);
            } else {
                cr_log("apply failed: %s", aerr);
                snprintf(msg, msg_cap, "apply failed: %s", aerr);
            }
            gp_plan_free(&plan);
        }
        if (use_gpu) {
            gpu_dma_set_verbose(g_gpu, 0);
            gpu_finish_locked();
        }
    }
    pthread_mutex_unlock(&g_gpu_mtx);
    free(lines);
    free(xml);
    return rc;
}

static void handle_apply(const char *query, sb_t *sb, int *status)
{
    *status = 200;
    char file[512] = "";
    if (!param_get(query, "file", file, sizeof file)) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"missing file\"}");
        return;
    }
    int meta = parse_int_param(query, "meta", -1);
    if (meta < 0) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"missing meta index\"}");
        return;
    }
    int dry_run = parse_int_param(query, "dry_run", 0) != 0;
    int allow_code = parse_int_param(query, "allow_code", 0) != 0;
    int verbose = parse_int_param(query, "verbose", 0) != 0;
    char bname[16] = "";
    param_get(query, "backend", bname, sizeof bname);
    int backend = backend_from_name(bname);
    if (backend < 0) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"backend must be auto, gpu or dmap\"}");
        return;
    }
    if (backend == CR_BACKEND_MDBG) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"backend=mdbg is read-only; use auto, gpu or dmap for writes\"}");
        return;
    }
    cr_log("web: apply request file=%s meta=%d dry_run=%d allow_code=%d backend=%s verbose=%d",
           file, meta, dry_run, allow_code, bname[0] ? bname : "auto", verbose);
    gp_result_t res;
    memset(&res, 0, sizeof res);
    char msg[512] = "";
    const char *used = "?";
    int rc = apply_one(file, meta, dry_run, allow_code, backend, verbose, &res, msg, sizeof msg, &used);
    sb_puts(sb, "{\"ok\":");
    sb_puts(sb, rc == 0 ? "true" : "false");
    sb_puts(sb, ",\"message\":"); sb_json_str(sb, msg);
    sb_puts(sb, ",\"backend\":"); sb_json_str(sb, used);
    sb_puts(sb, ",\"result\":{");
    sb_printf(sb, "\"writes\":%d,\"bytes\":%d,\"xoWrites\":%d,\"dryRun\":%s}",
              res.writes, res.bytes, res.xo_writes, res.dry_run ? "true" : "false");
    char *tail = (char *)malloc(8192);
    if (tail) {
        cr_log_tail(tail, 8192);
        sb_puts(sb, ",\"log\":"); sb_json_str(sb, tail);
        free(tail);
    }
    sb_puts(sb, "}");
}

static void log_diff(const char *what, const uint8_t *want, const uint8_t *got, size_t len)
{
    size_t i = 0;
    while (i < len && want[i] == got[i]) i++;
    char wh[3 * 16 + 1], gh[3 * 16 + 1];
    size_t n = len < 16 ? len : 16, p = 0, q = 0;
    for (size_t k = 0; k < n; k++) {
        p += (size_t)snprintf(wh + p, sizeof wh - p, "%02x", want[k]);
        q += (size_t)snprintf(gh + q, sizeof gh - q, "%02x", got[k]);
    }
    cr_log("%s: first diff at +0x%zx (want 0x%02x got 0x%02x) want16=%s got16=%s",
           what, i, i < len ? want[i] : 0, i < len ? got[i] : 0, wh, gh);
}

extern unsigned long KERNEL_ADDRESS_DMAP_BASE;

/* DMAP self-test used on firmwares where the 14.42 GPU backend is disabled.
   It exercises the same primitives patches rely on: process page-table walk
   (cr_page_xo/walk_pte), DMAP alias lookup and kernel_copyin/kernel_copyout
   on a buffer owned by the payload. */
static int run_dmap_selftest(char *msg, size_t msg_cap)
{
    const size_t len = 0x4000;
    uint8_t *buf = (uint8_t *)mmap(NULL, 0x10000, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (buf == MAP_FAILED) {
        snprintf(msg, msg_cap, "mmap failed errno %d", errno);
        cr_log("selftest: %s", msg);
        return -1;
    }
    uint8_t *got = (uint8_t *)malloc(len);
    uint8_t *want = (uint8_t *)malloc(len);
    int fails = 0;
    if (!cr_dmap_available()) {
        snprintf(msg, msg_cap, "DMAP base unavailable");
        cr_log("selftest: %s", msg);
        fails = 1;
    } else if (!got || !want) {
        snprintf(msg, msg_cap, "out of memory");
        cr_log("selftest: %s", msg);
        fails = 1;
    }
    if (!fails) {
        uint64_t gpte = 0, gpa = 0, gdpte = 0;
        int gx = -1;
        if (cr_pte_probe(getpid(), (uint64_t)(uintptr_t)buf, &gpte, &gpa, &gdpte) == 0) {
            gx = (int)((gpte >> 58) & 1);
            cr_log("selftest: own buffer pa=0x%llx pte=0x%llx dpte=0x%llx xo=%d dmapxo=%d",
                   (unsigned long long)gpa, (unsigned long long)gpte,
                   (unsigned long long)gdpte, gx, (int)((gdpte >> 58) & 1));
        } else {
            cr_log("selftest: pte probe failed on own buffer 0x%llx",
                   (unsigned long long)(uintptr_t)buf);
        }
        uint64_t cpte = 0, cpa = 0, cdpte = 0;
        if (cr_pte_probe(getpid(), (uint64_t)(uintptr_t)&run_dmap_selftest,
                         &cpte, &cpa, &cdpte) == 0)
            cr_log("selftest: own code pa=0x%llx pte=0x%llx dpte=0x%llx xo=%d dmapxo=%d",
                   (unsigned long long)cpa, (unsigned long long)cpte,
                   (unsigned long long)cdpte, (int)((cpte >> 58) & 1),
                   (int)((cdpte >> 58) & 1));
    }
    if (!fails) {
        for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)(i * 131u + 17u);
        memcpy(want, buf, len);
        cr_log("selftest: dmap read 0x%zx bytes at 0x%llx (pid %d)", len,
               (unsigned long long)(uintptr_t)buf, (int)getpid());
        if (cr_dmap_read(getpid(), (uint64_t)(uintptr_t)buf, got, len) != 0) {
            snprintf(msg, msg_cap, "DMAP read failed");
            cr_log("selftest: DMAP read failed");
            fails = 1;
        } else if (memcmp(got, want, len) != 0) {
            log_diff("selftest dmap read", want, got, len);
            snprintf(msg, msg_cap, "DMAP read mismatch");
            fails = 1;
        }
    }
    if (!fails) {
        for (size_t i = 0; i < len; i++) want[i] = (uint8_t)(i * 37u + 5u);
        if (cr_dmap_write(getpid(), (uint64_t)(uintptr_t)buf, want, len) != 0) {
            snprintf(msg, msg_cap, "DMAP write failed");
            cr_log("selftest: DMAP write failed");
            fails = 1;
        } else if (memcmp(buf, want, len) != 0) {
            snprintf(msg, msg_cap, "DMAP write not visible to CPU");
            cr_log("selftest: DMAP write landed in another frame? CPU buffer differs");
            fails = 1;
        } else {
            memset(got, 0, len);
            if (cr_dmap_read(getpid(), (uint64_t)(uintptr_t)buf, got, len) != 0 ||
                memcmp(got, want, len) != 0) {
                snprintf(msg, msg_cap, "DMAP readback failed after write");
                cr_log("selftest: DMAP readback failed after write");
                fails = 1;
            }
        }
    }
    if (!fails)
        snprintf(msg, msg_cap, "DMAP selftest OK (walk_pte + DMAP alias read/write)");
    cr_log("selftest: %s", msg);
    free(got);
    free(want);
    munmap(buf, 0x10000);
    return fails ? -1 : 0;
}

static void handle_xoprobe(const char *query, sb_t *sb, int *status)
{
    *status = 200;
    int have = 0;
    uint64_t va = parse_hex_param(query, "va", &have);
    pid_t pid = 0;
    if (strstr(query, "self=1")) {
        if (!have) va = (uint64_t)(uintptr_t)&run_dmap_selftest;
        pid = getpid();
    } else {
        cr_target_t t;
        char terr[160] = "";
        if (cr_target_resolve(&t, terr, sizeof terr) != 0) {
            sb_puts(sb, "{\"ok\":false,\"error\":"); sb_json_str(sb, terr); sb_puts(sb, "}");
            return;
        }
        if (!have) va = t.base;
        pid = t.pid;
    }
    uint64_t pte = 0, pa = 0, dpte = 0;
    int rc = cr_pte_probe(pid, va, &pte, &pa, &dpte);
    cr_log("xoprobe: pid=%d va=0x%llx walk=%d pte=0x%llx pa=0x%llx dpte=0x%llx",
           (int)pid, (unsigned long long)va, rc, (unsigned long long)pte,
           (unsigned long long)pa, (unsigned long long)dpte);
    sb_printf(sb, "{\"ok\":%s,\"pid\":%d,\"va\":\"0x%llx\",\"walk\":%d,"
                  "\"pte\":\"0x%llx\",\"pa\":\"0x%llx\",\"dpte\":\"0x%llx\","
                  "\"proc_xo\":%d,\"dmap_xo\":%d}",
              rc == 0 ? "true" : "false", (int)pid, (unsigned long long)va, rc,
              (unsigned long long)pte, (unsigned long long)pa,
              (unsigned long long)dpte,
              (int)((pte >> 58) & 1), (int)((dpte >> 58) & 1));
}

static void handle_selftest(const char *query, sb_t *sb, int *status)
{
    *status = 200;
    char bname[16] = "";
    param_get(query, "backend", bname, sizeof bname);
    int gpu_requested = !strcasecmp(bname, "gpu");
    cr_target_t t;
    char terr[160] = "";
    int game_running = cr_target_resolve(&t, terr, sizeof terr) == 0;
    if (game_running)
        cr_log("selftest: start (game pid=%d title=%s ver=%s base=0x%llx)",
               (int)t.pid, t.title, t.version[0] ? t.version : "?",
               (unsigned long long)t.base);
    else
        cr_log("selftest: start (no game running: %s)", terr);
    if (gpu_requested && !cr_fw_is_1442()) {
        sb_puts(sb, "{\"ok\":false,\"message\":\"GPU DMA selftest is only available on firmware 14.42\"}");
        return;
    }
    /* The default memory selftest uses DMAP when available, on 14.42 too.
       This verifies the exact primitives used by patches without opening
       /dev/gc or touching the game. The GPU selftest is opt-in with
       backend=gpu (or used when DMAP is unavailable on 14.42). */
    if (!gpu_requested && cr_dmap_available()) {
        char smsg[256] = "";
        int failed = run_dmap_selftest(smsg, sizeof smsg) != 0;
        sb_puts(sb, "{\"ok\":");
        sb_puts(sb, failed ? "false" : "true");
        sb_puts(sb, ",\"message\":"); sb_json_str(sb, smsg);
        sb_puts(sb, "}");
        return;
    }
    if (!cr_fw_is_1442()) {
        char smsg[256] = "";
        int failed = run_dmap_selftest(smsg, sizeof smsg) != 0;
        sb_puts(sb, "{\"ok\":");
        sb_puts(sb, failed ? "false" : "true");
        sb_puts(sb, ",\"message\":"); sb_json_str(sb, smsg);
        sb_puts(sb, "}");
        return;
    }
    const size_t len = 0x4000;
    uint8_t *buf = (uint8_t *)mmap(NULL, 0x10000, PROT_READ | PROT_WRITE,
                                   MAP_PRIVATE | MAP_ANON, -1, 0);
    if (buf == MAP_FAILED) {
        cr_log("selftest: mmap failed errno %d", errno);
        sb_puts(sb, "{\"ok\":false,\"message\":\"mmap failed\"}");
        return;
    }
    uint8_t *got = (uint8_t *)malloc(0x10000);
    uint8_t *w = (uint8_t *)malloc(0x10000);
    int fails = 0;
    char msg[256] = "";
    pthread_mutex_lock(&g_gpu_mtx);
    if (gpu_ready_locked() != 0) {
        snprintf(msg, sizeof msg, "GPU DMA unavailable%s", g_gpu_fatal ? " (fatal)" : "");
        cr_log("selftest: %s", msg);
        fails = 1;
    } else if (!got || !w) {
        snprintf(msg, sizeof msg, "out of memory");
        cr_log("selftest: %s", msg);
        fails = 1;
        gpu_finish_locked();
    } else {
        gpu_dma_set_verbose(g_gpu, 1);
        cr_log("selftest: GPU verbose on, buffer va=0x%llx len=0x%zx",
               (unsigned long long)(uintptr_t)buf, len);
        for (size_t i = 0; i < len; i++) buf[i] = (uint8_t)(i * 37u + 11u);
        for (int round = 0; round < 3 && !fails; round++) {
            size_t off = (size_t)(round * 0x2000);
            uint64_t va = (uint64_t)(uintptr_t)(buf + off);
            clflush_range(buf + off, len);
            cr_log("selftest: round %d GPU read start va=0x%llx len=0x%zx", round,
                   (unsigned long long)va, len);
            int rr = gpu_dma_read_va(g_gpu, getpid(), va, got, len);
            if (rr != 0) {
                snprintf(msg, sizeof msg, "round %d: GPU read returned error %d", round, rr);
                cr_log("selftest: %s", msg);
                fails = 1;
                break;
            }
            if (memcmp(got, buf + off, len) != 0) {
                snprintf(msg, sizeof msg, "round %d: GPU read mismatch", round);
                cr_log("selftest: %s", msg);
                log_diff("selftest read", buf + off, got, len);
                fails = 1;
                break;
            }
            cr_log("selftest: round %d GPU read OK", round);
            for (size_t i = 0; i < len; i++) w[i] = (uint8_t)(buf[off + i] ^ 0xA5u ^ (uint8_t)round);
            cr_log("selftest: round %d GPU write start va=0x%llx", round,
                   (unsigned long long)va);
            rr = gpu_dma_write_va(g_gpu, getpid(), va, w, len);
            if (rr != 0) {
                snprintf(msg, sizeof msg, "round %d: GPU write returned error %d", round, rr);
                cr_log("selftest: %s", msg);
                fails = 1;
                break;
            }
            memset(got, 0, len);
            rr = gpu_dma_read_va(g_gpu, getpid(), va, got, len);
            if (rr != 0) {
                snprintf(msg, sizeof msg, "round %d: GPU readback returned error %d", round, rr);
                cr_log("selftest: %s", msg);
                fails = 1;
                break;
            }
            if (memcmp(got, w, len) != 0) {
                snprintf(msg, sizeof msg, "round %d: GPU write/readback mismatch", round);
                cr_log("selftest: %s", msg);
                log_diff("selftest readback", w, got, len);
                fails = 1;
                break;
            }
            clflush_range(buf + off, len);
            if (memcmp(buf + off, w, len) != 0) {
                snprintf(msg, sizeof msg, "round %d: CPU view differs after GPU write", round);
                cr_log("selftest: %s", msg);
                log_diff("selftest cpu view", w, buf + off, len);
                fails = 1;
                break;
            }
            cr_log("selftest: round %d write/readback/CPU view OK", round);
        }
        gpu_dma_set_verbose(g_gpu, 0);
        if (!fails) {
            snprintf(msg, sizeof msg, "GPU DMA read/write through alias PTE works");
            cr_log("selftest: all 3 rounds OK");
        }
        gpu_finish_locked();
    }
    pthread_mutex_unlock(&g_gpu_mtx);
    free(got);
    free(w);
    munmap(buf, 0x10000);
    sb_puts(sb, "{\"ok\":");
    sb_puts(sb, fails ? "false" : "true");
    sb_puts(sb, ",\"message\":"); sb_json_str(sb, msg);
    sb_puts(sb, "}");
}

static void handle_kprobe(const char *query, sb_t *sb, int *status)
{
    (void)query;
    *status = 200;
    uint64_t db = (uint64_t)(uintptr_t)KERNEL_ADDRESS_DATA_BASE;
    uint64_t tb = (uint64_t)(uintptr_t)KERNEL_ADDRESS_TEXT_BASE;
    uint64_t dmap = (uint64_t)KERNEL_ADDRESS_DMAP_BASE;
    uint64_t off = 0xffffffff809301e1ull - 0xffffffff80ef0000ull;
    uint64_t addr = db + off;
    uint64_t pa = 0, pte = 0;
    int wr = (int)cr_kernel_phys(addr, &pa, &pte);
    uint8_t kb[6] = {0}, dbuf[6] = {0};
    int rk = kernel_copyout((intptr_t)addr, kb, 6);
    int rd = -1;
    if (wr == 0) rd = kernel_copyout((intptr_t)(dmap + pa), dbuf, 6);
    char ks[32] = "", ds[32] = "";
    for (int i = 0; i < 6; i++) {
        snprintf(ks + i * 2, 3, "%02x", kb[i]);
        snprintf(ds + i * 2, 3, "%02x", dbuf[i]);
    }
    cr_log("kprobe: text=0x%llx data=0x%llx dmap=0x%llx addr=0x%llx "
           "walk=%d pte=0x%llx pa=0x%llx rk=%d rd=%d k=%s d=%s",
           (unsigned long long)tb, (unsigned long long)db,
           (unsigned long long)dmap, (unsigned long long)addr,
           wr, (unsigned long long)pte, (unsigned long long)pa,
           rk, rd, ks, ds);
    sb_puts(sb, "{\"ok\":true,\"walk\":");
    sb_printf(sb, "%d,\"pte\":\"0x%llx\",\"pa\":\"0x%llx\",\"rk\":%d,\"rd\":%d,\"k\":\"%s\",\"d\":\"%s\"}",
              wr, (unsigned long long)pte, (unsigned long long)pa, rk, rd, ks, ds);
}

static void handle_read(const char *query, sb_t *sb, int *status)
{
    *status = 200;
    int ok = 0;
    uint64_t va = parse_hex_param(query, "va", &ok);
    int len = parse_int_param(query, "len", 64);
    if (!ok || len <= 0 || len > 65536) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"need va=0x... and len=1..65536\"}");
        return;
    }
    cr_target_t t;
    char err[160] = "";
    if (cr_target_resolve(&t, err, sizeof err) != 0) {
        sb_puts(sb, "{\"ok\":false,\"error\":"); sb_json_str(sb, err); sb_puts(sb, "}");
        return;
    }
    int expect_pid = parse_int_param(query, "pid", 0);
    if (expect_pid != 0 && (int)t.pid != expect_pid) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"target pid changed\"}");
        return;
    }
    int verbose = parse_int_param(query, "verbose", 0) != 0;
    char bname[16] = "";
    param_get(query, "backend", bname, sizeof bname);
    int backend = backend_from_name(bname);
    if (backend < 0) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"backend must be auto, gpu, dmap or mdbg\"}");
        return;
    }
    if (backend == CR_BACKEND_GPU && !cr_fw_is_1442()) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"GPU DMA backend is only available on firmware 14.42; use backend=dmap or backend=mdbg\"}");
        return;
    }
    cr_log("web: read request va=0x%llx len=%d backend=%s", (unsigned long long)va, len,
           bname[0] ? bname : "auto");
    uint8_t *b = (uint8_t *)malloc((size_t)len);
    int rc = -1;
    const char *used = "?";
    if (b) {
        if (backend == CR_BACKEND_DMAP) {
            used = "dmap";
            rc = cr_dmap_available() ? cr_dmap_read(t.pid, va, b, (size_t)len) : -1;
        } else if (backend == CR_BACKEND_MDBG) {
            used = "mdbg";
            rc = cr_mdbg_read(t.pid, va, b, (size_t)len);
        } else if (backend == CR_BACKEND_AUTO) {
            /* On 10.01 try Sony's mdbg debug read first (it can read
               execute-only text), then DMAP. On 14.42 use DMAP directly for
               normal pages; NPTXO-protected text is safely refused by
               dmap_page_safe() and GPU remains opt-in. Never open /dev/gc
               from Auto unless the direct map is unavailable. */
            if (!cr_fw_is_1442()) {
                used = "mdbg";
                rc = cr_mdbg_read(t.pid, va, b, (size_t)len);
            }
            if (rc != 0 && cr_dmap_available()) {
                used = "dmap";
                rc = cr_dmap_read(t.pid, va, b, (size_t)len);
            }
            if (rc != 0 && !cr_dmap_available() && cr_fw_is_1442()) {
                used = "gpu";
                pthread_mutex_lock(&g_gpu_mtx);
                if (gpu_ready_locked() == 0) {
                    if (verbose) gpu_dma_set_verbose(g_gpu, 1);
                    rc = gpu_dma_read_va(g_gpu, t.pid, va, b, (size_t)len);
                    gpu_finish_locked();
                }
                pthread_mutex_unlock(&g_gpu_mtx);
            }
        } else {
            used = "gpu";
            pthread_mutex_lock(&g_gpu_mtx);
            if (gpu_ready_locked() == 0) {
                if (verbose) gpu_dma_set_verbose(g_gpu, 1);
                rc = gpu_dma_read_va(g_gpu, t.pid, va, b, (size_t)len);
                gpu_finish_locked();
            }
            pthread_mutex_unlock(&g_gpu_mtx);
        }
    }
    if (rc != 0) {
        sb_printf(sb, "{\"ok\":false,\"error\":\"memory read failed (backend=%s)\"}", used);
    } else {
        sb_puts(sb, "{\"ok\":true,\"va\":\"0x");
        sb_printf(sb, "%llx\",\"backend\":\"%s\",\"hex\":\"", (unsigned long long)va, used);
        for (int i = 0; i < len; i++) sb_printf(sb, "%02x", b[i]);
        sb_puts(sb, "\"}");
    }
    free(b);
}

static void handle_write(const char *query, sb_t *sb, int *status)
{
    *status = 200;
    int ok = 0;
    uint64_t va = parse_hex_param(query, "va", &ok);
    char hs[4096];
    if (!ok || !param_get(query, "hex", hs, sizeof hs)) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"need va=0x... and hex=...\"}");
        return;
    }
    int allow_code = parse_int_param(query, "allow_code", 0) != 0;
    uint8_t data[2048];
    int n = 0;
    for (const char *p = hs; p[0] && p[1] && n < (int)sizeof data; ) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!p[0] || !p[1]) break;
        int h = isxdigit((unsigned char)p[0]) ? (isdigit((unsigned char)p[0]) ? p[0] - '0' : tolower((unsigned char)p[0]) - 'a' + 10) : -1;
        int l = isxdigit((unsigned char)p[1]) ? (isdigit((unsigned char)p[1]) ? p[1] - '0' : tolower((unsigned char)p[1]) - 'a' + 10) : -1;
        if (h < 0 || l < 0) { n = -1; break; }
        data[n++] = (uint8_t)(h << 4 | l);
        p += 2;
    }
    if (n <= 0) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"bad hex\"}");
        return;
    }
    cr_target_t t;
    char err[160] = "";
    if (cr_target_resolve(&t, err, sizeof err) != 0) {
        sb_puts(sb, "{\"ok\":false,\"error\":"); sb_json_str(sb, err); sb_puts(sb, "}");
        return;
    }
    cr_log("web: write request va=0x%llx len=%d allow_code=%d", (unsigned long long)va, n,
           allow_code);
    char bname[16] = "";
    param_get(query, "backend", bname, sizeof bname);
    int backend = backend_from_name(bname);
    if (backend < 0) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"backend must be auto, gpu or dmap (mdbg is read-only)\"}");
        return;
    }
    if (backend == CR_BACKEND_MDBG) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"backend=mdbg is read-only; use auto, gpu or dmap for writes\"}");
        return;
    }
    int gpu_supported = cr_fw_is_1442();
    if (backend == CR_BACKEND_GPU && !gpu_supported) {
        char emsg[192];
        snprintf(emsg, sizeof emsg,
                 "GPU DMA backend is only available on firmware 14.42 (this console is 0x%08x); use backend=dmap",
                 kernel_get_fw_version());
        sb_puts(sb, "{\"ok\":false,\"error\":"); sb_json_str(sb, emsg); sb_puts(sb, "}");
        return;
    }
    pthread_mutex_lock(&g_gpu_mtx);
    int rc = -1;
    int use_dmap = 0, use_gpu = 0;
    if (backend == CR_BACKEND_DMAP) {
        use_dmap = 1;
    } else if (backend == CR_BACKEND_AUTO) {
        /* DMAP is the preferred backend on both 10.01 and 14.42; only fall
           back to the GPU if the direct map is unavailable. */
        if (cr_dmap_available()) use_dmap = 1;
        else if (gpu_supported && gpu_ready_locked() == 0) use_gpu = 1;
    } else if (gpu_supported && gpu_ready_locked() == 0) {
        use_gpu = 1;
    }
    if (use_dmap && !cr_dmap_available()) use_dmap = 0;
    if (use_gpu || use_dmap) {
        int xo = 0;
        if (cr_page_xo(t.pid, va, &xo) == 0 && xo && !allow_code) {
            cr_log("write refused: 0x%llx is execute-only (set allow_code=1)", (unsigned long long)va);
        } else if (use_dmap) {
            if (cr_dmap_write(t.pid, va, data, (size_t)n) == 0) {
                uint8_t chk[2048];
                rc = (cr_dmap_read(t.pid, va, chk, (size_t)n) == 0 &&
                      !memcmp(chk, data, (size_t)n)) ? 0 : -1;
            }
        } else {
            if (gpu_dma_write_va(g_gpu, t.pid, va, data, (size_t)n) == 0) {
                uint8_t chk[2048];
                rc = (gpu_dma_read_va(g_gpu, t.pid, va, chk, (size_t)n) == 0 &&
                      !memcmp(chk, data, (size_t)n)) ? 0 : -1;
            }
        }
        if (use_gpu) gpu_finish_locked();
    }
    pthread_mutex_unlock(&g_gpu_mtx);
    if (rc == 0) {
        cr_log("write OK [%s]: %d bytes at 0x%llx", use_dmap ? "dmap" : "gpu", n,
               (unsigned long long)va);
        sb_puts(sb, "{\"ok\":true,\"message\":\"written and verified\",\"backend\":");
        sb_json_str(sb, use_dmap ? "dmap" : "gpu");
        sb_puts(sb, "}");
    } else {
        sb_puts(sb, "{\"ok\":false,\"error\":\"write/verify failed\"}");
    }
}

static int game_self_path(const cr_target_t *t, char *out, size_t cap)
{
    static const char *const names[] = { "eboot.bin", "tllr-boot.bin" };
    for (int i = 0; i < 2; i++) {
        snprintf(out, cap, "/mnt/sandbox/pfsmnt/%s/%s", t->sandbox_dir, names[i]);
        if (access(out, R_OK) == 0) return 0;
    }
    if (t->exe_path[0] == '/' && access(t->exe_path, R_OK) == 0) {
        snprintf(out, cap, "%s", t->exe_path);
        return 0;
    }
    out[0] = '\0';
    return -1;
}

static void handle_exempt(const char *method, const char *query, sb_t *sb, int *status)
{
    (void)query;
    *status = 200;
    if (!strcmp(method, "POST")) {
        cr_log("web: exemption list write request refused (writes disabled)");
        sb_puts(sb, "{\"ok\":false,\"error\":\"exemption list writes are disabled: writing the authmgr exemption list is a confirmed dead end and causes a kernel panic\"}");
        return;
    }
    cr_target_t t;
    char terr[160] = "";
    int running = cr_target_resolve(&t, terr, sizeof terr) == 0;
    char self_path[512] = "";
    uint64_t gid = 0;
    int id_ok = 0;
    char id_err[160] = "";
    if (running) {
        if (cr_game_authid(t.pid, &gid, id_err, sizeof id_err) == 0)
            id_ok = 1;
        else if (game_self_path(&t, self_path, sizeof self_path) == 0 &&
                 cr_self_program_id(self_path, &gid, id_err, sizeof id_err) == 0)
            id_ok = 1;
    }

    uint64_t ids[CR_XOLIST_MAX];
    int supported = cr_fw_is_1442();
    int n = supported ? cr_xolist_ids(ids, CR_XOLIST_MAX) : -1;
    int slot = -1;
    int on_list = 0;
    if (id_ok && n >= 0) on_list = cr_xolist_find(gid, &slot) == 1;

    sb_printf(sb, "{\"ok\":true,\"readOnly\":true,\"supported\":%s,\"count\":",
              supported ? "true" : "false");
    if (n >= 0) sb_printf(sb, "%d", n); else sb_puts(sb, "-1");
    sb_puts(sb, ",\"ids\":[");
    if (n >= 0) {
        for (int i = 0; i < n; i++) {
            if (i) sb_puts(sb, ",");
            sb_printf(sb, "\"0x%016llx\"", (unsigned long long)ids[i]);
        }
    }
    sb_puts(sb, "],\"game\":");
    if (!running) {
        sb_puts(sb, "{\"running\":false,\"error\":");
        sb_json_str(sb, terr);
        sb_puts(sb, "}");
    } else {
        sb_puts(sb, "{\"running\":true,\"id\":");
        if (id_ok) {
            char idbuf[32];
            snprintf(idbuf, sizeof idbuf, "0x%016llx", (unsigned long long)gid);
            sb_json_str(sb, idbuf);
        } else sb_json_str(sb, "");
        sb_puts(sb, ",\"path\":"); sb_json_str(sb, self_path);
        sb_puts(sb, ",\"idError\":"); sb_json_str(sb, id_err);
        sb_printf(sb, ",\"onList\":%s,\"slot\":%d,\"canRemove\":false}",
                  on_list ? "true" : "false", slot);
    }
    sb_puts(sb, "}");
}

static void handle_logs(const char *query, sb_t *sb, int *status)
{
    (void)query;
    *status = 200;
    char *tail = (char *)malloc(32768);
    if (!tail) {
        sb_puts(sb, "{\"ok\":false,\"error\":\"out of memory\"}");
        return;
    }
    cr_log_tail(tail, 32768);
    sb_puts(sb, "{\"ok\":true,\"log\":");
    sb_json_str(sb, tail);
    sb_puts(sb, "}");
    free(tail);
}

/* ---- HTTP server ----------------------------------------------------- */

static int config_port_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int port = 7422;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == '#' || *s == ';' || *s == '\n' || *s == '\r' || !*s) continue;
        if (!strncasecmp(s, "port", 4)) {
            char *eq = strchr(s, '=');
            if (eq) {
                int p = atoi(eq + 1);
                if (p >= 1024 && p <= 65535) port = p;
            }
        }
    }
    fclose(f);
    return port;
}

static int config_port(void)
{
    int port = config_port_file(CR_DATA_DIR "/config.ini");
    if (port >= 0) return port;
    port = config_port_file(CR_LEGACY_DATA_DIR "/config.ini");
    if (port >= 0) return port;
    return 7422;
}

static void send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) break;
        p += w;
        n -= (size_t)w;
    }
}

static void send_response(int fd, int status, const char *ctype, const char *body, size_t len)
{
    char hdr[512];
    const char *reason = status == 200 ? "OK" : status == 400 ? "Bad Request" :
                         status == 404 ? "Not Found" : "Internal Server Error";
    int n = snprintf(hdr, sizeof hdr,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                     status, reason, ctype, len);
    if (n > 0) send_all(fd, hdr, (size_t)n);
    send_all(fd, body, len);
}

static void handle_request(int fd, const char *method, const char *path, const char *query)
{
    sb_t sb;
    sb_init(&sb);
    int status = 404;
    const char *ctype = "application/json";
    if (!strcmp(method, "GET") && (!strcmp(path, "/") || !strcmp(path, "/index.html"))) {
        status = 200;
        ctype = "text/html; charset=utf-8";
        sb_putm(&sb, (const char *)web_index_html, web_index_html_len);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/status")) {
        handle_status(query, &sb, &status);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/patches")) {
        handle_patches(query, &sb, &status);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/apply")) {
        handle_apply(query, &sb, &status);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/selftest")) {
        handle_selftest(query, &sb, &status);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/kprobe")) {
        handle_kprobe(query, &sb, &status);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/xoprobe")) {
        handle_xoprobe(query, &sb, &status);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/logs")) {
        handle_logs(query, &sb, &status);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/exempt")) {
        handle_exempt("GET", query, &sb, &status);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/exempt")) {
        handle_exempt("POST", query, &sb, &status);
    } else if (!strcmp(method, "GET") && !strcmp(path, "/api/read")) {
        handle_read(query, &sb, &status);
    } else if (!strcmp(method, "POST") && !strcmp(path, "/api/write")) {
        handle_write(query, &sb, &status);
    } else {
        status = 404;
        sb_puts(&sb, "{\"ok\":false,\"error\":\"not found\"}");
    }
    if (sb.oom) {
        sb_free(&sb);
        sb_init(&sb);
        sb_puts(&sb, "{\"ok\":false,\"error\":\"out of memory\"}");
        status = 500;
        ctype = "application/json";
    }
    send_response(fd, status, ctype, sb.buf ? sb.buf : "", sb.len);
    sb_free(&sb);
}

static void *client_thread(void *arg)
{
    int fd = (int)(intptr_t)arg;
    struct timeval tv = { .tv_sec = 8, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    char req[20480];
    size_t have = 0;
    char *hend = NULL;
    while (have + 1 < sizeof req) {
        ssize_t n = recv(fd, req + have, sizeof req - 1 - have, 0);
        if (n <= 0) break;
        have += (size_t)n;
        req[have] = '\0';
        hend = strstr(req, "\r\n\r\n");
        if (hend) break;
    }
    if (!hend) { close(fd); return NULL; }
    size_t header_len = (size_t)(hend - req) + 4;
    int content_len = 0;
    for (char *h = strstr(req, "\r\n"); h && h < hend; ) {
        if (!strncasecmp(h + 2, "Content-Length:", 15)) {
            content_len = atoi(h + 17);
            break;
        }
        h = strstr(h + 2, "\r\n");
    }
    if (content_len < 0) content_len = 0;
    if (content_len > 8192) content_len = 8192;
    while (have - header_len < (size_t)content_len && have + 1 < sizeof req) {
        ssize_t n = recv(fd, req + have, sizeof req - 1 - have, 0);
        if (n <= 0) break;
        have += (size_t)n;
        req[have] = '\0';
    }

    char method[16] = "", target[1024] = "";
    if (sscanf(req, "%15s %1023s", method, target) != 2) { close(fd); return NULL; }
    char *qmark = strchr(target, '?');
    char *urlq = "";
    if (qmark) { *qmark = '\0'; urlq = qmark + 1; }
    char query[10240];
    snprintf(query, sizeof query, "%s", urlq);
    if (content_len > 0 && header_len < have) {
        size_t avail = have - header_len;
        if (avail > (size_t)content_len) avail = (size_t)content_len;
        if (avail) {
            size_t qlen = strlen(query);
            if (qlen && qlen + 1 < sizeof query) query[qlen++] = '&';
            size_t copy = avail < sizeof query - qlen - 1 ? avail : sizeof query - qlen - 1;
            memcpy(query + qlen, req + header_len, copy);
            query[qlen + copy] = '\0';
        }
    }
    handle_request(fd, method, target, query);
    close(fd);
    return NULL;
}

#define ERRNO_NET_INACTIVE 163

static int open_listener(int base_port, int *port_out, char *err, size_t err_cap)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        snprintf(err, err_cap, "socket() failed: errno %d", errno);
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    int last_errno = 0;
    for (int i = 0; i < 10; i++) {
        struct sockaddr_in a;
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons((uint16_t)(base_port + i));
        if (bind(fd, (struct sockaddr *)&a, sizeof a) == 0) {
            if (listen(fd, 16) != 0) {
                last_errno = errno;
                snprintf(err, err_cap, "listen() on port %d failed: errno %d", base_port + i,
                         last_errno);
                close(fd);
                return -1;
            }
            *port_out = base_port + i;
            return fd;
        }
        last_errno = errno;
    }
    snprintf(err, err_cap, "bind() ports %d-%d failed: errno %d", base_port, base_port + 9,
             last_errno);
    close(fd);
    return -1;
}

static void local_ip(char *ip, size_t cap)
{
    ip[0] = '\0';
    struct ifaddrs *ifa0 = NULL;
    if (getifaddrs(&ifa0) != 0) return;
    for (struct ifaddrs *ifa = ifa0; ifa; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (!(ifa->ifa_flags & IFF_UP) || (ifa->ifa_flags & IFF_LOOPBACK)) continue;
        struct sockaddr_in *sin = (struct sockaddr_in *)ifa->ifa_addr;
        if (sin->sin_addr.s_addr == htonl(INADDR_LOOPBACK)) continue;
        inet_ntop(AF_INET, &sin->sin_addr, ip, (socklen_t)cap);
        break;
    }
    freeifaddrs(ifa0);
}

int cr_web_serve(void)
{
    signal(SIGPIPE, SIG_IGN);
    int base_port = config_port();
    int bind_failures = 0;
    int network_down = 0;
    for (;;) {
        int port = base_port;
        char lerr[160] = "";
        int fd = open_listener(base_port, &port, lerr, sizeof lerr);
        if (fd < 0) {
            bind_failures++;
            if (bind_failures == 1 || bind_failures % 10 == 0)
                cr_log("web: %s (retry %d)", lerr, bind_failures);
            sleep(3);
            continue;
        }
        bind_failures = 0;
        char ip[64];
        local_ip(ip, sizeof ip);
        if (!network_down) {
            if (ip[0]) cr_log("GhostPatch %s listening on http://%s:%d", CR_VERSION, ip, port);
            else cr_log("GhostPatch %s listening on port %d", CR_VERSION, port);
        }
        for (;;) {
            int c = accept(fd, NULL, NULL);
            if (c < 0) {
                int e = errno;
                if (e == EINTR) continue;
                if (e == ECONNABORTED || e == EAGAIN || e == EWOULDBLOCK ||
                    e == EMFILE || e == ENFILE || e == ENOMEM) {
                    if (e == EMFILE || e == ENFILE || e == ENOMEM) usleep(100000);
                    continue;
                }
                if (e == ERRNO_NET_INACTIVE) {
                    if (!network_down)
                        cr_log("web: network inactive (errno 163) - listener closed, waiting for network");
                    network_down = 1;
                } else {
                    cr_log("web: accept failed: errno %d (%s) - listener closed, reopening in 3s",
                           e, strerror(e));
                }
                close(fd);
                fd = -1;
                sleep(3);
                break;
            }
            if (network_down) {
                network_down = 0;
                local_ip(ip, sizeof ip);
                if (ip[0]) cr_log("web: network is back - listening on http://%s:%d", ip, port);
                else cr_log("web: network is back - listening on port %d", port);
            }
            pthread_t tid;
            pthread_attr_t attr;
            pthread_attr_init(&attr);
            pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
            if (pthread_create(&tid, &attr, client_thread, (void *)(intptr_t)c) != 0) {
                close(c);
            }
            pthread_attr_destroy(&attr);
        }
    }
    return 0;
}
