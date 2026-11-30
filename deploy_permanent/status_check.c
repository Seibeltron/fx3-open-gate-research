/* Read-only FX3 7.02 status check + exact site/guard foreign-byte inspector.
 * 0 flash writes.
 */
#include <stdint.h>
#include <stddef.h>
#include "../emu/build/fx3_sites.h"

#define RESULT_PATH   "/tmp_wbshd/readcheck_result.txt"
#define O_RDONLY      0
#define O_WRONLY      1
#define O_RDWR        2
#define O_CREAT       0x40
#define O_EXCL        0x80
#define O_SYNC        0x101000
#define F_NEW         (O_WRONLY | O_CREAT | O_EXCL)
#define PROT_READ     1
#define PROT_WRITE    2
#define MAP_SHARED    0x01
#define MAP_FAILED    ((void *)-1)
#define NR_getdents64 61

extern void   *dlsym(void *handle, const char *symbol);
extern int     open(const char *path, int flags, ...);
extern int     close(int fd);
extern int64_t read(int fd, void *buf, uint64_t count);
extern int64_t pread(int fd, void *buf, uint64_t count, int64_t offset);
extern int64_t write(int fd, const void *buf, uint64_t count);
extern void   *mmap(void *addr, uint64_t length, int prot, int flags, int fd, int64_t offset);
extern int     munmap(void *addr, uint64_t length);

static inline int64_t sc6(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5) {
    register int64_t x8 __asm__("x8") = nr;
    register int64_t x0 __asm__("x0") = a0;
    register int64_t x1 __asm__("x1") = a1;
    register int64_t x2 __asm__("x2") = a2;
    register int64_t x3 __asm__("x3") = a3;
    register int64_t x4 __asm__("x4") = a4;
    register int64_t x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5) : "memory");
    return x0;
}

static int g_fd = -1;
static uint64_t g_tot = 0;

static void out_raw(const char *p, uint64_t n) {
    if (g_fd < 0) return;
    while (n > 0) {
        int64_t w = write(g_fd, p, n);
        if (w <= 0) { g_fd = -1; return; }
        p += w; n -= (uint64_t)w; g_tot += (uint64_t)w;
    }
}
static void out_s(const char *s) { uint64_t n = 0; while (s[n]) n++; out_raw(s, n); }
static void out_dec(int64_t v) {
    char b[32]; int i = 0; uint64_t u;
    if (v < 0) { out_raw("-", 1); u = (uint64_t)(-(v + 1)) + 1ULL; } else u = (uint64_t)v;
    if (u == 0) { out_raw("0", 1); return; }
    while (u > 0) { b[i++] = (char)('0' + (u % 10)); u /= 10; }
    while (i > 0) out_raw(&b[--i], 1);
}
static void out_hex(uint64_t v) {
    static const char hx[] = "0123456789abcdef";
    char b[16]; int i = 0;
    out_s("0x");
    if (v == 0) { out_raw("0", 1); return; }
    while (v > 0) { b[i++] = hx[v & 0xf]; v >>= 4; }
    while (i > 0) out_raw(&b[--i], 1);
}
static void out_bytes(const uint8_t *p, uint32_t n) {
    static const char hx[] = "0123456789abcdef";
    for (uint32_t i = 0; i < n && i < 16; i++) {
        char b[2] = { hx[p[i] >> 4], hx[p[i] & 0xf] };
        out_raw(b, 2);
    }
}
static int mem_eq(const uint8_t *a, const uint8_t *b, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

static void dump_file(const char *p, uint32_t cap) {
    out_s("--- "); out_s(p); out_s(" ---\n");
    int fd = open(p, O_RDONLY);
    if (fd < 0) { out_s("  (absent)\n"); return; }
    char buf[1024];
    uint32_t tot = 0;
    while (tot < cap) {
        uint32_t w = sizeof(buf);
        if (w > cap - tot) w = cap - tot;
        int64_t n = read(fd, buf, w);
        if (n <= 0) break;
        out_raw(buf, (uint64_t)n);
        tot += (uint32_t)n;
    }
    close(fd);
    out_s("\n");
}

static void list_procs(void) {
    out_s("--- running procs ---\n");
    int dfd = open("/proc", O_RDONLY);
    if (dfd < 0) return;
    uint8_t buf[4096];
    for (;;) {
        int64_t n = sc6(NR_getdents64, dfd, (int64_t)buf, sizeof(buf), 0, 0, 0);
        if (n <= 0) break;
        int64_t pos = 0;
        while (pos < n) {
            uint16_t reclen = (uint16_t)buf[pos + 16] | ((uint16_t)buf[pos + 17] << 8);
            const char *name = (const char *)(buf + pos + 19);
            if (name[0] >= '0' && name[0] <= '9') {
                char p[64]; int k = 0;
                p[k++]='/'; p[k++]='p'; p[k++]='r'; p[k++]='o'; p[k++]='c'; p[k++]='/';
                for (int j = 0; name[j] && k < 48; j++) p[k++] = name[j];
                const char *suf = "/cmdline";
                for (int j = 0; suf[j]; j++) p[k++] = suf[j];
                p[k] = '\0';
                int cfd = open(p, O_RDONLY);
                if (cfd >= 0) {
                    char cmd[128];
                    int64_t cn = read(cfd, cmd, sizeof(cmd) - 1);
                    close(cfd);
                    if (cn > 0) {
                        for (int64_t i = 0; i < cn; i++) if (cmd[i] == '\0') cmd[i] = ' ';
                        cmd[cn] = '\0';
                        out_s("  pid="); out_s(name); out_s(" cmd="); out_s(cmd); out_s("\n");
                    }
                }
            }
            if (reclen == 0) break;
            pos += reclen;
        }
    }
    close(dfd);
}

static int str_contains(const char *s, uint32_t len, const char *nd) {
    uint32_t nl = 0; while (nd[nl]) nl++;
    if (!nl || nl > len) return 0;
    for (uint32_t i = 0; i + nl <= len; i++) {
        uint32_t j = 0; while (j < nl && s[i + j] == nd[j]) j++;
        if (j == nl) return 1;
    }
    return 0;
}
static uint64_t parse_hex(const char *s, uint32_t len) {
    uint64_t v = 0;
    for (uint32_t i = 0; i < len; i++) {
        char c = s[i]; uint32_t d;
        if (c >= '0' && c <= '9') d = (uint32_t)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (uint32_t)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (uint32_t)(c - 'A' + 10);
        else break;
        v = (v << 4) | d;
    }
    return v;
}
static uint64_t find_map_base(const char *mod) {
    int fd = open("/proc/self/maps", O_RDONLY);
    if (fd < 0) return 0;
    char buf[2048], line[256]; uint32_t ll = 0;
    for (;;) {
        int64_t n = read(fd, buf, sizeof(buf));
        if (n <= 0) break;
        for (int64_t i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                if (str_contains(line, ll, " 00000000 ") && str_contains(line, ll, mod)) {
                    close(fd);
                    return parse_hex(line, ll);
                }
                ll = 0;
            } else if (ll + 1 < sizeof(line)) line[ll++] = buf[i];
        }
    }
    close(fd);
    return 0;
}

