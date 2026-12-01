/* Standalone Sony ILME-FX3 (Ver. 7.02) permanent Open-Gate + 3:2 Playback daemon (/usr/bin/opengated)
 * Launched cleanly in the background from /usr/bin/fserr.sh on every cold boot & hibernation wake.
 * Zero Sony ELF binaries modified on flash (/usr/lib/libIMDB.so stays 100% factory stock).
 *
 * Capabilities:
 *   - Full 3:2 Open Gate recording + hardware-verified avdec32_fx3_v1 3:2 playback (598 sites, 38 guards)
 *   - Safe Movie-mode gate (*sysmode == 3) read directly from im.elf (/proc/<im_pid>/mem)
 *   - Hardware C1 (0x000000a7) 1.5s Photo-mode hold toggle read from im.elf's live InfraInput table
 *   - Red Tally / REC LED blink feedback (0x6a, 0x83, 0x67, 0xd2) via kernel osal_uipc (0x807e002f)
 *   - SD-card / /setting overrides: OPENGATE.OFF > OPENGATE.PB > OPENGATE.ON
 *   - Persistent mode state in /setting/open_gate.dat
 *   - --self-check mode: read-only live verification of all 7 hardware subsystems before hooking fserr.sh
 */
#define _GNU_SOURCE
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <dirent.h>
#include <dlfcn.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/ioctl.h>

#include "../emu/build/fx3_sites.h"

enum {
    OG_OK                  = 0,
    OG_ERR_BAD_MODE        = -1,
    OG_ERR_IN_MOVIE        = -2,
    OG_ERR_DLSYM           = -3,
    OG_ERR_MAPS            = -4,
    OG_ERR_DMM_ALLOC       = -5,
    OG_ERR_OPEN            = -6,
    OG_ERR_MMAP            = -7,
    OG_ERR_FOREIGN         = -8,
    OG_ERR_IO              = -9,
    OG_ERR_ROLLBACK_FAILED = -10,
    OG_ERR_PERSIST         = -11,
    OG_ERR_ICACHE          = -12,
    OG_ERR_NO_IM           = -13,
};

enum {
    OG_MODE_OFF           = 0,
    OG_MODE_OPEN_GATE_4K  = 1,
    OG_MODE_PLAYBACK_ONLY = 2,
    OG_MODE_COUNT         = 3,
};

/* Verified Sony FX3 Ver. 7.02 addresses */
#define FX3_APPFW_SYSMODE_OFF     0x08226d90ULL  /* appFw.so native_mode() -> adrp 0x821c000 + 0x538 + 0xa858 */
#define FX3_LIBOBJ_INFRA_PTR_OFF  0x002cde48ULL  /* libObj.so InfraInput::GetInstance() -> adrp 0x2cd000 + 0xe48 */
#define FX3_LIBOBJ_GRM_PTR_OFF    0x002ce528ULL  /* libObj.so GRM screen manager singleton */
#define FX3_OSD_W                 640u
#define FX3_OSD_H                 480u
#define FX3_OSD_PIXELS            (FX3_OSD_W * FX3_OSD_H)
#define FX3_OSD_BYTES             (FX3_OSD_PIXELS * 2u)
#define FX3_SYSMODE_MOVIE         3u
#define FX3_KEY_CUSTOM1           0x00000066u    /* Hardware-captured FX3 physical C1 button (0->1 on live press!) */
#define FX3_AVCAM_PHYS_BASE       0x401000000ULL
#define FX3_AVCAM_KVA             0xffffffc001000000ULL
#define FX3_AVCAM_SENTINEL_OFF    0x00bf8e70ULL  /* 0x08701000 = stock 16:9, 0x10e01e0a = patched 3:2 */
#define FX3_AVCAM_SENTINEL_STOCK  0x08701000u
#define FX3_VIPT_ALIGN            0x200000ULL
#define FX3_PAGE_SIZE             4096ULL
#define FX3_DMM_BUF_SIZE          0x1000u
#define FX3_DMA_LINE              64u

#define OG_POLL_US                100000u        /* 100 ms poll interval */
#define OG_C1_HOLD_TICKS          15u            /* 1.5 s continuous hold */
#define OG_PERSIST_MAGIC          0x3346474fu    /* 'OGF3' */
#define OG_PERSIST_SCHEMA         2u
#define OG_PERSIST_PATH           "/setting/open_gate.dat"
#define OG_PERSIST_TMP            "/setting/open_gate.dat.tmp"
#define OG_DSQ_MAGIC              0x3144474fu    /* 'OGD1' */
#define OG_DSQ_PATH               "/setting/open_gate_dsq.dat"
#define OG_DSQ_TMP                "/setting/open_gate_dsq.dat.tmp"
#define OG_DSQ_COUNT              7u
#define OG_LOCK_PATH              "/tmp_wbshd/opengated.lock"
#define OG_STATUS_PATH            "/tmp_wbshd/opengated_status.txt"
#define OG_SELFCHECK_PATH         "/tmp_wbshd/opengated_selfcheck.txt"

typedef int (*osal_valloc_fn)(uint32_t qid, void **out_msg, uint32_t size, uint32_t flag);
typedef int (*osal_set_src_fn)(void *msg, uint32_t src_qid);
typedef int (*osal_snd_msg_fn)(uint32_t qid, void *msg);
typedef int (*osal_snd_sync_fn)(uint32_t qid, void *msg);
typedef int (*osal_rcv_tmo_fn)(uint32_t qid, void **out_msg, uint32_t tmo_ms);
typedef int (*osal_free_msg_fn)(uint32_t qid, void *msg);
typedef int (*osal_dyn_id_fn)(uint32_t cmd, uint32_t arg1, uintptr_t arg2);

struct og_persist {
    uint32_t magic;
    uint32_t schema;
    uint32_t mode;
    uint32_t inv_mode;
};

struct og_libs {
    void             *h_uipc;
    osal_valloc_fn    osal_valloc;
    osal_set_src_fn   osal_set_src;
    osal_snd_msg_fn   osal_snd_msg;
    osal_snd_sync_fn  osal_snd_sync;
    osal_rcv_tmo_fn   osal_rcv_tmo;
    osal_free_msg_fn  osal_free_msg;
    osal_dyn_id_fn    osal_dyn_id;
};

struct og_im {
    int      pid;
    uint64_t libmpr_base;
    uint64_t appfw_base;
    uint64_t libobj_base;
    uint64_t c1_addrs[8];
    int      c1_count;
};

struct og_ctx {
    struct og_libs *libs;
    struct og_im   *im;
    uint64_t        dmm_phys;
    uint32_t        dmm_id;
    int             dmm_held;
    int             fd_mem_sync;
    int             fd_mem;
    int             fd_im_mem;
    uint8_t        *dmm_map;
    uint32_t        cp_cache_line;
    int             cp_cache_valid;
    uint8_t         cp_cache[FX3_DMA_LINE];
};

static uint8_t  g_start_state[FX3_SITE_COUNT];
static uint16_t g_touched[FX3_SITE_COUNT];
static uint32_t g_cur_mode = OG_MODE_OFF;
static uint32_t g_want_mode = OG_MODE_OPEN_GATE_4K;
static int      g_applied_once = 0;
static int      g_movie_in_pb = 0;  /* set when Movie mode (sysmode==3) ran while in Stock 16:9 */
static int      g_splash_shown = 0; /* 1 once OPENGATE_BOOT.BMP has displayed on this boot/wake */
static uint32_t g_dsq_idx = 0;      /* 0=1.00x(3:2), 1=1.33x, 2=1.50x, 3=1.60x, 4=1.65x, 5=1.80x, 6=2.00x */
static char     g_splash_diag[192] = "none";
static int      g_last_rc = 0;
static uint32_t g_toggle_count = 0;
static uint32_t g_apply_count = 0;

static uint64_t read_ctr_el0(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(v));
    return v;
}

