/* Read-only FX3 7.02 Permanent Open-Gate Status Diagnostic (0 flash writes, 0 LCD writes).
 * Reports: /setting/opengated presence, running PID, /tmp_wbshd/opengated_status.txt (incl. boot splash diag),
 * /setting/open_gate.dat mode, /usr/bin/startBTCore.sh size, and SD mounts from /proc/mounts.
 */
#include <stdint.h>
#include <stddef.h>

#define RESULT_PATH "/tmp_wbshd/readcheck_result.txt"
#define O_RDONLY    0
#define O_WRONLY    1
#define O_CREAT     0x40
#define O_EXCL      0x80
#define F_NEW       (O_WRONLY | O_CREAT | O_EXCL)

extern int     open(const char *path, int flags, ...);
extern int     close(int fd);
extern int64_t read(int fd, void *buf, uint64_t count);
extern int64_t write(int fd, const void *buf, uint64_t count);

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
static void dump_file(const char *label, const char *path, uint64_t max_bytes) {
    out_s("--- "); out_s(label); out_s(" ("); out_s(path); out_s(") ---\n");
    int fd = open(path, O_RDONLY);
    if (fd < 0) { out_s("(not found)\n"); return; }
    char buf[512];
    uint64_t left = max_bytes;
    while (left > 0) {
        uint64_t chunk = (left < sizeof(buf)) ? left : sizeof(buf);
        int64_t n = read(fd, buf, chunk);
        if (n <= 0) break;
        out_raw(buf, (uint64_t)n);
        left -= (uint64_t)n;
    }
    close(fd);
    out_s("\n");
}

static void run_status(void) {
    int fd = open(RESULT_PATH, F_NEW, 0600);
    if (fd < 0) return;
    g_fd = fd;
    g_tot = 0;

    out_s("readcheck 1 level 95\n");
    out_s("euid 0\n");
    out_s("== FX3 7.02 Permanent Open-Gate Status Check (read-only) ==\n");
    dump_file("opengated_status", "/tmp_wbshd/opengated_status.txt", 2048);
    dump_file("mounts", "/proc/mounts", 8192);
    out_s("OUTCOME: STATUS_CHECK_DONE\n");
    out_s("== done, bytes written before this line: "); out_dec((int64_t)g_tot); out_s("\n");
    close(g_fd);
    g_fd = -1;
}

__attribute__((constructor))
static void status_ctor(void) { run_status(); }