typedef uint64_t (*dmm_alloc_fn)(uint32_t size, uint32_t *out_id);
typedef void     (*dmm_free_fn)(uint32_t id);
typedef uint32_t (*sen_dma_fn)(uint32_t dir, uint64_t src, uint64_t dst, uint32_t size);

static void audit_all_sites(void) {
    out_s("--- Full 38-guard + 598-site live audit (0 writes) ---\n");
    dmm_alloc_fn da = (dmm_alloc_fn)dlsym(NULL, "_Z9dmm_allocjPj");
    dmm_free_fn  df = (dmm_free_fn)dlsym(NULL, "_Z8dmm_freej");
    sen_dma_fn   sd = (sen_dma_fn)dlsym(NULL, "sen_dma_transfer");
    uint64_t mpr = find_map_base("libmpr.so");
    if (!da || !df || !sd || !mpr) { out_s("  (init failed)\n"); return; }

    uint32_t id = 0;
    uint64_t phys = da(0x1000u, &id);
    int fd_sync = open("/dev/mem", O_RDWR | O_SYNC);
    int fd_mem  = open("/dev/mem", O_RDONLY);
    int fd_self = open("/proc/self/mem", O_RDONLY);
    if (!phys || fd_sync < 0 || fd_mem < 0 || fd_self < 0) { out_s("  (open failed)\n"); return; }
    void *m = mmap(NULL, 0x1000u, PROT_READ | PROT_WRITE, MAP_SHARED, fd_sync, (int64_t)(phys & ~0xFFFULL));
    if (m == MAP_FAILED) { out_s("  (mmap failed)\n"); return; }
    uint8_t *dmap = (uint8_t *)m + (phys & 0xFFFULL);

    uint32_t c_line = 0; int c_val = 0; uint8_t c_buf[64];
    int g_fail = 0, s_old = 0, s_new = 0, s_for = 0;

    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        uint8_t cur[64];
        int ok = 0;
        if (g->dom == DOM_CP || g->dom == DOM_CP_STORED) {
            uint32_t done = 0; ok = 1;
            while (done < g->len) {
                uint32_t addr = g->addr + done, line = addr & ~63u, loff = addr - line;
                uint32_t ch = 64u - loff; if (ch > g->len - done) ch = g->len - done;
                if (!c_val || c_line != line) {
                    if (sd(0, line, phys, 64u) != 0) { ok = 0; break; }
                    for (uint32_t k = 0; k < 64u; k++) c_buf[k] = dmap[k];
                    c_line = line; c_val = 1;
                }
                for (uint32_t k = 0; k < ch; k++) cur[done + k] = c_buf[loff + k];
                done += ch;
            }
        } else if (g->dom == DOM_AVCAM || g->dom == DOM_AVCAM_CODE) {
            ok = (pread(fd_mem, cur, g->len, (int64_t)(0x401000000ULL + g->addr)) == g->len);
        } else if (g->dom == DOM_LIBMPR) {
            ok = (pread(fd_self, cur, g->len, (int64_t)(mpr + g->addr)) == g->len);
        }
        if (!ok || !mem_eq(cur, FX3_POOL + g->off, g->len)) {
            g_fail++;
            if (g_fail <= 10) {
                out_s("  GUARD FAIL #"); out_dec(i); out_s(" dom="); out_dec(g->dom);
                out_s(" addr="); out_hex(g->addr); out_s(" got="); out_bytes(cur, g->len);
                out_s(" want="); out_bytes(FX3_POOL + g->off, g->len); out_s("\n");
            }
        }
    }

    for (uint32_t i = 0; i < FX3_SITE_COUNT; i++) {
        const struct fx3_site *s = &FX3_SITES[i];
        uint8_t cur[64];
        int ok = 0;
        if (s->dom == DOM_CP || s->dom == DOM_CP_STORED) {
            uint32_t done = 0; ok = 1;
            while (done < s->len) {
                uint32_t addr = s->addr + done, line = addr & ~63u, loff = addr - line;
                uint32_t ch = 64u - loff; if (ch > s->len - done) ch = s->len - done;
                if (!c_val || c_line != line) {
                    if (sd(0, line, phys, 64u) != 0) { ok = 0; break; }
                    for (uint32_t k = 0; k < 64u; k++) c_buf[k] = dmap[k];
                    c_line = line; c_val = 1;
                }
                for (uint32_t k = 0; k < ch; k++) cur[done + k] = c_buf[loff + k];
                done += ch;
            }
        } else if (s->dom == DOM_AVCAM || s->dom == DOM_AVCAM_CODE) {
            ok = (pread(fd_mem, cur, s->len, (int64_t)(0x401000000ULL + s->addr)) == s->len);
        } else if (s->dom == DOM_LIBMPR) {
            ok = (pread(fd_self, cur, s->len, (int64_t)(mpr + s->addr)) == s->len);
        }
        if (ok && mem_eq(cur, FX3_POOL + s->old_off, s->len)) s_old++;
        else if (ok && mem_eq(cur, FX3_POOL + s->new_off, s->len)) s_new++;
        else {
            s_for++;
            if (s_for <= 15) {
                out_s("  SITE FOREIGN #"); out_dec(i); out_s(" dom="); out_dec(s->dom);
                out_s(" grp="); out_dec(s->grp); out_s(" addr="); out_hex(s->addr);
                out_s(" len="); out_dec(s->len);
                out_s(" got="); out_bytes(cur, s->len);
                out_s(" old="); out_bytes(FX3_POOL + s->old_off, s->len);
                out_s(" new="); out_bytes(FX3_POOL + s->new_off, s->len); out_s("\n");
            }
        }
    }
    out_s("  SUMMARY: guards_fail="); out_dec(g_fail);
    out_s(" sites_old="); out_dec(s_old);
    out_s(" sites_new="); out_dec(s_new);
    out_s(" sites_foreign="); out_dec(s_for); out_s("\n");

    munmap(m, 0x1000u);
    close(fd_self); close(fd_mem); close(fd_sync);
    df(id);
}

static void run_status(void) {
    int fd = open(RESULT_PATH, F_NEW, 0600);
    if (fd < 0) return;
    g_fd = fd;
    g_tot = 0;

    out_s("readcheck 1 level 95\n");
    out_s("euid 0\n");
    out_s("== FX3 7.02 Post-OpenGate Status + Full 598-Site Audit ==\n");

    dump_file("/tmp_wbshd/opengated_status.txt", 1024);
    list_procs();
    audit_all_sites();

    out_s("OUTCOME: STATUS_CHECK_DONE\n");
    out_s("== done, bytes written before this line: "); out_dec((int64_t)g_tot); out_s("\n");
    close(g_fd);
    g_fd = -1;
}

__attribute__((constructor))
static void status_ctor(void) { run_status(); }