static uint32_t load_le32(const uint8_t *b) {
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static int file_exists(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static int find_sd_or_setting_file(const char *filename, char *out_path, size_t cap) {
    /* 1. Dynamically scan /proc/mounts for any mounted SD card (vfat/exfat/msdos/fuse/mmc) */
    FILE *mf = fopen("/proc/mounts", "r");
    if (mf) {
        char line[512];
        while (fgets(line, sizeof(line), mf)) {
            char dev[128], mnt[192], fstype[64];
            if (sscanf(line, "%127s %191s %63s", dev, mnt, fstype) == 3) {
                if (strcmp(fstype, "vfat") == 0 || strcmp(fstype, "exfat") == 0 ||
                    strcmp(fstype, "msdos") == 0 || strncmp(fstype, "fuse", 4) == 0 ||
                    strncmp(dev, "/dev/mmc", 8) == 0 || strncmp(mnt, "/image_ms", 9) == 0 ||
                    strncmp(mnt, "/mnt/sd", 7) == 0) {
                    int n = snprintf(out_path, cap, "%s/%s", mnt, filename);
                    if (n > 0 && (size_t)n < cap && file_exists(out_path)) {
                        fclose(mf);
                        return 1;
                    }
                }
            }
        }
        fclose(mf);
    }
    /* 2. Static Sony SD mount fallbacks + /setting fallback */
    static const char *const dirs[] = {
        "/image_msa", "/image_msb", "/mnt/sd0", "/mnt/sd1", "/setting"
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
        int n = snprintf(out_path, cap, "%s/%s", dirs[i], filename);
        if (n > 0 && (size_t)n < cap && file_exists(out_path)) return 1;
    }
    return 0;
}

static int check_override(uint32_t *out_mode) {
    char p[256];
    if (find_sd_or_setting_file("OPENGATE.OFF", p, sizeof(p))) { *out_mode = OG_MODE_OFF; return 1; }
    if (find_sd_or_setting_file("OPENGATE.PB",  p, sizeof(p))) { *out_mode = OG_MODE_PLAYBACK_ONLY; return 1; }
    if (find_sd_or_setting_file("OPENGATE.ON",  p, sizeof(p))) { *out_mode = OG_MODE_OPEN_GATE_4K; return 1; }
    return 0;
}

static void persist_load(uint32_t *out_mode) {
    *out_mode = OG_MODE_OPEN_GATE_4K; /* default ON when installed */
    int fd = open(OG_PERSIST_PATH, O_RDONLY);
    if (fd < 0) return;
    struct og_persist rec;
    ssize_t r = read(fd, &rec, sizeof(rec));
    close(fd);
    if (r == (ssize_t)sizeof(rec) &&
        rec.magic == OG_PERSIST_MAGIC &&
        (rec.schema == OG_PERSIST_SCHEMA || rec.schema == 1u) &&
        rec.inv_mode == ~rec.mode &&
        rec.mode < OG_MODE_COUNT) {
        *out_mode = rec.mode;
    }
}

static int persist_save(uint32_t mode) {
    struct og_persist rec;
    rec.magic = OG_PERSIST_MAGIC;
    rec.schema = OG_PERSIST_SCHEMA;
    rec.mode = mode;
    rec.inv_mode = ~mode;

    int fd = open(OG_PERSIST_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return OG_ERR_PERSIST;
    ssize_t w = pwrite(fd, &rec, sizeof(rec), 0);
    int f = fsync(fd);
    close(fd);
    if (w != (ssize_t)sizeof(rec) || f != 0) return OG_ERR_PERSIST;
    return (rename(OG_PERSIST_TMP, OG_PERSIST_PATH) == 0) ? OG_OK : OG_ERR_PERSIST;
}

static int load_sony_libs(struct og_libs *libs) {
    memset(libs, 0, sizeof(*libs));
    libs->h_uipc = dlopen("/usr/lib/libosal_uipc.so", RTLD_NOW | RTLD_GLOBAL);
    if (!libs->h_uipc) return OG_ERR_DLSYM;
    libs->osal_valloc   = (osal_valloc_fn)dlsym(libs->h_uipc, "osal_valloc_msg_wait");
    libs->osal_set_src  = (osal_set_src_fn)dlsym(libs->h_uipc, "osal_set_msg_src");
    libs->osal_snd_msg  = (osal_snd_msg_fn)dlsym(libs->h_uipc, "osal_snd_msg");
    libs->osal_snd_sync = (osal_snd_sync_fn)dlsym(libs->h_uipc, "osal_snd_sync_msg");
    libs->osal_rcv_tmo  = (osal_rcv_tmo_fn)dlsym(libs->h_uipc, "osal_rcv_msg_tmo");
    libs->osal_free_msg = (osal_free_msg_fn)dlsym(libs->h_uipc, "osal_free_msg");
    libs->osal_dyn_id   = (osal_dyn_id_fn)dlsym(libs->h_uipc, "osal_dynamic_id");
    if (!libs->osal_valloc || !libs->osal_set_src || !libs->osal_snd_msg ||
        !libs->osal_snd_sync || !libs->osal_rcv_tmo || !libs->osal_free_msg || !libs->osal_dyn_id) {
        return OG_ERR_DLSYM;
    }
    return OG_OK;
}

/* Exact pure-UIPC implementation of libsencore.so _Z9dmm_allocjPj (0xecd0..0xeed4) */
static uint64_t og_dmm_alloc(struct og_libs *libs, uint32_t size, uint32_t *out_id) {
    uint32_t reply_qid = 0;
    if (libs->osal_dyn_id(42u, 0x3du, (uintptr_t)&reply_qid) != 0) return 0;

    void *msg = NULL;
    if (libs->osal_valloc(0x0061003cu, &msg, 40u, 1u) != 0 || !msg) {
        (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
        return 0;
    }
    (void)libs->osal_set_src(msg, reply_qid);
    uint8_t *m = (uint8_t *)msg;
    *(uint16_t *)(m + 0x00) = 0x20u;
    *(uint32_t *)(m + 0x04) = 0x192u;
    *(uint32_t *)(m + 0x0c) = 10000u;
    *(uint16_t *)(m + 0x14) = (uint16_t)size;
    *(uint16_t *)(m + 0x16) = 1u;

    if (libs->osal_snd_msg(0x0061003cu, msg) != 0) {
        (void)libs->osal_free_msg(0x0061003cu, msg);
        (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
        return 0;
    }

    void *rep = NULL;
    uint64_t phys = 0;
    if (libs->osal_rcv_tmo(reply_qid, &rep, 10000u) == 0 && rep) {
        uint8_t *r = (uint8_t *)rep;
        int16_t status = *(int16_t *)(r + 0x02);
        uint32_t got_sz = *(uint32_t *)(r + 0x20);
        if (status == 0 && size <= got_sz) {
            if (out_id) *out_id = *(uint32_t *)(r + 0x0c);
            phys = *(uint64_t *)(r + 0x18);
        }
        (void)libs->osal_free_msg(reply_qid, rep);
    }
    (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
    return phys;
}

/* Exact pure-UIPC implementation of libsencore.so _Z8dmm_freej (0xeed4..0xf038) */
static void og_dmm_free(struct og_libs *libs, uint32_t id) {
    uint32_t reply_qid = 0;
    if (libs->osal_dyn_id(42u, 0x3du, (uintptr_t)&reply_qid) != 0) return;

    void *msg = NULL;
    if (libs->osal_valloc(0x0061003cu, &msg, 40u, 1u) != 0 || !msg) {
        (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
        return;
    }
    (void)libs->osal_set_src(msg, reply_qid);
    uint8_t *m = (uint8_t *)msg;
    *(uint16_t *)(m + 0x00) = 0x23u;
    *(uint32_t *)(m + 0x08) = id;
    *(uint16_t *)(m + 0x16) = 2u;

    if (libs->osal_snd_msg(0x0061003cu, msg) != 0) {
        (void)libs->osal_free_msg(0x0061003cu, msg);
        (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
        return;
    }
    void *rep = NULL;
    if (libs->osal_rcv_tmo(reply_qid, &rep, 10000u) == 0 && rep) {
        (void)libs->osal_free_msg(reply_qid, rep);
    }
    (void)libs->osal_dyn_id(74u, 0u, (uintptr_t)reply_qid);
}

/* Exact pure-UIPC implementation of libsencore.so _Z20sen_control_cache_cpimj (0x13a30) */
static int og_sen_control_cache_cp(struct og_libs *libs, uint32_t dir, uint64_t cp_addr, uint32_t size) {
    void *msg = NULL;
    if (libs->osal_valloc(0x928a0770u, &msg, 0x150u, 1u) != 0 || !msg) return -1;
    uint8_t *m = (uint8_t *)msg;
    *(uint64_t *)(m + 0x18) = cp_addr;
    *(uint32_t *)(m + 0x20) = size;
    *(uint16_t *)(m + 0x26) = (dir != 0u) ? 1u : 0u;
    int rc = libs->osal_snd_sync(0x928a0770u, msg);
    int ok = (rc == 0 && m[1] == 1u);
    (void)libs->osal_free_msg(0x928a0770u, msg);
    return ok ? 0 : -1;
}

/* Exact pure-UIPC implementation of libsencore.so _Z18sen_control_dmm_cpiiPmj (0x13b14) */
static int og_sen_control_dmm_cp(struct og_libs *libs, uint32_t dir, uint8_t mode, uint64_t *addr, uint32_t size) {
    void *msg = NULL;
    if (libs->osal_valloc(0x928a0770u, &msg, 0x150u, 1u) != 0 || !msg) return -1;
    uint8_t *m = (uint8_t *)msg;
    m[0] = mode;
    *(uint64_t *)(m + 0x18) = *addr;
    *(uint32_t *)(m + 0x20) = size;
    *(uint16_t *)(m + 0x26) = (dir == 0u) ? 0x10u : 0x11u;
    int rc = libs->osal_snd_sync(0x928a0770u, msg);
    int ok = (rc == 0 && m[1] == 1u);
    if (ok && mode == 1u) {
        *addr = *(uint64_t *)(m + 0x10);
    }
    (void)libs->osal_free_msg(0x928a0770u, msg);
    return ok ? 0 : -1;
}

/* Exact implementation of libsencore.so sen_dma_transfer (0x13c24..0x13e5c) using /dev/pcidma */
static uint32_t og_sen_dma_transfer(struct og_libs *libs, uint32_t dir, uint64_t src, uint64_t dst, uint32_t size) {
    uint64_t cp_addr = (dir == 0u) ? src : dst;
    if (og_sen_control_cache_cp(libs, dir, cp_addr, size) != 0) return 1u;

    uint64_t mapped = cp_addr;
    int need_dmm_cp = (cp_addr >= 0xf0000000ULL && cp_addr <= 0xffffffffULL);
    if (need_dmm_cp) {
        if (og_sen_control_dmm_cp(libs, dir, 1u, &mapped, size) != 0) return 2u;
        if (dir == 0u) src = mapped;
        else           dst = mapped;
    }

    int fd = open("/dev/pcidma", O_RDWR);
    if (fd < 0) return 3u;

    struct {
        uint8_t  b0;
        uint8_t  b1;
        uint8_t  dir;
        uint8_t  b3;
        uint32_t size;
        uint64_t src;
        uint64_t dst;
    } req;
    memset(&req, 0, sizeof(req));
    req.b0   = 0u;
    req.b1   = 5u;
    req.dir  = (uint8_t)dir;
    req.size = size;
    req.src  = src;
    req.dst  = dst;

    int rc = ioctl(fd, 0x40185001UL, &req);
    close(fd);
    if (rc != 0) return 4u;

    if (cp_addr > 0xefffffffULL) {
        if (og_sen_control_dmm_cp(libs, dir, 8u, &mapped, size) != 0) return 5u;
    }
    return 0u;
}

/* Direct UIPC indicator send — exact match to libObj.so CIFInfraIndctr::SetState (0xc3e78 -> 0xc3cd4) */
static int indctr_set_led(struct og_libs *libs, uint32_t led_id, int on) {
    if (!libs->osal_valloc || !libs->osal_set_src || !libs->osal_snd_msg) return -1;
    void *msg = NULL;
    int rc = libs->osal_valloc(0x807e002fU, &msg, 36, 1);
    if (rc != 0 || !msg) return -2;
    libs->osal_set_src(msg, 0x807e0030U);
    uint32_t *m = (uint32_t *)msg;
    memset(m, 0, 36);
    m[0] = 1u;                 /* SetState cmd */
    m[1] = led_id;             /* 0x6a, 0x83, 0x67, 0xd2 */
    m[2] = 0u;
    m[3] = on ? 1u : 0u;       /* TState.on */
    m[4] = 0xffffffffu;        /* TState.ptn = -1 (wildcard, required by indctr.ko!) */
    m[5] = 0xffffffffu;        /* TState.kind = -1 (wildcard, required by indctr.ko!) */
    rc = libs->osal_snd_msg(0x807e002fU, msg);
    if (rc != 0 && libs->osal_free_msg) {
        libs->osal_free_msg(0x807e002fU, msg);
    }
    return rc;
}

static void tally_blink(struct og_libs *libs, uint32_t count, uint32_t on_ms, uint32_t off_ms) {
    static const uint32_t leds[4] = { 0x6a, 0x83, 0x67, 0xd2 };
    for (uint32_t k = 0; k < count; k++) {
        for (int i = 0; i < 4; i++) (void)indctr_set_led(libs, leds[i], 1);
        usleep(on_ms * 1000u);
        for (int i = 0; i < 4; i++) (void)indctr_set_led(libs, leds[i], 0);
        if (k + 1u < count) usleep(off_ms * 1000u);
    }
}

static int find_im_pid(void) {
    DIR *d = opendir("/proc");
    if (!d) return -1;
    struct dirent *de;
    int found = -1;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
        char path[64], comm[64];
        snprintf(path, sizeof(path), "/proc/%s/comm", de->d_name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) continue;
        ssize_t n = read(fd, comm, sizeof(comm) - 1);
        close(fd);
        if (n > 0) {
            comm[n] = '\0';
            if (strncmp(comm, "im.elf", 6) == 0 && (comm[6] == '\n' || comm[6] == '\0')) {
                found = atoi(de->d_name);
                break;
            }
        }
    }
    closedir(d);
    return found;
}

static int find_im_maps(struct og_im *im) {
    char path[64];
    snprintf(path, sizeof(path), "/proc/%d/maps", im->pid);
    FILE *fp = fopen(path, "r");
    if (!fp) return OG_ERR_MAPS;

    im->libmpr_base = 0;
    im->appfw_base  = 0;
    im->libobj_base = 0;
    char line[512];
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (!strstr(line, " 00000000 ")) continue;
        unsigned long long start = 0;
        if (sscanf(line, "%llx-", &start) != 1) continue;
        if (!im->libmpr_base && strstr(line, "libmpr.so")) im->libmpr_base = (uint64_t)start;
        if (!im->appfw_base  && strstr(line, "appFw.so"))  im->appfw_base  = (uint64_t)start;
        if (!im->libobj_base && strstr(line, "libObj.so")) im->libobj_base = (uint64_t)start;
        if (im->libmpr_base && im->appfw_base && im->libobj_base) break;
    }
    fclose(fp);
    return (im->libmpr_base && im->appfw_base && im->libobj_base) ? OG_OK : OG_ERR_MAPS;
}

static int im_read_u32(int fd_mem, uint64_t addr, uint32_t *out) {
    return (pread(fd_mem, out, 4, (off_t)addr) == 4) ? 0 : -1;
}

static int im_read_u64(int fd_mem, uint64_t addr, uint64_t *out) {
    return (pread(fd_mem, out, 8, (off_t)addr) == 8) ? 0 : -1;
}

/* Locate live C1 (0x000000a7) event-value address(es) inside im.elf's InfraInput subscriber list.
 * Verified in libObj.so 0xc8bb4 (g_InfraInput = +0x2cde48), 0xc9508 (head = [infra+0xf0]),
 * 0xc90e8..0xc9118 (count = [node+0x40], arr = [node+0x48], stride 0x50, key = [e+0x04], val = [e+0x14]).
 */
static int find_c1_addrs(int fd_mem, struct og_im *im) {
    im->c1_count = 0;
    uint64_t infra = 0;
    if (im_read_u64(fd_mem, im->libobj_base + FX3_LIBOBJ_INFRA_PTR_OFF, &infra) != 0 || infra < 0x10000ULL) {
        return 0;
    }
    uint64_t node = 0;
    if (im_read_u64(fd_mem, infra + 0xf0ULL, &node) != 0) return 0;

    for (int hop = 0; hop < 64 && node >= 0x10000ULL; hop++) {
        uint32_t cnt = 0;
        uint64_t arr = 0, next = 0;
        if (im_read_u64(fd_mem, node + 0x00ULL, &next) != 0) break;
        if (im_read_u32(fd_mem, node + 0x40ULL, &cnt)  != 0) break;
        if (im_read_u64(fd_mem, node + 0x48ULL, &arr)  != 0) break;
        if (cnt > 0 && cnt <= 4096 && arr >= 0x10000ULL) {
            /* Bulk-read key table entries in 32-entry (2560 B) chunks for speed */
            uint8_t chunk[32 * 0x50];
            uint32_t i = 0;
            while (i < cnt) {
                uint32_t take = cnt - i;
                if (take > 32) take = 32;
                ssize_t got = pread(fd_mem, chunk, take * 0x50u, (off_t)(arr + (uint64_t)i * 0x50ULL));
                if (got != (ssize_t)(take * 0x50u)) break;
                for (uint32_t j = 0; j < take; j++) {
                    uint32_t kc = load_le32(chunk + j * 0x50u + 0x04u);
                    if (kc == FX3_KEY_CUSTOM1 && im->c1_count < 8) {
                        im->c1_addrs[im->c1_count++] = arr + (uint64_t)(i + j) * 0x50ULL + 0x14ULL;
                    }
                }
                i += take;
            }
        }
        node = next;
    }
    return im->c1_count;
}

static int read_c1_pressed(int fd_mem, struct og_im *im) {
    if (im->c1_count == 0) {
        find_c1_addrs(fd_mem, im);
    }
    for (int i = 0; i < im->c1_count; i++) {
        uint32_t v = 0;
        if (im_read_u32(fd_mem, im->c1_addrs[i], &v) == 0 && (v == 1u || v == 2u)) {
            return 1;
        }
    }
    return 0;
}

static int ctx_open(struct og_ctx *ctx, struct og_libs *libs, struct og_im *im) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->libs = libs;
    ctx->im = im;
    ctx->fd_mem_sync = -1;
    ctx->fd_mem = -1;
    ctx->fd_im_mem = -1;

    ctx->dmm_phys = og_dmm_alloc(libs, FX3_DMM_BUF_SIZE, &ctx->dmm_id);
    if (ctx->dmm_phys < 0x400000000ULL || ctx->dmm_phys >= 0x500000000ULL) {
        return OG_ERR_DMM_ALLOC;
    }
    ctx->dmm_held = 1;

    ctx->fd_mem_sync = open("/dev/mem", O_RDWR | O_SYNC);
    if (ctx->fd_mem_sync < 0) return OG_ERR_OPEN;
    void *m = mmap(NULL, FX3_DMM_BUF_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED,
                   ctx->fd_mem_sync, (off_t)(ctx->dmm_phys & ~0xFFFULL));
    if (m == MAP_FAILED) return OG_ERR_MMAP;
    ctx->dmm_map = (uint8_t *)m + (ctx->dmm_phys & 0xFFFULL);

    ctx->fd_mem = open("/dev/mem", O_RDWR);
    if (ctx->fd_mem < 0) return OG_ERR_OPEN;

    char p[64];
    snprintf(p, sizeof(p), "/proc/%d/mem", im->pid);
    ctx->fd_im_mem = open(p, O_RDWR);
    if (ctx->fd_im_mem < 0) return OG_ERR_OPEN;
    return OG_OK;
}

static void ctx_close(struct og_ctx *ctx) {
    if (ctx->fd_im_mem >= 0) close(ctx->fd_im_mem);
    if (ctx->fd_mem >= 0) close(ctx->fd_mem);
    if (ctx->dmm_map) {
        munmap((void *)((uintptr_t)ctx->dmm_map & ~(uintptr_t)0xFFFULL), FX3_DMM_BUF_SIZE);
    }
    if (ctx->fd_mem_sync >= 0) close(ctx->fd_mem_sync);
    if (ctx->dmm_held && ctx->libs && ctx->libs->osal_dyn_id) {
        og_dmm_free(ctx->libs, ctx->dmm_id);
    }
    ctx->dmm_held = 0;
}

static int cp_read(struct og_ctx *ctx, uint32_t cp_addr, uint8_t *out, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        uint32_t cur = cp_addr + done;
        uint32_t line = cur & ~(FX3_DMA_LINE - 1u);
        uint32_t loff = cur - line;
        uint32_t chunk = FX3_DMA_LINE - loff;
        if (chunk > len - done) chunk = len - done;
        if (!ctx->cp_cache_valid || ctx->cp_cache_line != line) {
            if (og_sen_dma_transfer(ctx->libs, 0, (uint64_t)line, ctx->dmm_phys, FX3_DMA_LINE) != 0) {
                ctx->cp_cache_valid = 0;
                return OG_ERR_IO;
            }
            memcpy(ctx->cp_cache, ctx->dmm_map, FX3_DMA_LINE);
            ctx->cp_cache_line = line;
            ctx->cp_cache_valid = 1;
        }
        memcpy(out + done, ctx->cp_cache + loff, chunk);
        done += chunk;
    }
    return OG_OK;
}

static int cp_write(struct og_ctx *ctx, uint32_t cp_addr, const uint8_t *data, uint32_t len) {
    uint32_t done = 0;
    while (done < len) {
        uint32_t cur = cp_addr + done;
        uint32_t line = cur & ~(FX3_DMA_LINE - 1u);
        uint32_t loff = cur - line;
        uint32_t chunk = FX3_DMA_LINE - loff;
        if (chunk > len - done) chunk = len - done;
        if (og_sen_dma_transfer(ctx->libs, 0, (uint64_t)line, ctx->dmm_phys, FX3_DMA_LINE) != 0) {
            ctx->cp_cache_valid = 0;
            return OG_ERR_IO;
        }
        memcpy(ctx->dmm_map + loff, data + done, chunk);
        if (og_sen_dma_transfer(ctx->libs, 1, ctx->dmm_phys, (uint64_t)line, FX3_DMA_LINE) != 0) {
            ctx->cp_cache_valid = 0;
            return OG_ERR_IO;
        }
        ctx->cp_cache_valid = 0;
        done += chunk;
    }
    return OG_OK;
}

static int avcam_code_write_verify(struct og_ctx *ctx, uint32_t file_off, const uint8_t *data, uint32_t len) {
    if (len != 4u || (file_off & 3u) != 0u) return OG_ERR_IO;
    uint32_t l1ip = (uint32_t)(read_ctr_el0() >> 14) & 3u;
    if (l1ip < 2u) return OG_ERR_ICACHE;

    uint64_t page = (uint64_t)file_off & ~(FX3_PAGE_SIZE - 1ULL);
    uint64_t poff = (uint64_t)file_off - page;
    void *res = mmap(NULL, FX3_VIPT_ALIGN + FX3_PAGE_SIZE, PROT_NONE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (res == MAP_FAILED) return OG_ERR_MMAP;

    uint64_t want = (FX3_AVCAM_KVA + page) & (FX3_VIPT_ALIGN - 1ULL);
    uint64_t va = (uint64_t)(uintptr_t)res + ((want - (uint64_t)(uintptr_t)res) & (FX3_VIPT_ALIGN - 1ULL));
    void *m = mmap((void *)(uintptr_t)va, FX3_PAGE_SIZE, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_FIXED, ctx->fd_mem, (off_t)(FX3_AVCAM_PHYS_BASE + page));
    if (m == MAP_FAILED || (uint64_t)(uintptr_t)m != va) {
        munmap(res, FX3_VIPT_ALIGN + FX3_PAGE_SIZE);
        return OG_ERR_MMAP;
    }

    volatile uint32_t *slot = (volatile uint32_t *)((uintptr_t)m + (uintptr_t)poff);
    uint32_t word = load_le32(data);
    *slot = word;
    uint64_t addr_va = (uint64_t)(uintptr_t)slot;
    __asm__ volatile(
        "dc cvau, %0\n"
        "dsb ish\n"
        "ic ivau, %0\n"
        "dsb ish\n"
        "isb\n"
        :: "r"(addr_va) : "memory"
    );
    uint32_t rb = *slot;
    munmap(res, FX3_VIPT_ALIGN + FX3_PAGE_SIZE);
    if (rb != word) return OG_ERR_IO;

    uint8_t kv[4];
    ssize_t r = pread(ctx->fd_mem, kv, 4, (off_t)(FX3_AVCAM_PHYS_BASE + file_off));
    if (r != 4 || memcmp(kv, data, 4) != 0) return OG_ERR_IO;
    return OG_OK;
}

static int dom_read(struct og_ctx *ctx, uint8_t dom, uint32_t addr, uint8_t *out, uint32_t len) {
    if (dom == DOM_CP || dom == DOM_CP_STORED) {
        return cp_read(ctx, addr, out, len);
    } else if (dom == DOM_AVCAM || dom == DOM_AVCAM_CODE) {
        ssize_t r = pread(ctx->fd_mem, out, len, (off_t)(FX3_AVCAM_PHYS_BASE + addr));
        return (r == (ssize_t)len) ? OG_OK : OG_ERR_IO;
    } else if (dom == DOM_LIBMPR) {
        ssize_t r = pread(ctx->fd_im_mem, out, len, (off_t)(ctx->im->libmpr_base + addr));
        return (r == (ssize_t)len) ? OG_OK : OG_ERR_IO;
    }
    return OG_ERR_IO;
}

static int dom_write_verify(struct og_ctx *ctx, uint8_t dom, uint32_t addr, const uint8_t *data, uint32_t len) {
    if (dom == DOM_AVCAM_CODE) {
        return avcam_code_write_verify(ctx, addr, data, len);
    }
    int rc;
    if (dom == DOM_CP || dom == DOM_CP_STORED) {
        rc = cp_write(ctx, addr, data, len);
    } else if (dom == DOM_AVCAM) {
        uint64_t start = FX3_AVCAM_PHYS_BASE + (uint64_t)addr;
        uint64_t page = start & ~(FX3_PAGE_SIZE - 1ULL);
        uint64_t end_p = (start + (uint64_t)len + FX3_PAGE_SIZE - 1ULL) & ~(FX3_PAGE_SIZE - 1ULL);
        uint64_t map_len = end_p - page;
        void *m = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->fd_mem, (off_t)page);
        if (m == MAP_FAILED) return OG_ERR_MMAP;
        memcpy((uint8_t *)m + (start - page), data, len);
        __asm__ volatile("dsb ish" ::: "memory");
        munmap(m, map_len);
        rc = OG_OK;
    } else if (dom == DOM_LIBMPR) {
        ssize_t w = pwrite(ctx->fd_im_mem, data, len, (off_t)(ctx->im->libmpr_base + addr));
        rc = (w == (ssize_t)len) ? OG_OK : OG_ERR_IO;
    } else {
        return OG_ERR_IO;
    }
    if (rc != OG_OK) return rc;

    uint8_t check[64];
    rc = dom_read(ctx, dom, addr, check, len);
    if (rc != OG_OK) return rc;
    return (memcmp(check, data, len) == 0) ? OG_OK : OG_ERR_IO;
}

static uint8_t want_site_on(uint32_t target_mode, uint8_t grp) {
    if (target_mode == OG_MODE_OPEN_GATE_4K) return 1u;
    if (target_mode == OG_MODE_PLAYBACK_ONLY) return (grp == GRP_PB) ? 1u : 0u;
    return 0u;
}

static int reconcile(struct og_libs *libs, struct og_im *im, uint32_t target_mode) {
    if (target_mode >= OG_MODE_COUNT) return OG_ERR_BAD_MODE;

    struct og_ctx ctx;
    int rc = ctx_open(&ctx, libs, im);
    if (rc != OG_OK) { ctx_close(&ctx); return rc; }

    /* Safety gate: read im.elf appFw.so *sysmode directly. Refuse in Movie mode (3). */
    uint32_t sysmode = FX3_SYSMODE_MOVIE;
    if (im_read_u32(ctx.fd_im_mem, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) != 0 ||
        sysmode == FX3_SYSMODE_MOVIE) {
        ctx_close(&ctx);
        return OG_ERR_IN_MOVIE;
    }

    uint8_t cur[64];
    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        rc = dom_read(&ctx, g->dom, g->addr, cur, g->len);
        if (rc != OG_OK) { ctx_close(&ctx); return rc; }
        if (memcmp(cur, FX3_POOL + g->off, g->len) != 0) {
            ctx_close(&ctx);
            return OG_ERR_FOREIGN;
        }
    }

    for (uint32_t i = 0; i < FX3_SITE_COUNT; i++) {
        const struct fx3_site *s = &FX3_SITES[i];
        rc = dom_read(&ctx, s->dom, s->addr, cur, s->len);
        if (rc != OG_OK) { ctx_close(&ctx); return rc; }
        if (memcmp(cur, FX3_POOL + s->old_off, s->len) == 0) {
            g_start_state[i] = 0;
        } else if (memcmp(cur, FX3_POOL + s->new_off, s->len) == 0) {
            g_start_state[i] = 1;
        } else {
            ctx_close(&ctx);
            return OG_ERR_FOREIGN;
        }
    }

    uint32_t n_touched = 0;
    for (uint32_t i = 0; i < FX3_SITE_COUNT; i++) {
        const struct fx3_site *s = &FX3_SITES[i];
        uint8_t want = want_site_on(target_mode, s->grp);
        if (g_start_state[i] == want) continue;
        const uint8_t *bytes = FX3_POOL + (want ? s->new_off : s->old_off);
        rc = dom_write_verify(&ctx, s->dom, s->addr, bytes, s->len);
        if (rc != OG_OK) {
            for (int32_t k = (int32_t)n_touched - 1; k >= 0; k--) {
                uint16_t idx = g_touched[k];
                const struct fx3_site *rs = &FX3_SITES[idx];
                const uint8_t *rb = FX3_POOL + (g_start_state[idx] ? rs->new_off : rs->old_off);
                if (dom_write_verify(&ctx, rs->dom, rs->addr, rb, rs->len) != OG_OK) {
                    ctx_close(&ctx);
                    return OG_ERR_ROLLBACK_FAILED;
                }
            }
            ctx_close(&ctx);
            return rc;
        }
        g_touched[n_touched++] = (uint16_t)i;
    }

    ctx_close(&ctx);
    return OG_OK;
}

/* Optional user-replaceable 640x480 24-bit Windows BMP boot splash (OPENGATE_BOOT.BMP).
 * Checks any mounted SD card first, then /setting/OPENGATE_BOOT.BMP. If absent, does nothing.
 * Paints both GRM OSD front+back buffers (phys via /dev/mem O_SYNC + im.elf VA via /proc/pid/mem)
 * for ~2.5s (aborts/restores immediately if Movie mode is entered), then restores original OSD.
 */
static int load_bmp_rgba4444(const char *path, uint16_t *out_fb) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t hdr[54];
    if (read(fd, hdr, sizeof(hdr)) != (ssize_t)sizeof(hdr)) { close(fd); return -2; }
    if (hdr[0] != 'B' || hdr[1] != 'M') { close(fd); return -3; }

    uint32_t pix_off = load_le32(hdr + 10);
    int32_t  w_raw   = (int32_t)load_le32(hdr + 18);
    int32_t  h_raw   = (int32_t)load_le32(hdr + 22);
    uint16_t bpp     = (uint16_t)(hdr[28] | ((uint16_t)hdr[29] << 8));
    uint32_t comp    = load_le32(hdr + 30);
    int      topdown = (h_raw < 0);
    uint32_t w       = (w_raw > 0) ? (uint32_t)w_raw : 0u;
    uint32_t h       = (h_raw < 0) ? (uint32_t)(-h_raw) : (uint32_t)h_raw;

    if (bpp != 24u || comp != 0u || w == 0u || h == 0u || w > FX3_OSD_W || h > FX3_OSD_H) {
        close(fd);
        return -4;
    }

    /* Fill solid black opaque background (RGBA4444 = 0x000f) */
    for (uint32_t i = 0; i < FX3_OSD_PIXELS; i++) out_fb[i] = 0x000fu;

    uint32_t stride = ((w * 3u) + 3u) & ~3u;
    uint8_t row[FX3_OSD_W * 3u + 4u];
    uint32_t x0 = (FX3_OSD_W - w) / 2u;
    uint32_t y0 = (FX3_OSD_H - h) / 2u;

    if (lseek(fd, (off_t)pix_off, SEEK_SET) < 0) { close(fd); return -5; }
    for (uint32_t r = 0; r < h; r++) {
        uint32_t got = 0;
        while (got < stride) {
            ssize_t n = read(fd, row + got, stride - got);
            if (n <= 0) { close(fd); return -6; }
            got += (uint32_t)n;
        }
        uint32_t dy = y0 + (topdown ? r : (h - 1u - r));
        uint16_t *dst = out_fb + dy * FX3_OSD_W + x0;
        for (uint32_t x = 0; x < w; x++) {
            uint16_t b4 = (uint16_t)(row[x * 3u + 0u] >> 4);
            uint16_t g4 = (uint16_t)(row[x * 3u + 1u] >> 4);
            uint16_t r4 = (uint16_t)(row[x * 3u + 2u] >> 4);
            dst[x] = (uint16_t)((r4 << 12) | (g4 << 8) | (b4 << 4) | 0x000fu);
        }
    }
    close(fd);
    return 0;
}

static int load_rle_rgba4444(const char *path, uint16_t *out_fb) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    uint8_t hdr[8];
    if (read(fd, hdr, 8) != 8) { close(fd); return -2; }
    if (hdr[0] != 'O' || hdr[1] != 'G' || hdr[2] != 'B' || hdr[3] != '1') { close(fd); return -3; }
    uint32_t runs = load_le32(hdr + 4);
    if (runs == 0u || runs > FX3_OSD_PIXELS) { close(fd); return -4; }

    uint16_t buf[512]; /* 256 (cnt, val) pairs per read */
    uint32_t pos = 0, done = 0;
    while (done < runs && pos < FX3_OSD_PIXELS) {
        uint32_t take = runs - done;
        if (take > 256u) take = 256u;
        size_t need = (size_t)take * 4u;
        uint8_t *dst = (uint8_t *)buf;
        size_t got = 0;
        while (got < need) {
            ssize_t n = read(fd, dst + got, need - got);
            if (n <= 0) { close(fd); return -5; }
            got += (size_t)n;
        }
        for (uint32_t i = 0; i < take && pos < FX3_OSD_PIXELS; i++) {
            uint16_t cnt = buf[i * 2u];
            uint16_t val = buf[i * 2u + 1u];
            while (cnt-- > 0 && pos < FX3_OSD_PIXELS) out_fb[pos++] = val;
        }
        done += take;
    }
    close(fd);
    while (pos < FX3_OSD_PIXELS) out_fb[pos++] = 0x000fu;
    return 0;
}

static void dcache_clean_range(const void *ptr, size_t len) {
    uintptr_t p = (uintptr_t)ptr & ~(uintptr_t)63u;
    uintptr_t end = (uintptr_t)ptr + len;
    while (p < end) {
        __asm__ volatile("dc cvac, %0" :: "r"(p) : "memory");
        p += 64u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void *map_osd_phys(int mfd, uint64_t phys, uint16_t **out_fb, size_t *out_len) {
    if (phys < 0x400000000ULL || phys >= 0x500000000ULL) return NULL;
    uint64_t pbase = phys & ~0xFFFULL;
    uint64_t poff  = phys - pbase;
    size_t   mlen  = (size_t)((poff + FX3_OSD_BYTES + 0xFFFULL) & ~0xFFFULL);
    void *m = mmap(NULL, mlen, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, (off_t)pbase);
    if (m == MAP_FAILED) return NULL;
    *out_fb  = (uint16_t *)((uintptr_t)m + (uintptr_t)poff);
    *out_len = mlen;
    return m;
}

static void show_boot_splash(const struct og_im *im, int fd_im_ro) {
    char src_path[256];
    int mode = 0; /* 1 = RLE (/setting/opengate_boot.rle), 2 = BMP */
    if (file_exists("/setting/opengate_boot.rle")) {
        snprintf(src_path, sizeof(src_path), "/setting/opengate_boot.rle");
        mode = 1;
    } else if (find_sd_or_setting_file("OPENGATE_BOOT.BMP", src_path, sizeof(src_path))) {
        mode = 2;
    } else {
        snprintf(g_splash_diag, sizeof(g_splash_diag), "no_logo");
        return;
    }

    uint16_t *splash = (uint16_t *)malloc(FX3_OSD_BYTES);
    uint16_t *saved0 = (uint16_t *)malloc(FX3_OSD_BYTES);
    uint16_t *saved1 = (uint16_t *)malloc(FX3_OSD_BYTES);
    if (!splash || !saved0 || !saved1) {
        free(splash); free(saved0); free(saved1);
        snprintf(g_splash_diag, sizeof(g_splash_diag), "oom");
        return;
    }

    int lrc = (mode == 1) ? load_rle_rgba4444(src_path, splash) : load_bmp_rgba4444(src_path, splash);
    if (lrc != 0) {
        snprintf(g_splash_diag, sizeof(g_splash_diag), "bad_logo rc=%d path=%s", lrc, src_path);
        free(splash); free(saved0); free(saved1);
        return;
    }

    uint64_t grm = 0, scr = 0, sl0 = 0, sl1 = 0;
    uint64_t p0 = 0, p1 = 0;
    if (im->libobj_base &&
        im_read_u64(fd_im_ro, im->libobj_base + FX3_LIBOBJ_GRM_PTR_OFF, &grm) == 0 && grm >= 0x10000ULL &&
        im_read_u64(fd_im_ro, grm + 0x08ULL, &scr) == 0 && scr >= 0x10000ULL) {
        if (im_read_u64(fd_im_ro, scr + 0x60ULL, &sl0) == 0 && sl0 >= 0x10000ULL) {
            (void)im_read_u64(fd_im_ro, sl0 + 0x18ULL, &p0);
        }
        if (im_read_u64(fd_im_ro, scr + 0x68ULL, &sl1) == 0 && sl1 >= 0x10000ULL) {
            (void)im_read_u64(fd_im_ro, sl1 + 0x18ULL, &p1);
        }
    }

    /* Use cached /dev/mem (O_RDWR without O_SYNC) + explicit ARM64 dc cvac (~1.2 ms/frame vs 60 ms uncached!) */
    int mfd = open("/dev/mem", O_RDWR);

    uint16_t *fb0 = NULL, *fb1 = NULL;
    size_t len0 = 0, len1 = 0;
    void *m0 = (mfd >= 0) ? map_osd_phys(mfd, p0, &fb0, &len0) : NULL;
    void *m1 = (mfd >= 0 && p1 != p0) ? map_osd_phys(mfd, p1, &fb1, &len1) : NULL;

    if (fb0) memcpy(saved0, fb0, FX3_OSD_BYTES);
    if (fb1) memcpy(saved1, fb1, FX3_OSD_BYTES);

    if (fb0 || fb1) {
        /* Fast ~200 Hz cached memcpy + dc cvac for ~2.0s so im.elf's 30 Hz HUD redraw cannot flicker through */
        for (int t = 0; t < 400; t++) {
            if ((t & 7) == 0) {
                uint32_t sm = 0;
                if (im_read_u32(fd_im_ro, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sm) == 0 &&
                    sm == FX3_SYSMODE_MOVIE) {
                    break; /* user entered Movie mode: restore immediately */
                }
            }
            if (fb0) { memcpy(fb0, splash, FX3_OSD_BYTES); dcache_clean_range(fb0, FX3_OSD_BYTES); }
            if (fb1) { memcpy(fb1, splash, FX3_OSD_BYTES); dcache_clean_range(fb1, FX3_OSD_BYTES); }
            usleep(4000u);
        }
        /* Restore original OSD buffers cleanly */
        if (fb0) { memcpy(fb0, saved0, FX3_OSD_BYTES); dcache_clean_range(fb0, FX3_OSD_BYTES); }
        if (fb1) { memcpy(fb1, saved1, FX3_OSD_BYTES); dcache_clean_range(fb1, FX3_OSD_BYTES); }
        snprintf(g_splash_diag, sizeof(g_splash_diag),
                 "ok p0=0x%llx p1=0x%llx src=%s",
                 (unsigned long long)p0, (unsigned long long)p1, src_path);
    } else {
        snprintf(g_splash_diag, sizeof(g_splash_diag),
                 "no_fb p0=0x%llx p1=0x%llx", (unsigned long long)p0, (unsigned long long)p1);
    }

    if (m0) munmap(m0, len0);
    if (m1) munmap(m1, len1);
    if (mfd >= 0) close(mfd);
    free(splash); free(saved0); free(saved1);
}

/* Unicorn-verified (0x1df794 / 0x1df458 / 0x128438 AF frame-check PASS [1,1,1]) anamorphic
 * de-squeeze ratios for 3:2 Open Gate with Sony menu De-Squeeze OFF (keeps AF-C + Eye AF + IBIS active!).
 */
struct og_dsq_preset {
    uint8_t  num;
    uint8_t  den;
    uint16_t y43, h43;
    uint16_t y32, h32;
    const char *banner;
};

static const struct og_dsq_preset g_dsq_presets[OG_DSQ_COUNT] = {
    {  2u,  3u,  26u, 428u,   0u, 480u, "DE-SQUEEZE: OFF (3:2)"  }, /* exact S16 bytes */
    {  1u,  2u,  80u, 320u,  60u, 360u, "DE-SQUEEZE: 1.33X + AF" },
    {  4u,  9u,  98u, 283u,  80u, 320u, "DE-SQUEEZE: 1.50X + AF" },
    {  5u, 12u, 107u, 266u,  90u, 300u, "DE-SQUEEZE: 1.60X + AF" },
    { 40u, 99u, 111u, 258u,  95u, 290u, "DE-SQUEEZE: 1.65X + AF" },
    { 10u, 27u, 122u, 237u, 107u, 266u, "DE-SQUEEZE: 1.80X + AF" },
    {  1u,  3u, 134u, 213u, 120u, 240u, "DE-SQUEEZE: 2.00X + AF" },
};

static void dsq_load(uint32_t *out_idx) {
    *out_idx = 0u;
    int fd = open(OG_DSQ_PATH, O_RDONLY);
    if (fd < 0) return;
    struct og_persist rec;
    ssize_t r = read(fd, &rec, sizeof(rec));
    close(fd);
    if (r == (ssize_t)sizeof(rec) &&
        rec.magic == OG_DSQ_MAGIC &&
        rec.schema == 1u &&
        rec.inv_mode == ~rec.mode &&
        rec.mode < OG_DSQ_COUNT) {
        *out_idx = rec.mode;
    }
}

static int dsq_save(uint32_t idx) {
    if (idx >= OG_DSQ_COUNT) return OG_ERR_BAD_MODE;
    struct og_persist rec = { OG_DSQ_MAGIC, 1u, idx, ~idx };
    int fd = open(OG_DSQ_TMP, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return OG_ERR_PERSIST;
    ssize_t w = write(fd, &rec, sizeof(rec));
    int f = fsync(fd);
    close(fd);
    if (w != (ssize_t)sizeof(rec) || f != 0) { unlink(OG_DSQ_TMP); return OG_ERR_PERSIST; }
    if (rename(OG_DSQ_TMP, OG_DSQ_PATH) != 0) { unlink(OG_DSQ_TMP); return OG_ERR_PERSIST; }
    return OG_OK;
}

static int apply_desqueeze_ratio(struct og_libs *libs, struct og_im *im, uint32_t idx) {
    if (idx >= OG_DSQ_COUNT) return OG_ERR_BAD_MODE;
    struct og_ctx ctx;
    int rc = ctx_open(&ctx, libs, im);
    if (rc != OG_OK) { ctx_close(&ctx); return rc; }

    uint32_t sysmode = FX3_SYSMODE_MOVIE;
    if (im_read_u32(ctx.fd_im_mem, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) != 0 ||
        sysmode == FX3_SYSMODE_MOVIE) {
        ctx_close(&ctx);
        return OG_ERR_IN_MOVIE;
    }

    uint8_t cur[8];
    if (dom_read(&ctx, DOM_CP, 0x1df7b8u, cur, 8) != OG_OK ||
        cur[0] != 0x4fu || cur[1] != 0xf0u || cur[3] != 0x0eu ||
        cur[5] != 0x20u || cur[6] != 0x07u || cur[7] != 0xe0u) {
        ctx_close(&ctx);
        return OG_ERR_FOREIGN;
    }

    const struct og_dsq_preset *p = &g_dsq_presets[idx];
    uint8_t w_ratio[8] = { 0x4fu, 0xf0u, p->num, 0x0eu, p->den, 0x20u, 0x07u, 0xe0u };
    uint8_t r43[8] = {
        0u, 0u, (uint8_t)(p->y43 & 0xffu), (uint8_t)(p->y43 >> 8),
        0x80u, 0x02u, (uint8_t)(p->h43 & 0xffu), (uint8_t)(p->h43 >> 8)
    };
    uint8_t r32[8] = {
        0u, 0u, (uint8_t)(p->y32 & 0xffu), (uint8_t)(p->y32 >> 8),
        0x80u, 0x02u, (uint8_t)(p->h32 & 0xffu), (uint8_t)(p->h32 >> 8)
    };

    rc = dom_write_verify(&ctx, DOM_CP, 0x1df7b8u, w_ratio, 8);
    static const uint32_t tbls[3] = { 0xd2e510u, 0xd2e588u, 0xd2e600u };
    for (int t = 0; rc == OG_OK && t < 3; t++) {
        rc = dom_write_verify(&ctx, DOM_CP, tbls[t] + 0x18u, r43, 8);
        if (rc == OG_OK) rc = dom_write_verify(&ctx, DOM_CP, tbls[t] + 0x40u, r32, 8);
        if (rc == OG_OK) rc = dom_write_verify(&ctx, DOM_CP, tbls[t] + 0x68u, r43, 8);
    }
    ctx_close(&ctx);
    return rc;
}

/* Compact 5x7 uppercase bitmap font (only chars needed for clean OSD status pills) */
static const uint8_t *font5x7_glyph(char c) {
    static const struct { char ch; uint8_t rows[7]; } tbl[] = {
        {'A',{0x0e,0x11,0x11,0x1f,0x11,0x11,0x11}}, {'B',{0x1e,0x11,0x11,0x1e,0x11,0x11,0x1e}},
        {'C',{0x0e,0x11,0x10,0x10,0x10,0x11,0x0e}}, {'D',{0x1c,0x12,0x11,0x11,0x11,0x12,0x1c}},
        {'E',{0x1f,0x10,0x10,0x1e,0x10,0x10,0x1f}}, {'F',{0x1f,0x10,0x10,0x1e,0x10,0x10,0x10}},
        {'G',{0x0e,0x11,0x10,0x17,0x11,0x11,0x0f}}, {'K',{0x11,0x12,0x14,0x18,0x14,0x12,0x11}},
        {'N',{0x11,0x19,0x15,0x13,0x11,0x11,0x11}}, {'O',{0x0e,0x11,0x11,0x11,0x11,0x11,0x0e}},
        {'P',{0x1e,0x11,0x11,0x1e,0x10,0x10,0x10}}, {'Q',{0x0e,0x11,0x11,0x11,0x15,0x12,0x0d}},
        {'R',{0x1e,0x11,0x11,0x1e,0x14,0x12,0x11}}, {'S',{0x0f,0x10,0x10,0x0e,0x01,0x01,0x1e}},
        {'T',{0x1f,0x04,0x04,0x04,0x04,0x04,0x04}}, {'U',{0x11,0x11,0x11,0x11,0x11,0x11,0x0e}},
        {'X',{0x11,0x11,0x0a,0x04,0x0a,0x11,0x11}}, {'Z',{0x1f,0x01,0x02,0x04,0x08,0x10,0x1f}},
        {'0',{0x0e,0x11,0x13,0x15,0x19,0x11,0x0e}}, {'1',{0x04,0x0c,0x04,0x04,0x04,0x04,0x0e}},
        {'2',{0x0e,0x11,0x01,0x06,0x08,0x10,0x1f}}, {'3',{0x1e,0x01,0x01,0x0e,0x01,0x01,0x1e}},
        {'5',{0x1f,0x10,0x1e,0x01,0x01,0x11,0x0e}}, {'6',{0x06,0x08,0x10,0x1e,0x11,0x11,0x0e}},
        {'8',{0x0e,0x11,0x11,0x0e,0x11,0x11,0x0e}}, {'9',{0x0e,0x11,0x11,0x0f,0x01,0x02,0x0c}},
        {'.',{0x00,0x00,0x00,0x00,0x00,0x0c,0x0c}}, {':',{0x00,0x0c,0x0c,0x00,0x0c,0x0c,0x00}},
        {'-',{0x00,0x00,0x00,0x1f,0x00,0x00,0x00}}, {'+',{0x00,0x04,0x04,0x1f,0x04,0x04,0x00}},
        {'(',{0x02,0x04,0x08,0x08,0x08,0x04,0x02}}, {')',{0x08,0x04,0x02,0x02,0x02,0x04,0x08}},
        {' ',{0x00,0x00,0x00,0x00,0x00,0x00,0x00}},
    };
    if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (tbl[i].ch == c) return tbl[i].rows;
    }
    return tbl[sizeof(tbl) / sizeof(tbl[0]) - 1].rows;
}

/* Draw a crisp, flicker-free centered OSD toast pill (~1.0s) over the live 640x480 RGBA4444 OSD,
 * saving and restoring only the pill band (64 rows) cleanly. Aborts immediately on Movie mode.
 */
static void show_osd_pill(const struct og_im *im, int fd_im_ro, const char *text, uint16_t border_px, int ms) {
    uint64_t grm = 0, scr = 0, sl0 = 0, sl1 = 0, p0 = 0, p1 = 0;
    if (!im->libobj_base ||
        im_read_u64(fd_im_ro, im->libobj_base + FX3_LIBOBJ_GRM_PTR_OFF, &grm) != 0 || grm < 0x10000ULL ||
        im_read_u64(fd_im_ro, grm + 0x08ULL, &scr) != 0 || scr < 0x10000ULL) return;
    if (im_read_u64(fd_im_ro, scr + 0x60ULL, &sl0) == 0 && sl0 >= 0x10000ULL)
        (void)im_read_u64(fd_im_ro, sl0 + 0x18ULL, &p0);
    if (im_read_u64(fd_im_ro, scr + 0x68ULL, &sl1) == 0 && sl1 >= 0x10000ULL)
        (void)im_read_u64(fd_im_ro, sl1 + 0x18ULL, &p1);

    int mfd = open("/dev/mem", O_RDWR);
    if (mfd < 0) return;
    uint16_t *fb0 = NULL, *fb1 = NULL;
    size_t len0 = 0, len1 = 0;
    void *m0 = map_osd_phys(mfd, p0, &fb0, &len0);
    void *m1 = (p1 != p0) ? map_osd_phys(mfd, p1, &fb1, &len1) : NULL;
    if (!fb0 && !fb1) { close(mfd); return; }

    const uint32_t band_y = 208u, band_h = 64u;
    const uint32_t pill_x = 60u, pill_w = 520u;
    const size_t band_bytes = (size_t)band_h * FX3_OSD_W * 2u;
    uint16_t *saved0 = (uint16_t *)malloc(band_bytes);
    uint16_t *saved1 = (uint16_t *)malloc(band_bytes);
    uint16_t *band   = (uint16_t *)malloc(band_bytes);
    if (!saved0 || !saved1 || !band) {
        free(saved0); free(saved1); free(band);
        if (m0) munmap(m0, len0);
        if (m1) munmap(m1, len1);
        close(mfd);
        return;
    }

    if (fb0) memcpy(saved0, fb0 + band_y * FX3_OSD_W, band_bytes);
    if (fb1) memcpy(saved1, fb1 + band_y * FX3_OSD_W, band_bytes);
    memcpy(band, fb0 ? saved0 : saved1, band_bytes);

    /* Render pill background + 3px colored border */
    for (uint32_t y = 0; y < band_h; y++) {
        for (uint32_t x = pill_x; x < pill_x + pill_w; x++) {
            int is_bdr = (y < 3u || y >= band_h - 3u || x < pill_x + 3u || x >= pill_x + pill_w - 3u);
            band[y * FX3_OSD_W + x] = is_bdr ? border_px : 0x111eu;
        }
    }

    /* Render centered 3x-scaled 5x7 crisp white text */
    uint32_t tlen = (uint32_t)strlen(text);
    const uint32_t scale = 3u;
    const uint32_t adv = 6u * scale; /* 18 px per char */
    uint32_t total_w = (tlen > 0u) ? (tlen * adv - scale) : 0u;
    uint32_t tx0 = (total_w < pill_w) ? (pill_x + (pill_w - total_w) / 2u) : (pill_x + 8u);
    uint32_t ty0 = (band_h - 7u * scale) / 2u;
    for (uint32_t i = 0; i < tlen; i++) {
        const uint8_t *g = font5x7_glyph(text[i]);
        uint32_t cx = tx0 + i * adv;
        if (cx + 5u * scale >= pill_x + pill_w - 4u) break;
        for (uint32_t ry = 0; ry < 7u; ry++) {
            for (uint32_t rx = 0; rx < 5u; rx++) {
                if (g[ry] & (0x10u >> rx)) {
                    for (uint32_t sy = 0; sy < scale; sy++)
                        for (uint32_t sx = 0; sx < scale; sx++)
                            band[(ty0 + ry * scale + sy) * FX3_OSD_W + (cx + rx * scale + sx)] = 0xffffu;
                }
            }
        }
    }

    int iters = ms / 5;
    if (iters < 20) iters = 20;
    for (int t = 0; t < iters; t++) {
        if ((t & 7) == 0) {
            uint32_t sm = 0;
            if (im_read_u32(fd_im_ro, im->appfw_base + FX3_APPFW_SYSMODE_OFF, &sm) == 0 &&
                sm == FX3_SYSMODE_MOVIE) break;
        }
        if (fb0) { memcpy(fb0 + band_y * FX3_OSD_W, band, band_bytes); dcache_clean_range(fb0 + band_y * FX3_OSD_W, band_bytes); }
        if (fb1) { memcpy(fb1 + band_y * FX3_OSD_W, band, band_bytes); dcache_clean_range(fb1 + band_y * FX3_OSD_W, band_bytes); }
        usleep(5000u);
    }

    if (fb0) { memcpy(fb0 + band_y * FX3_OSD_W, saved0, band_bytes); dcache_clean_range(fb0 + band_y * FX3_OSD_W, band_bytes); }
    if (fb1) { memcpy(fb1 + band_y * FX3_OSD_W, saved1, band_bytes); dcache_clean_range(fb1 + band_y * FX3_OSD_W, band_bytes); }

    free(saved0); free(saved1); free(band);
    if (m0) munmap(m0, len0);
    if (m1) munmap(m1, len1);
    close(mfd);
}

static void write_status_file(const struct og_im *im, uint32_t sysmode, int c1_val, const char *note) {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "%s.tmp", OG_STATUS_PATH);
    FILE *fp = fopen(tmp, "w");
    if (!fp) return;
    fprintf(fp,
        "pid=%d im_pid=%d applied=%d cur_mode=%u want_mode=%u dsq=%u(%s) last_rc=%d\n"
        "sysmode=%u c1_count=%d c1_addr0=0x%llx c1_val=%d toggles=%u applies=%u\n"
        "libmpr=0x%llx appfw=0x%llx libobj=0x%llx\n"
        "splash=%s\n"
        "note=%s\n",
        (int)getpid(), im->pid, g_applied_once, g_cur_mode, g_want_mode, g_dsq_idx,
        g_dsq_presets[g_dsq_idx < OG_DSQ_COUNT ? g_dsq_idx : 0u].banner, g_last_rc,
        sysmode, im->c1_count, (unsigned long long)(im->c1_count > 0 ? im->c1_addrs[0] : 0ULL),
        c1_val, g_toggle_count, g_apply_count,
        (unsigned long long)im->libmpr_base, (unsigned long long)im->appfw_base,
        (unsigned long long)im->libobj_base, g_splash_diag, note ? note : "");
    fclose(fp);
    (void)rename(tmp, OG_STATUS_PATH);
}

/* Read-only live verification of all 7 hardware subsystems (0 memory/flash writes). */
static int run_self_check(void) {
    FILE *fp = fopen(OG_SELFCHECK_PATH, "w");
    if (!fp) return 10;
    fprintf(fp, "opengated self-check start pid=%d euid=%u\n", (int)getpid(), (unsigned)geteuid());

    struct og_libs libs;
    int rc = load_sony_libs(&libs);
    fprintf(fp, "1_libs: rc=%d osal_valloc=%p osal_snd_sync=%p osal_dyn_id=%p\n",
            rc, (void *)libs.osal_valloc, (void *)libs.osal_snd_sync, (void *)libs.osal_dyn_id);
    if (rc != OG_OK) { fclose(fp); return 11; }

    struct og_im im;
    memset(&im, 0, sizeof(im));
    im.pid = find_im_pid();
    fprintf(fp, "2_im_pid: %d\n", im.pid);
    if (im.pid <= 0) { fclose(fp); return 12; }

    rc = find_im_maps(&im);
    fprintf(fp, "3_im_maps: rc=%d libmpr=0x%llx appfw=0x%llx libobj=0x%llx\n",
            rc, (unsigned long long)im.libmpr_base,
            (unsigned long long)im.appfw_base, (unsigned long long)im.libobj_base);
    if (rc != OG_OK) { fclose(fp); return 13; }

    struct og_ctx ctx;
    rc = ctx_open(&ctx, &libs, &im);
    fprintf(fp, "4_ctx_open: rc=%d dmm_phys=0x%llx\n", rc, (unsigned long long)ctx.dmm_phys);
    if (rc != OG_OK) { ctx_close(&ctx); fclose(fp); return 14; }

    uint32_t sysmode = 0xdeadbeefu;
    int sm_ok = (im_read_u32(ctx.fd_im_mem, im.appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) == 0);
    int c1_n = find_c1_addrs(ctx.fd_im_mem, &im);
    uint32_t c1_v0 = 0xdeadbeefu;
    if (c1_n > 0) (void)im_read_u32(ctx.fd_im_mem, im.c1_addrs[0], &c1_v0);
    fprintf(fp, "5_im_state: sm_ok=%d sysmode=%u c1_count=%d c1_addr0=0x%llx c1_val0=%u\n",
            sm_ok, sysmode, c1_n,
            (unsigned long long)(c1_n > 0 ? im.c1_addrs[0] : 0ULL), c1_v0);

    /* Verify ALL 38 guards across cpapp-b.bin, av-cam.bin, and libmpr.so (read-only!) */
    uint8_t cur[64];
    int g_ok = 0, g_fail = 0;
    for (uint32_t i = 0; i < FX3_GUARD_COUNT; i++) {
        const struct fx3_guard *g = &FX3_GUARDS[i];
        int r = dom_read(&ctx, g->dom, g->addr, cur, g->len);
        if (r == OG_OK && memcmp(cur, FX3_POOL + g->off, g->len) == 0) g_ok++;
        else g_fail++;
    }
    fprintf(fp, "6_guards: ok=%d/%u fail=%d\n", g_ok, (unsigned)FX3_GUARD_COUNT, g_fail);

    /* Quick 1-pulse Tally LED test (0x6a ON 120ms -> OFF) */
    int led_rc = indctr_set_led(&libs, 0x6a, 1);
    usleep(120000);
    (void)indctr_set_led(&libs, 0x6a, 0);
    fprintf(fp, "7_tally_uipc: rc=%d\n", led_rc);

    ctx_close(&ctx);
    int pass = (sm_ok && c1_n > 0 && g_fail == 0 && g_ok == (int)FX3_GUARD_COUNT && led_rc == 0);
    fprintf(fp, "SELF_CHECK_PASS=%d\n", pass);
    fclose(fp);
    return pass ? 0 : 15;
}

static void daemonize(void) {
    pid_t p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);
    (void)setsid();
    p = fork();
    if (p < 0) _exit(1);
    if (p > 0) _exit(0);
    (void)chdir("/");
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
        (void)dup2(devnull, 0);
        (void)dup2(devnull, 1);
        (void)dup2(devnull, 2);
        if (devnull > 2) close(devnull);
    }
}

int main(int argc, char **argv) {
    if (argc >= 2 && strcmp(argv[1], "--self-check") == 0) {
        return run_self_check();
    }

    int from_fserr = (argc >= 2 && strcmp(argv[1], "--from-fserr") == 0);
    if (from_fserr) {
        daemonize();
    }

    /* Single-instance lock (fserr.sh fires twice per wake: /tmp @ 292ms and /log @ 364ms) */
    int lock_fd = open(OG_LOCK_PATH, O_CREAT | O_RDWR, 0600);
    if (lock_fd < 0) return 1;
    if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        return 0; /* already running */
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGHUP, SIG_IGN);

    /* Wait briefly for post-hibernation resume to finish settling */
    if (from_fserr) usleep(1000000);

    /* Drop stale nflasha5 dentry/inode cache once on wake so /usr reflects on-disk files cleanly */
    {
        int dcfd = open("/proc/sys/vm/drop_caches", O_WRONLY);
        if (dcfd >= 0) { (void)write(dcfd, "3\n", 2); close(dcfd); }
    }

    struct og_libs libs;
    for (int tries = 0; tries < 50; tries++) {
        if (load_sony_libs(&libs) == OG_OK) break;
        usleep(200000);
    }
    if (!libs.osal_valloc || !libs.osal_dyn_id) return 2;

    struct og_im im;
    memset(&im, 0, sizeof(im));
    for (int tries = 0; tries < 100; tries++) {
        im.pid = find_im_pid();
        if (im.pid > 0 && find_im_maps(&im) == OG_OK) break;
        usleep(200000);
    }
    if (im.pid <= 0 || !im.libmpr_base) return 3;

    char mem_path[64];
    snprintf(mem_path, sizeof(mem_path), "/proc/%d/mem", im.pid);
    int fd_im_ro = open(mem_path, O_RDONLY);
    if (fd_im_ro < 0) return 4;
    int fd_devmem_ro = open("/dev/mem", O_RDONLY);

    /* Determine desired boot mode (SD override > /setting/open_gate.dat > OPEN_GATE_4K) */
    uint32_t boot_mode = OG_MODE_OPEN_GATE_4K;
    int has_override = check_override(&boot_mode);
    if (!has_override) {
        persist_load(&boot_mode);
    }
    dsq_load(&g_dsq_idx);
    g_want_mode = boot_mode;
    write_status_file(&im, 99, 0, "boot_ready");

    uint32_t hold_ticks = 0;
    int toggled_while_held = 0;
    uint32_t tick = 0;

    for (;;) {
        uint32_t sysmode = FX3_SYSMODE_MOVIE;
        if (im_read_u32(fd_im_ro, im.appfw_base + FX3_APPFW_SYSMODE_OFF, &sysmode) != 0) {
            /* im.elf restarted? re-acquire */
            close(fd_im_ro);
            usleep(500000);
            im.pid = find_im_pid();
            if (im.pid > 0 && find_im_maps(&im) == OG_OK) {
                im.c1_count = 0;
                snprintf(mem_path, sizeof(mem_path), "/proc/%d/mem", im.pid);
                fd_im_ro = open(mem_path, O_RDONLY);
            }
            if (fd_im_ro < 0) { usleep(500000); continue; }
            continue;
        }

        /* Re-check SD overrides every 2s so inserting an OPENGATE.OFF card takes effect cleanly */
        if ((tick % 20u) == 0u) {
            uint32_t ov = 0;
            if (check_override(&ov)) {
                has_override = 1;
                if (ov != g_want_mode) {
                    g_want_mode = ov;
                    g_applied_once = 0;
                }
            }
        }

        /* Track if Movie mode actually ran while in Stock 16:9 (warm 16:9 Movie buffers) */
        if (sysmode == FX3_SYSMODE_MOVIE && g_applied_once && g_cur_mode == OG_MODE_PLAYBACK_ONLY) {
            g_movie_in_pb = 1;
        }

        /* Every 1s (in ANY mode!), check av-cam.bin sentinel (0xbf8e70):
         * if Sony reloaded av-cam.bin to stock (0x08701000) after warm wake/suspend, mark
         * g_applied_once = 0 immediately so we re-apply as soon as camera is not in Movie mode! */
        if (g_applied_once && (tick % 10u) == 0u) {
            if (fd_devmem_ro >= 0) {
                uint32_t sw = 0;
                if (pread(fd_devmem_ro, &sw, 4, (off_t)(FX3_AVCAM_PHYS_BASE + FX3_AVCAM_SENTINEL_OFF)) == 4 &&
                    sw == FX3_AVCAM_SENTINEL_STOCK) {
                    im.c1_count = 0;       /* force fresh InfraInput lookup after warm wake! */
                    g_movie_in_pb = 0;     /* Movie pipeline is fresh after wake! */
                    g_splash_shown = 0;    /* allow boot splash again on fresh wake! */
                    if (g_want_mode != OG_MODE_OFF) {
                        g_applied_once = 0;
                    }
                }
            }
        }

        /* Also refresh InfraInput C1 address every 2s when idle in Photo mode so it can never go stale */
        if (sysmode != FX3_SYSMODE_MOVIE && hold_ticks == 0 && (tick % 20u) == 0u) {
            find_c1_addrs(fd_im_ro, &im);
        }

        /* Initial / pending mode apply whenever NOT in Movie mode */
        if (!g_applied_once && sysmode != FX3_SYSMODE_MOVIE) {
            if (g_dsq_idx != 0u) (void)apply_desqueeze_ratio(&libs, &im, 0u); /* normalize S16 before reconcile */
            int rc = reconcile(&libs, &im, g_want_mode);
            g_last_rc = rc;
            if (rc == OG_OK) {
                g_cur_mode = g_want_mode;
                g_applied_once = 1;
                g_movie_in_pb = 0;
                g_apply_count++;
                if (g_cur_mode == OG_MODE_OPEN_GATE_4K && g_dsq_idx != 0u) {
                    (void)apply_desqueeze_ratio(&libs, &im, g_dsq_idx);
                }
                find_c1_addrs(fd_im_ro, &im);
                write_status_file(&im, sysmode, 0, "applied_boot");
                if (g_cur_mode == OG_MODE_OPEN_GATE_4K) {
                    tally_blink(&libs, 2, 120, 120); /* 2 quick blinks = Open Gate 4K ON */
                } else if (g_cur_mode == OG_MODE_PLAYBACK_ONLY) {
                    tally_blink(&libs, 1, 450, 0);   /* 1 long blink = Stock 16:9 + 3:2 PB */
                }
                if (!g_splash_shown) {
                    g_splash_shown = 1;
                    show_boot_splash(&im, fd_im_ro);
                    write_status_file(&im, sysmode, 0, "applied_boot_splash");
                }
            } else {
                write_status_file(&im, sysmode, 0, "apply_retry");
                usleep(500000);
            }
        }

        /* Poll live C1 (0x00000066) button in Photo mode:
         *   - Short tap (100ms..500ms, released) while Open Gate active -> cycle De-Squeeze + AF + IBIS ratio live!
         *   - Long hold (>= 1.5s) -> toggle Open Gate 3:2 <-> Stock 16:9 (+ 3:2 PB)
         */
        int c1_down = 0;
        if (!has_override && sysmode != FX3_SYSMODE_MOVIE) {
            c1_down = read_c1_pressed(fd_im_ro, &im);
            if (c1_down) {
                if (!toggled_while_held) {
                    hold_ticks++;
                    if (hold_ticks >= OG_C1_HOLD_TICKS) {
                        uint32_t next_mode = (g_want_mode == OG_MODE_OPEN_GATE_4K)
                                             ? OG_MODE_PLAYBACK_ONLY
                                             : OG_MODE_OPEN_GATE_4K;
                        if (next_mode == OG_MODE_OPEN_GATE_4K && g_movie_in_pb) {
                            g_want_mode = OG_MODE_OPEN_GATE_4K;
                            g_toggle_count++;
                            (void)persist_save(OG_MODE_OPEN_GATE_4K);
                            write_status_file(&im, sysmode, 1, "c1_saved_reboot_for_og");
                            tally_blink(&libs, 3, 100, 100);
                            show_osd_pill(&im, fd_im_ro, "REBOOT FOR 3:2", 0xf33fu, 1100);
                        } else {
                            if (g_cur_mode == OG_MODE_OPEN_GATE_4K && g_dsq_idx != 0u) {
                                (void)apply_desqueeze_ratio(&libs, &im, 0u); /* restore S16 2/3 before reconcile */
                            }
                            int rc = reconcile(&libs, &im, next_mode);
                            g_last_rc = rc;
                            if (rc == OG_OK) {
                                g_cur_mode = next_mode;
                                g_want_mode = next_mode;
                                g_applied_once = 1;
                                g_toggle_count++;
                                g_apply_count++;
                                if (next_mode == OG_MODE_OPEN_GATE_4K && g_dsq_idx != 0u) {
                                    (void)apply_desqueeze_ratio(&libs, &im, g_dsq_idx);
                                }
                                (void)persist_save(next_mode);
                                write_status_file(&im, sysmode, 1, "c1_toggled");
                                if (next_mode == OG_MODE_OPEN_GATE_4K) {
                                    tally_blink(&libs, 2, 120, 120);
                                    show_osd_pill(&im, fd_im_ro, "OPEN GATE 3:2 ON", 0x3f6fu, 1100);
                                } else {
                                    tally_blink(&libs, 1, 450, 0);
                                    show_osd_pill(&im, fd_im_ro, "STOCK 16:9 + 3:2 PB", 0x49ffu, 1100);
                                }
                            } else {
                                write_status_file(&im, sysmode, 1, "c1_toggle_err");
                            }
                        }
                        toggled_while_held = 1;
                        hold_ticks = 0;
                    }
                }
            } else {
                /* Released C1: short tap (1..5 ticks = 100..500ms) cycles De-Squeeze + AF + IBIS ratio live! */
                if (!toggled_while_held && hold_ticks >= 1u && hold_ticks <= 5u &&
                    g_applied_once && g_cur_mode == OG_MODE_OPEN_GATE_4K) {
                    uint32_t next_dsq = (g_dsq_idx + 1u) % OG_DSQ_COUNT;
                    int drc = apply_desqueeze_ratio(&libs, &im, next_dsq);
                    if (drc == OG_OK) {
                        g_dsq_idx = next_dsq;
                        (void)dsq_save(g_dsq_idx);
                        write_status_file(&im, sysmode, 0, "c1_dsq_cycled");
                        show_osd_pill(&im, fd_im_ro, g_dsq_presets[g_dsq_idx].banner,
                                      (g_dsq_idx == 0u) ? 0xaaafu : 0xfb3fu, 1000);
                    }
                }
                hold_ticks = 0;
                toggled_while_held = 0;
            }
        } else {
            hold_ticks = 0;
            toggled_while_held = 0;
        }

        if ((tick % 50u) == 0u) {
            write_status_file(&im, sysmode, c1_down, "running");
        }
        tick++;
        usleep(OG_POLL_US);
    }
    return 0;
}
