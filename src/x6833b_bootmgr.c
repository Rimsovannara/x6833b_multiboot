/*
 * X6833B MultiBoot Manager v1.0 — First-Stage DRM/KMS + dm-linear Boot Menu
 * Target: Infinix Note 30 (X6833B / MediaTek Helio G99 MT6789 / Linux 5.10.209)
 *
 * Chains cleanly inside boot_b.img ramdisk:
 *   /init (KernelSU ksuinit) -> /init.real (x6833b_bootmgr) -> /init.android (first_stage_init)
 *
 * Features:
 *   - Loads /lib/modules/modules.load in order (UFS, DRM display, backlight, keys)
 *   - Scans GPT partition "multiboot" (ext4) for /roms/<id>/rom.cfg secondary ROMs
 *   - Renders crisp 1080x2460 DRM/KMS boot menu (Volume Up/Down + Power, 5s timeout)
 *   - Primary ROM: passes straight through to /init.android (100% stock super + encrypted userdata)
 *   - Secondary ROMs: maps system/product/system_ext/metadata/userdata images via FS_IOC_FIEMAP +
 *     kernel dm-linear (/dev/mapper/control) at native UFS 2.2 speed, prepares /metadata/gsi/dsu/booted
 *     (immutable) + lp_names=userdata_gsi, rewrites /first_stage_ramdisk/fstab.mt6789 in RAM,
 *     unmounts multiboot, drops DRM master, and execs /init.android.
 *   - Built-in Recovery & Fastboot reboot entries + fail-safe fallthrough to Primary ROM.
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <linux/dm-ioctl.h>
#include <linux/fiemap.h>
#include <linux/fs.h>
#include <linux/input.h>
#include <linux/reboot.h>
#include <time.h>
#include <unistd.h>

#include <drm/drm.h>
#include <drm/drm_mode.h>

#include "font8x8.h"

#define NEXT_INIT_PATH "/init.android"
#define FSTAB_PATH "/first_stage_ramdisk/fstab.mt6789"
#define MODULES_DIR "/lib/modules"
#define MODULES_LOAD "/lib/modules/modules.load"
#define MB_MNT "/mnt/mb"
#define MB_META_MNT "/mnt/mb_meta"
#define MAX_ROMS 16
#define MAX_INPUT_FDS 16
#define TIMEOUT_SEC 5

/* Colors (0x00RRGGBB) */
#define COL_BG        0x0D1117
#define COL_CARD      0x161B22
#define COL_BORDER    0x30363D
#define COL_ACCENT    0x2F81F7
#define COL_SEL_BG    0x1F3A5F
#define COL_TEXT      0xF0F6FC
#define COL_MUTED     0x8B949E
#define COL_GREEN     0x3FB950
#define COL_ORANGE    0xD29922

static int kmsg_fd = -1;
static char bootlog_buf[8192];
static size_t bootlog_len = 0;
static char active_slot_label[16] = "A/B";

static void klog(const char *fmt, ...) {
    char buf[512];
    int n = snprintf(buf, sizeof(buf), "X6833B_BOOTMGR: ");
    va_list ap;
    va_start(ap, fmt);
    n += vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
    va_end(ap);
    if (n > 0 && n < (int)sizeof(buf) - 1 && buf[n - 1] != '\n') {
        buf[n++] = '\n';
        buf[n] = '\0';
    }
    if (n > 0 && bootlog_len + (size_t)n < sizeof(bootlog_buf) - 1) {
        memcpy(bootlog_buf + bootlog_len, buf, (size_t)n);
        bootlog_len += (size_t)n;
        bootlog_buf[bootlog_len] = '\0';
    }
    if (kmsg_fd < 0) {
        kmsg_fd = open("/dev/kmsg", O_WRONLY | O_CLOEXEC);
    }
    if (kmsg_fd >= 0) {
        ssize_t ignored = write(kmsg_fd, buf, (size_t)n);
        (void)ignored;
    }
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void msleep(int ms) {
    struct timespec ts = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}

static void mkdir_p(const char *path, mode_t mode) {
    char tmp[256];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, mode);
            *p = '/';
        }
    }
    mkdir(tmp, mode);
}

static void write_str_file(const char *path, const char *val) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd >= 0) {
        ssize_t ignored = write(fd, val, strlen(val));
        (void)ignored;
        close(fd);
    }
}

/* -------------------------------------------------------------------------
 * Kernel module loader (/lib/modules/modules.dep + multi-pass modules.load)
 * Resolves out-of-order dependencies (e.g. blocktag -> ufs, clkbuf/mtk_sync -> drm)
 * ------------------------------------------------------------------------- */
static int try_insmod_file(const char *rel_or_base) {
    char path[512];
    if (rel_or_base[0] == '/') {
        snprintf(path, sizeof(path), "%.255s", rel_or_base);
    } else {
        snprintf(path, sizeof(path), "%s/%.255s", MODULES_DIR, rel_or_base);
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        const char *slash = strrchr(rel_or_base, '/');
        if (slash) {
            snprintf(path, sizeof(path), "%s/%.255s", MODULES_DIR, slash + 1);
            fd = open(path, O_RDONLY | O_CLOEXEC);
        }
        if (fd < 0) return -1;
    }
    long ret = syscall(SYS_finit_module, fd, "", 0);
    int err = errno;
    close(fd);
    if (ret == 0) return 1;        /* newly loaded */
    if (err == EEXIST) return 0;   /* already loaded */
    return -1;                     /* unmet dep or non-fatal hw mismatch */
}

/* -------------------------------------------------------------------------
 * 1-Pass Dependency-Ordered Kernel Module Loader (modules.dep DFS + modules.load)
 * Loads dependencies before dependents in a single pass, eliminating 8x retry waste!
 * ------------------------------------------------------------------------- */
#define MAX_MODS 320
#define MAX_DEPS 16

struct mod_node {
    char name[96];
    int deps[MAX_DEPS];
    int ndep;
    uint8_t state; /* 0=unvisited, 1=visiting, 2=done, 3=failed */
};

static struct mod_node mod_graph[MAX_MODS];
static int mod_graph_cnt = 0;

static int mod_find_or_add(const char *raw) {
    const char *bn = strrchr(raw, '/');
    bn = bn ? bn + 1 : raw;
    if (!*bn) return -1;
    for (int i = 0; i < mod_graph_cnt; i++) {
        if (strcmp(mod_graph[i].name, bn) == 0) return i;
    }
    if (mod_graph_cnt >= MAX_MODS) return -1;
    int idx = mod_graph_cnt++;
    memset(&mod_graph[idx], 0, sizeof(mod_graph[idx]));
    snprintf(mod_graph[idx].name, sizeof(mod_graph[idx].name), "%.95s", bn);
    return idx;
}

static int mod_loaded_cnt = 0;

static void mod_load_dfs(int idx) {
    if (idx < 0 || idx >= mod_graph_cnt) return;
    if (mod_graph[idx].state != 0) return;
    mod_graph[idx].state = 1; /* visiting (cycle guard) */
    for (int d = 0; d < mod_graph[idx].ndep; d++) {
        mod_load_dfs(mod_graph[idx].deps[d]);
    }
    int r = try_insmod_file(mod_graph[idx].name);
    if (r == 1) {
        mod_loaded_cnt++;
        mod_graph[idx].state = 2;
    } else if (r == 0) {
        mod_graph[idx].state = 2;
    } else {
        mod_graph[idx].state = 3;
    }
}

static void load_kernel_modules(void) {
    uint64_t t0 = now_ms();
    mod_graph_cnt = 0;
    mod_loaded_cnt = 0;

    /* 1. Build dependency graph from modules.dep */
    FILE *df = fopen(MODULES_DIR "/modules.dep", "r");
    char line[512];
    if (df) {
        while (fgets(line, sizeof(line), df)) {
            char *colon = strchr(line, ':');
            if (!colon) continue;
            *colon = '\0';
            char *lhs = line;
            while (*lhs == ' ' || *lhs == '\t') lhs++;
            int m_idx = mod_find_or_add(lhs);
            if (m_idx < 0) continue;
            char *p = colon + 1;
            char *tok;
            while ((tok = strtok(p, " \t\r\n")) != NULL) {
                p = NULL;
                int d_idx = mod_find_or_add(tok);
                if (d_idx >= 0 && mod_graph[m_idx].ndep < MAX_DEPS) {
                    mod_graph[m_idx].deps[mod_graph[m_idx].ndep++] = d_idx;
                }
            }
        }
        fclose(df);
    }

    /* 2. Collect ordered target list from modules.load + reboot-mode drivers */
    int targets[MAX_MODS];
    int ntargets = 0;
    FILE *f = fopen(MODULES_LOAD, "r");
    if (!f) {
        klog("modules.load not found (%s)", strerror(errno));
        return;
    }
    while (fgets(line, sizeof(line), f) && ntargets < MAX_MODS) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        char *e = s + strlen(s);
        while (e > s && (e[-1] == '\n' || e[-1] == '\r' || e[-1] == ' ' || e[-1] == '\t')) *--e = '\0';
        if (!*s || *s == '#') continue;
        int idx = mod_find_or_add(s);
        if (idx >= 0) targets[ntargets++] = idx;
    }
    fclose(f);

    const char *extra_mods[] = { "reboot-mode.ko", "syscon-reboot-mode.ko" };
    for (size_t e = 0; e < sizeof(extra_mods) / sizeof(extra_mods[0]); e++) {
        int idx = mod_find_or_add(extra_mods[e]);
        if (idx >= 0 && ntargets < MAX_MODS) targets[ntargets++] = idx;
    }

    /* 3. Single DFS pass loads every dependency before its consumer */
    for (int i = 0; i < ntargets; i++) {
        mod_load_dfs(targets[i]);
    }

    /* 4. Quick softdep passes ONLY over modules that failed DFS (never re-scans loaded ones) */
    int retry_ok = 0;
    for (int pass = 0; pass < 6; pass++) {
        int pass_ok = 0;
        for (int i = 0; i < mod_graph_cnt; i++) {
            if (mod_graph[i].state == 3) {
                int r = try_insmod_file(mod_graph[i].name);
                if (r >= 0) {
                    if (r == 1) mod_loaded_cnt++;
                    mod_graph[i].state = 2;
                    pass_ok++;
                    retry_ok++;
                }
            }
        }
        if (pass_ok == 0) break;
    }

    int failed = 0;
    for (int i = 0; i < mod_graph_cnt; i++) {
        if (mod_graph[i].state == 3) failed++;
    }
    klog("modules: loaded=%d retry_ok=%d skipped=%d in %llu ms",
         mod_loaded_cnt, retry_ok, failed, (unsigned long long)(now_ms() - t0));
}

/* -------------------------------------------------------------------------
 * GPT partition lookup via /sys/class/block/<dev>/uevent PARTNAME=<name>
 * ------------------------------------------------------------------------- */
static int find_partition_by_name(const char *partname, char *dev_out, size_t dev_sz,
                                  unsigned int *maj_out, unsigned int *min_out) {
    DIR *d = opendir("/sys/class/block");
    if (!d) return -1;
    struct dirent *de;
    while ((de = readdir(d)) != NULL) {
        if (de->d_name[0] == '.') continue;
        char uevent_path[512];
        snprintf(uevent_path, sizeof(uevent_path), "/sys/class/block/%s/uevent", de->d_name);
        FILE *f = fopen(uevent_path, "r");
        if (!f) continue;
        char line[256];
        unsigned int maj = 0, min = 0;
        int matched = 0;
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "MAJOR=", 6) == 0) maj = (unsigned int)atoi(line + 6);
            else if (strncmp(line, "MINOR=", 6) == 0) min = (unsigned int)atoi(line + 6);
            else if (strncmp(line, "PARTNAME=", 9) == 0) {
                char *v = line + 9;
                v[strcspn(v, "\r\n")] = '\0';
                if (strcmp(v, partname) == 0) matched = 1;
            }
        }
        fclose(f);
        if (matched && maj > 0) {
            snprintf(dev_out, dev_sz, "/dev/mb_%s", partname);
            unlink(dev_out);
            mknod(dev_out, S_IFBLK | 0600, makedev(maj, min));
            if (maj_out) *maj_out = maj;
            if (min_out) *min_out = min;
            closedir(d);
            return 0;
        }
    }
    closedir(d);
    return -1;
}

static int parse_sysfs_dev(const char *path, unsigned int *maj, unsigned int *min) {
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    int ok = (fscanf(f, "%u:%u", maj, min) == 2);
    fclose(f);
    return ok ? 0 : -1;
}

static void populate_dev_nodes(void) {
    unsigned int maj = 0, min = 0;

    /* DRM display (/dev/dri/card0 from sysfs) */
    mkdir_p("/dev/dri", 0755);
    if (parse_sysfs_dev("/sys/class/drm/card0/dev", &maj, &min) == 0) {
        unlink("/dev/dri/card0");
        mknod("/dev/dri/card0", S_IFCHR | 0600, makedev(maj, min));
        klog("Created /dev/dri/card0 (%u:%u)", maj, min);
    }

    /* Input events (/dev/input/eventN from sysfs) */
    mkdir_p("/dev/input", 0755);
    DIR *d = opendir("/sys/class/input");
    if (d) {
        struct dirent *de;
        int n_ev = 0;
        while ((de = readdir(d)) != NULL) {
            if (strncmp(de->d_name, "event", 5) != 0) continue;
            char sys_dev[512], dev_node[512];
            snprintf(sys_dev, sizeof(sys_dev), "/sys/class/input/%s/dev", de->d_name);
            if (parse_sysfs_dev(sys_dev, &maj, &min) == 0) {
                snprintf(dev_node, sizeof(dev_node), "/dev/input/%s", de->d_name);
                unlink(dev_node);
                mknod(dev_node, S_IFCHR | 0600, makedev(maj, min));
                n_ev++;
            }
        }
        closedir(d);
        klog("Created %d /dev/input/event nodes", n_ev);
    }
}

static void write_misc_bcb(const char *command) {
    char dev[128] = {0};
    unsigned int maj = 0, min = 0;
    if (find_partition_by_name("misc", dev, sizeof(dev), &maj, &min) != 0) return;
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) return;
    /* Write ONLY the 32-byte BCB command field at offset 0 of misc (never touch 0x800 BCAB slot metadata or para!) */
    char cmd_buf[32];
    memset(cmd_buf, 0, sizeof(cmd_buf));
    snprintf(cmd_buf, sizeof(cmd_buf), "%.31s", command);
    ssize_t ignored = pwrite(fd, cmd_buf, sizeof(cmd_buf), 0);
    (void)ignored;
    fsync(fd);
    close(fd);
    klog("Wrote 32B BCB '%s' to misc (%u:%u)", command, maj, min);
}

static void flush_bootlog_to_metadata(void) {
    char meta_dev[128] = {0};
    unsigned int maj = 0, min = 0;
    if (find_partition_by_name("metadata", meta_dev, sizeof(meta_dev), &maj, &min) != 0) return;
    mkdir_p("/mnt/mb_log", 0755);
    if (mount(meta_dev, "/mnt/mb_log", "ext4", 0, NULL) == 0) {
        write_str_file("/mnt/mb_log/bootmgr.log", bootlog_buf);
        sync();
        umount2("/mnt/mb_log", 0);
    }
}

/* -------------------------------------------------------------------------
 * Minimal DRM/KMS Dumb Framebuffer Graphics (1080x2460 XRGB8888)
 * ------------------------------------------------------------------------- */
struct mb_drm {
    int fd;
    uint32_t conn_id;
    uint32_t crtc_id;
    uint32_t fb_id;
    uint32_t handle;
    uint32_t width;
    uint32_t height;
    uint32_t pitch;
    uint64_t size;
    uint32_t *fb;
    uint32_t *back; /* cached RAM backbuffer for fast tear-free rendering */
    struct drm_mode_modeinfo mode;
};

static int drm_init(struct mb_drm *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->fd = -1;

    /* Wait up to 3s for /sys/class/drm/card0/dev and create /dev/dri/card0 */
    for (int i = 0; i < 60; i++) {
        if (access("/sys/class/drm/card0/dev", R_OK) == 0) {
            populate_dev_nodes();
            ctx->fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
            if (ctx->fd >= 0) break;
        }
        msleep(50);
    }
    if (ctx->fd < 0) {
        klog("Cannot open /dev/dri/card0: %s", strerror(errno));
        return -1;
    }

    struct drm_mode_card_res res;
    memset(&res, 0, sizeof(res));
    if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        klog("DRM_IOCTL_MODE_GETRESOURCES failed: %s", strerror(errno));
        close(ctx->fd);
        ctx->fd = -1;
        return -1;
    }

    uint32_t conns[16] = {0}, crtcs[16] = {0}, encs[16] = {0}, fbs[16] = {0};
    if (res.count_connectors > 16) res.count_connectors = 16;
    if (res.count_crtcs > 16) res.count_crtcs = 16;
    if (res.count_encoders > 16) res.count_encoders = 16;
    if (res.count_fbs > 16) res.count_fbs = 16;
    res.connector_id_ptr = (uint64_t)(uintptr_t)conns;
    res.crtc_id_ptr = (uint64_t)(uintptr_t)crtcs;
    res.encoder_id_ptr = (uint64_t)(uintptr_t)encs;
    res.fb_id_ptr = (uint64_t)(uintptr_t)fbs;
    if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETRESOURCES, &res) < 0) {
        klog("DRM GETRESOURCES(2) failed");
        close(ctx->fd);
        ctx->fd = -1;
        return -1;
    }

    int found = 0;
    for (uint32_t i = 0; i < res.count_connectors; i++) {
        struct drm_mode_get_connector conn;
        memset(&conn, 0, sizeof(conn));
        conn.connector_id = conns[i];
        if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;
        if (conn.connection != 1 /* DRM_MODE_CONNECTED */ || conn.count_modes == 0) continue;

        struct drm_mode_modeinfo modes[32];
        uint32_t c_encs[8] = {0};
        uint32_t props[32] = {0};
        uint64_t prop_vals[32] = {0};
        if (conn.count_modes > 32) conn.count_modes = 32;
        if (conn.count_encoders > 8) conn.count_encoders = 8;
        if (conn.count_props > 32) conn.count_props = 32;
        conn.modes_ptr = (uint64_t)(uintptr_t)modes;
        conn.encoders_ptr = (uint64_t)(uintptr_t)c_encs;
        conn.props_ptr = (uint64_t)(uintptr_t)props;
        conn.prop_values_ptr = (uint64_t)(uintptr_t)prop_vals;
        if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETCONNECTOR, &conn) < 0) continue;

        ctx->conn_id = conn.connector_id;
        ctx->mode = modes[0];
        ctx->width = modes[0].hdisplay;
        ctx->height = modes[0].vdisplay;

        uint32_t enc_id = conn.encoder_id ? conn.encoder_id : (conn.count_encoders ? c_encs[0] : 0);
        if (enc_id) {
            struct drm_mode_get_encoder enc;
            memset(&enc, 0, sizeof(enc));
            enc.encoder_id = enc_id;
            if (ioctl(ctx->fd, DRM_IOCTL_MODE_GETENCODER, &enc) == 0) {
                if (enc.crtc_id) {
                    ctx->crtc_id = enc.crtc_id;
                } else {
                    for (uint32_t c = 0; c < res.count_crtcs; c++) {
                        if (enc.possible_crtcs & (1U << c)) {
                            ctx->crtc_id = crtcs[c];
                            break;
                        }
                    }
                }
            }
        }
        if (!ctx->crtc_id && res.count_crtcs > 0) ctx->crtc_id = crtcs[0];
        found = 1;
        break;
    }

    if (!found || !ctx->width || !ctx->height) {
        klog("No connected DRM display found");
        close(ctx->fd);
        ctx->fd = -1;
        return -1;
    }

    struct drm_mode_create_dumb creq;
    memset(&creq, 0, sizeof(creq));
    creq.width = ctx->width;
    creq.height = ctx->height;
    creq.bpp = 32;
    if (ioctl(ctx->fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) {
        klog("DRM CREATE_DUMB failed: %s", strerror(errno));
        close(ctx->fd);
        ctx->fd = -1;
        return -1;
    }
    ctx->handle = creq.handle;
    ctx->pitch = creq.pitch;
    ctx->size = creq.size;

    struct drm_mode_fb_cmd fb_cmd;
    memset(&fb_cmd, 0, sizeof(fb_cmd));
    fb_cmd.width = ctx->width;
    fb_cmd.height = ctx->height;
    fb_cmd.pitch = ctx->pitch;
    fb_cmd.bpp = 32;
    fb_cmd.depth = 24;
    fb_cmd.handle = ctx->handle;
    if (ioctl(ctx->fd, DRM_IOCTL_MODE_ADDFB, &fb_cmd) < 0) {
        klog("DRM ADDFB failed: %s", strerror(errno));
        close(ctx->fd);
        ctx->fd = -1;
        return -1;
    }
    ctx->fb_id = fb_cmd.fb_id;

    struct drm_mode_map_dumb mreq;
    memset(&mreq, 0, sizeof(mreq));
    mreq.handle = ctx->handle;
    if (ioctl(ctx->fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) {
        klog("DRM MAP_DUMB failed: %s", strerror(errno));
        close(ctx->fd);
        ctx->fd = -1;
        return -1;
    }

    ctx->fb = mmap(NULL, (size_t)ctx->size, PROT_READ | PROT_WRITE, MAP_SHARED, ctx->fd, (off_t)mreq.offset);
    if (ctx->fb == MAP_FAILED) {
        klog("DRM mmap failed: %s", strerror(errno));
        ctx->fb = NULL;
        close(ctx->fd);
        ctx->fd = -1;
        return -1;
    }

    struct drm_mode_crtc crtc;
    memset(&crtc, 0, sizeof(crtc));
    crtc.set_connectors_ptr = (uint64_t)(uintptr_t)&ctx->conn_id;
    crtc.count_connectors = 1;
    crtc.fb_id = ctx->fb_id;
    crtc.crtc_id = ctx->crtc_id;
    crtc.mode = ctx->mode;
    crtc.mode_valid = 1;
    if (ioctl(ctx->fd, DRM_IOCTL_MODE_SETCRTC, &crtc) < 0) {
        klog("DRM SETCRTC failed: %s", strerror(errno));
    }

    ctx->back = malloc((size_t)ctx->size);

    /* Turn on LCD backlight (~55% of 4095) */
    write_str_file("/sys/class/leds/lcd-backlight/brightness", "2200");
    klog("DRM initialized: %ux%u pitch=%u crtc=%u conn=%u backbuf=%d",
         ctx->width, ctx->height, ctx->pitch, ctx->crtc_id, ctx->conn_id, ctx->back != NULL);
    return 0;
}

static void drm_flush(struct mb_drm *ctx) {
    if (!ctx || ctx->fd < 0) return;
    struct drm_mode_fb_dirty_cmd dirty;
    memset(&dirty, 0, sizeof(dirty));
    dirty.fb_id = ctx->fb_id;
    ioctl(ctx->fd, DRM_IOCTL_MODE_DIRTYFB, &dirty);
}

static void drm_present_rows(struct mb_drm *ctx, int y, int h) {
    if (!ctx || ctx->fd < 0 || !ctx->fb) return;
    if (ctx->back) {
        int y0 = y < 0 ? 0 : y;
        int y1 = y + h > (int)ctx->height ? (int)ctx->height : y + h;
        if (y1 > y0) {
            /* Use strict 32-bit aligned word stores (never glibc memcpy/DC ZVA on ARM64 DRM dumb buffers!) */
            size_t stride_words = (size_t)(ctx->pitch / 4);
            size_t start_word = (size_t)y0 * stride_words;
            size_t count_words = (size_t)(y1 - y0) * stride_words;
            volatile uint32_t *dst = (volatile uint32_t *)(ctx->fb + start_word);
            const uint32_t *src = ctx->back + start_word;
            for (size_t i = 0; i < count_words; i++) {
                dst[i] = src[i];
            }
        }
    }
    drm_flush(ctx);
}

static void drm_close(struct mb_drm *ctx) {
    if (!ctx || ctx->fd < 0) return;
    if (ctx->back) {
        free(ctx->back);
        ctx->back = NULL;
    }
    if (ctx->fb) {
        volatile uint32_t *dst = (volatile uint32_t *)ctx->fb;
        size_t nwords = (size_t)(ctx->size / 4);
        for (size_t i = 0; i < nwords; i++) dst[i] = 0;
        drm_flush(ctx);
        munmap(ctx->fb, (size_t)ctx->size);
        ctx->fb = NULL;
    }
    if (ctx->fb_id) {
        uint32_t fid = ctx->fb_id;
        ioctl(ctx->fd, DRM_IOCTL_MODE_RMFB, &fid);
    }
    if (ctx->handle) {
        struct drm_mode_destroy_dumb dreq = { .handle = ctx->handle };
        ioctl(ctx->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
    }
    ioctl(ctx->fd, DRM_IOCTL_DROP_MASTER, 0);
    close(ctx->fd);
    ctx->fd = -1;
}

static void fill_rect(struct mb_drm *ctx, int x, int y, int w, int h, uint32_t col) {
    uint32_t *target = ctx->back ? ctx->back : ctx->fb;
    if (!target) return;
    uint32_t stride = ctx->pitch / 4;
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w > (int)ctx->width ? (int)ctx->width : x + w;
    int y1 = y + h > (int)ctx->height ? (int)ctx->height : y + h;
    for (int row = y0; row < y1; row++) {
        uint32_t *dst = target + (size_t)row * stride + x0;
        for (int col_i = x0; col_i < x1; col_i++) {
            *dst++ = col;
        }
    }
}

static void draw_char(struct mb_drm *ctx, int x, int y, char c, int scale, uint32_t col) {
    uint32_t *target = ctx->back ? ctx->back : ctx->fb;
    if (!target) return;
    if (c < 0x20 || c > 0x7E) c = '?';
    const uint8_t *glyph = FONT8X8[(int)c - 0x20];
    uint32_t stride = ctx->pitch / 4;
    for (int r = 0; r < 8; r++) {
        uint8_t bits = glyph[r];
        for (int k = 0; k < 8; k++) {
            if (bits & (0x80 >> k)) {
                int px = x + k * scale;
                int py = y + r * scale;
                for (int sy = 0; sy < scale; sy++) {
                    int yy = py + sy;
                    if (yy < 0 || yy >= (int)ctx->height) continue;
                    for (int sx = 0; sx < scale; sx++) {
                        int xx = px + sx;
                        if (xx >= 0 && xx < (int)ctx->width) {
                            target[(size_t)yy * stride + xx] = col;
                        }
                    }
                }
            }
        }
    }
}

static void draw_text(struct mb_drm *ctx, int x, int y, const char *s, int scale, uint32_t col) {
    int cx = x;
    while (*s) {
        draw_char(ctx, cx, y, *s, scale, col);
        cx += 8 * scale;
        s++;
    }
}

/* -------------------------------------------------------------------------
 * Boot Entries (Primary + Secondary ROMs in /mnt/mb/roms/ + Recovery/Fastboot)
 * ------------------------------------------------------------------------- */
enum entry_kind {
    KIND_PRIMARY = 0,
    KIND_SECONDARY = 1,
    KIND_RECOVERY = 2,
    KIND_FASTBOOT = 3,
};

struct boot_entry {
    enum entry_kind kind;
    char id[64];
    char title[64];
    char subtitle[80];
    char dir_path[192];
};

static struct boot_entry entries[MAX_ROMS];
static int entry_count = 0;

static void parse_rom_cfg(const char *cfg_path, struct boot_entry *e) {
    FILE *f = fopen(cfg_path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (strncmp(line, "NAME=", 5) == 0) {
            snprintf(e->title, sizeof(e->title), "%.60s", line + 5);
        } else if (strncmp(line, "SUBTITLE=", 9) == 0) {
            snprintf(e->subtitle, sizeof(e->subtitle), "%.76s", line + 9);
        }
    }
    fclose(f);
}

static void scan_boot_entries(int mb_mounted) {
    entry_count = 0;

    /* [0] Primary ROM on super + encrypted userdata */
    entries[entry_count].kind = KIND_PRIMARY;
    snprintf(entries[entry_count].id, sizeof(entries[0].id), "primary");
    snprintf(entries[entry_count].title, sizeof(entries[0].title), "Primary ROM (Internal)");
    snprintf(entries[entry_count].subtitle, sizeof(entries[0].subtitle), "Stock super + encrypted userdata");
    entry_count++;

    /* [1..N] Secondary ROMs in /mnt/mb/roms/<id>/ */
    if (mb_mounted) {
        DIR *d = opendir(MB_MNT "/roms");
        if (d) {
            struct dirent *de;
            while ((de = readdir(d)) != NULL && entry_count < MAX_ROMS - 2) {
                if (de->d_name[0] == '.') continue;
                char sys_img[512];
                snprintf(sys_img, sizeof(sys_img), MB_MNT "/roms/%s/system.img", de->d_name);
                if (access(sys_img, R_OK) != 0) continue;

                struct boot_entry *e = &entries[entry_count];
                memset(e, 0, sizeof(*e));
                e->kind = KIND_SECONDARY;
                snprintf(e->id, sizeof(e->id), "%.60s", de->d_name);
                snprintf(e->title, sizeof(e->title), "%.60s", de->d_name);
                snprintf(e->subtitle, sizeof(e->subtitle), "Secondary ROM (/multiboot)");
                snprintf(e->dir_path, sizeof(e->dir_path), MB_MNT "/roms/%.120s", de->d_name);

                char cfg_path[512];
                snprintf(cfg_path, sizeof(cfg_path), MB_MNT "/roms/%s/rom.cfg", de->d_name);
                parse_rom_cfg(cfg_path, e);
                entry_count++;
            }
            closedir(d);
        }
        /* Sort secondary ROM entries alphabetically by title for clean menu order */
        for (int i = 2; i < entry_count; i++) {
            struct boot_entry key = entries[i];
            int j = i - 1;
            while (j >= 1 && strcasecmp(entries[j].title, key.title) > 0) {
                entries[j + 1] = entries[j];
                j--;
            }
            entries[j + 1] = key;
        }
    }

    /* Recovery & Fastboot */
    entries[entry_count].kind = KIND_RECOVERY;
    snprintf(entries[entry_count].id, sizeof(entries[0].id), "recovery");
    snprintf(entries[entry_count].title, sizeof(entries[0].title), "Recovery Mode");
    snprintf(entries[entry_count].subtitle, sizeof(entries[0].subtitle), "Reboot into OrangeFox / TWRP / SHRP");
    entry_count++;

    entries[entry_count].kind = KIND_FASTBOOT;
    snprintf(entries[entry_count].id, sizeof(entries[0].id), "fastboot");
    snprintf(entries[entry_count].title, sizeof(entries[0].title), "Fastboot / Bootloader");
    snprintf(entries[entry_count].subtitle, sizeof(entries[0].subtitle), "Reboot into bootloader mode");
    entry_count++;
}

#define MENU_PAD     56
#define MENU_LIST_Y  340
#define MENU_ROW_H   156
#define MENU_ROW_GAP 22
#define FOOTER_H     300
#define BOOT_BTN_H   96

static int load_timeout_sec(int mb_mounted) {
    if (!mb_mounted) return TIMEOUT_SEC;
    FILE *f = fopen(MB_MNT "/timeout.cfg", "r");
    if (!f) return TIMEOUT_SEC;
    int val = TIMEOUT_SEC;
    if (fscanf(f, "%d", &val) == 1 && val >= 1 && val <= 30) {
        fclose(f);
        return val;
    }
    fclose(f);
    return TIMEOUT_SEC;
}

static void draw_countdown_strip(struct mb_drm *ctx, int sec_left, int paused) {
    int pad = MENU_PAD;
    int fy = (int)ctx->height - FOOTER_H;
    int cy = fy + 196;
    int ch = 64;
    fill_rect(ctx, 0, cy, (int)ctx->width, ch, COL_CARD);
    char timer_str[64];
    if (paused) {
        snprintf(timer_str, sizeof(timer_str), "Timer paused - tap BOOT or press POWER");
        draw_text(ctx, pad, fy + 206, timer_str, 2, COL_ORANGE);
    } else {
        snprintf(timer_str, sizeof(timer_str), "Auto-booting in %d s...", sec_left);
        draw_text(ctx, pad, fy + 206, timer_str, 3, COL_GREEN);
    }
    drm_present_rows(ctx, cy, ch);
}

static void render_menu(struct mb_drm *ctx, int selected, int sec_left, int paused, int mb_mounted) {
    fill_rect(ctx, 0, 0, (int)ctx->width, (int)ctx->height, COL_BG);

    int pad = MENU_PAD;
    int card_w = (int)ctx->width - pad * 2;

    /* Header banner */
    fill_rect(ctx, 0, 0, (int)ctx->width, 290, COL_CARD);
    fill_rect(ctx, 0, 286, (int)ctx->width, 4, COL_ACCENT);
    draw_text(ctx, pad, 88, "X6833B MULTIBOOT", 5, COL_TEXT);
    draw_text(ctx, pad, 148, "by RimSovannra  -  MT6789 v1.3", 3, COL_ACCENT);
    char sub_hdr[96];
    snprintf(sub_hdr, sizeof(sub_hdr), "Infinix Note 30 (%s)  |  Touch + Keys", active_slot_label);
    draw_text(ctx, pad, 196, sub_hdr, 2, COL_MUTED);
    char stor_hdr[96];
    if (mb_mounted) {
        struct statvfs sv;
        if (statvfs(MB_MNT, &sv) == 0) {
            unsigned long long free_gb = ((unsigned long long)sv.f_bavail * (unsigned long long)sv.f_frsize) / (1024ULL * 1024ULL * 1024ULL);
            snprintf(stor_hdr, sizeof(stor_hdr), "Storage: /multiboot READY (%llu GiB free)", free_gb);
        } else {
            snprintf(stor_hdr, sizeof(stor_hdr), "Storage: /multiboot READY");
        }
    } else {
        snprintf(stor_hdr, sizeof(stor_hdr), "Storage: Primary only (no multiboot part)");
    }
    draw_text(ctx, pad, 236, stor_hdr, 2, mb_mounted ? COL_GREEN : COL_ORANGE);

    /* ROM cards */
    int y = MENU_LIST_Y;
    for (int i = 0; i < entry_count; i++) {
        int is_sel = (i == selected);
        uint32_t bg = is_sel ? COL_SEL_BG : COL_CARD;
        uint32_t brd = is_sel ? COL_ACCENT : COL_BORDER;

        fill_rect(ctx, pad - 4, y - 4, card_w + 8, MENU_ROW_H + 8, brd);
        fill_rect(ctx, pad, y, card_w, MENU_ROW_H, bg);
        if (is_sel) {
            fill_rect(ctx, pad, y, 14, MENU_ROW_H, COL_ACCENT);
        }

        char line1[80];
        snprintf(line1, sizeof(line1), "%s %s", is_sel ? ">" : " ", entries[i].title);
        draw_text(ctx, pad + 28, y + 34, line1, 3, COL_TEXT);
        draw_text(ctx, pad + 76, y + 92, entries[i].subtitle, 2, COL_MUTED);
        y += MENU_ROW_H + MENU_ROW_GAP;
    }

    /* Footer controls + tappable BOOT NOW button + countdown */
    int fy = (int)ctx->height - FOOTER_H;
    fill_rect(ctx, 0, fy, (int)ctx->width, FOOTER_H, COL_CARD);
    fill_rect(ctx, 0, fy, (int)ctx->width, 3, COL_BORDER);

    int btn_y = fy + 28;
    fill_rect(ctx, pad, btn_y, card_w, BOOT_BTN_H, COL_GREEN);
    draw_text(ctx, pad + 260, btn_y + 34, "TAP TO BOOT SELECTED", 3, COL_BG);

    draw_text(ctx, pad, fy + 152, "VOL+/VOL- or TAP : Select  |  POWER/2xTAP : Boot", 2, COL_MUTED);

    char timer_str[64];
    if (paused) {
        snprintf(timer_str, sizeof(timer_str), "Timer paused - tap BOOT or press POWER");
        draw_text(ctx, pad, fy + 206, timer_str, 2, COL_ORANGE);
    } else {
        snprintf(timer_str, sizeof(timer_str), "Auto-booting in %d s...", sec_left);
        draw_text(ctx, pad, fy + 206, timer_str, 3, COL_GREEN);
    }

    drm_present_rows(ctx, 0, (int)ctx->height);
}

/* -------------------------------------------------------------------------
 * Input event polling (Volume Up / Volume Down / Power + MT Protocol A/B Touch)
 * ------------------------------------------------------------------------- */
struct input_dev_info {
    int is_touch;
    int min_x, max_x;
    int min_y, max_y;
    int cur_x, cur_y;
    int in_contact;
    int got_xy;
    int saw_mt_in_frame;
    uint64_t last_tap_ms;
};

static int open_input_devices(struct pollfd *pfds, struct input_dev_info *info, int max_fds) {
    int count = 0;
    DIR *d = opendir("/dev/input");
    if (!d) return 0;
    struct dirent *de;
    while ((de = readdir(d)) != NULL && count < max_fds) {
        if (strncmp(de->d_name, "event", 5) != 0) continue;
        char path[512];
        snprintf(path, sizeof(path), "/dev/input/%s", de->d_name);
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd >= 0) {
            memset(&info[count], 0, sizeof(info[count]));
            struct input_absinfo ax, ay;
            if (ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) == 0 &&
                ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) == 0 &&
                ax.maximum > ax.minimum && ay.maximum > ay.minimum) {
                info[count].is_touch = 1;
                info[count].min_x = ax.minimum;
                info[count].max_x = ax.maximum;
                info[count].min_y = ay.minimum;
                info[count].max_y = ay.maximum;
                klog("Touchscreen %s ready: X[%d..%d] Y[%d..%d]",
                     path, ax.minimum, ax.maximum, ay.minimum, ay.maximum);
            }
            pfds[count].fd = fd;
            pfds[count].events = POLLIN;
            count++;
        }
    }
    closedir(d);
    return count;
}

static void handle_touch_tap(struct mb_drm *ctx, struct input_dev_info *d,
                             int *selected, int *paused, int *boot_now,
                             int last_sec, int mb_mounted) {
    if (!d->in_contact || !d->got_xy) return;
    d->in_contact = 0;
    d->got_xy = 0;
    uint64_t t = now_ms();
    if (t - d->last_tap_ms < 180ULL) return;
    d->last_tap_ms = t;

    int px = (int)(((int64_t)(d->cur_x - d->min_x) * (int64_t)ctx->width) /
                   (d->max_x - d->min_x));
    int py = (int)(((int64_t)(d->cur_y - d->min_y) * (int64_t)ctx->height) /
                   (d->max_y - d->min_y));
    klog("Touch tap: raw=(%d,%d) -> px=(%d,%d)", d->cur_x, d->cur_y, px, py);

    int fy = (int)ctx->height - FOOTER_H;
    if (px >= MENU_PAD && px <= (int)ctx->width - MENU_PAD) {
        if (py >= fy + 20 && py <= fy + 28 + BOOT_BTN_H + 16) {
            *boot_now = 1;
            return;
        }
        for (int r = 0; r < entry_count; r++) {
            int ry = MENU_LIST_Y + r * (MENU_ROW_H + MENU_ROW_GAP);
            if (py >= ry && py <= ry + MENU_ROW_H) {
                if (r == *selected && *paused) {
                    *boot_now = 1;
                } else {
                    *paused = 1;
                    *selected = r;
                    render_menu(ctx, *selected, last_sec, *paused, mb_mounted);
                }
                return;
            }
        }
    }
}

static int run_menu(struct mb_drm *ctx, int mb_mounted, int initial_sel) {
    struct pollfd pfds[MAX_INPUT_FDS];
    struct input_dev_info devs[MAX_INPUT_FDS];
    int nfds = open_input_devices(pfds, devs, MAX_INPUT_FDS);
    int selected = (initial_sel >= 0 && initial_sel < entry_count) ? initial_sel : 0;
    int paused = 0;
    int timeout_sec = load_timeout_sec(mb_mounted);
    uint64_t deadline = now_ms() + (uint64_t)timeout_sec * 1000ULL;
    int last_sec = timeout_sec;

    render_menu(ctx, selected, last_sec, paused, mb_mounted);

    while (1) {
        if (!paused) {
            uint64_t now = now_ms();
            if (now >= deadline) break;
            int sec_left = (int)((deadline - now + 999) / 1000);
            if (sec_left != last_sec) {
                last_sec = sec_left;
                draw_countdown_strip(ctx, sec_left, paused);
            }
        }

        int ret = poll(pfds, (nfds_t)nfds, 100);
        if (ret <= 0) continue;

        int boot_now = 0;
        for (int i = 0; i < nfds; i++) {
            if (!(pfds[i].revents & POLLIN)) continue;
            struct input_event ev;
            while (read(pfds[i].fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
                if (ev.type == EV_KEY && ev.value == 1) {
                    if (ev.code == KEY_VOLUMEUP) {
                        paused = 1;
                        selected = (selected - 1 + entry_count) % entry_count;
                        render_menu(ctx, selected, last_sec, paused, mb_mounted);
                    } else if (ev.code == KEY_VOLUMEDOWN) {
                        paused = 1;
                        selected = (selected + 1) % entry_count;
                        render_menu(ctx, selected, last_sec, paused, mb_mounted);
                    } else if (ev.code == KEY_POWER) {
                        boot_now = 1;
                        break;
                    } else if (ev.code == BTN_TOUCH && devs[i].is_touch) {
                        devs[i].in_contact = 1;
                    }
                } else if (devs[i].is_touch) {
                    if (ev.type == EV_ABS) {
                        if (ev.code == ABS_MT_POSITION_X) {
                            devs[i].cur_x = ev.value;
                            devs[i].got_xy = 1;
                            devs[i].saw_mt_in_frame = 1;
                            devs[i].in_contact = 1;
                        } else if (ev.code == ABS_MT_POSITION_Y) {
                            devs[i].cur_y = ev.value;
                            devs[i].got_xy = 1;
                            devs[i].saw_mt_in_frame = 1;
                            devs[i].in_contact = 1;
                        } else if (ev.code == ABS_MT_TRACKING_ID) {
                            if (ev.value >= 0) {
                                devs[i].in_contact = 1;
                            } else {
                                handle_touch_tap(ctx, &devs[i], &selected, &paused, &boot_now, last_sec, mb_mounted);
                                if (boot_now) break;
                            }
                        }
                    } else if (ev.type == EV_KEY && ev.code == BTN_TOUCH && ev.value == 0) {
                        handle_touch_tap(ctx, &devs[i], &selected, &paused, &boot_now, last_sec, mb_mounted);
                        if (boot_now) break;
                    } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
                        /* MT Protocol A release: SYN_REPORT with zero position events while in_contact */
                        if (devs[i].in_contact && !devs[i].saw_mt_in_frame && devs[i].got_xy) {
                            handle_touch_tap(ctx, &devs[i], &selected, &paused, &boot_now, last_sec, mb_mounted);
                            if (boot_now) break;
                        }
                        devs[i].saw_mt_in_frame = 0;
                    }
                }
            }
            if (boot_now) break;
        }
        if (boot_now) break;
    }

    for (int i = 0; i < nfds; i++) close(pfds[i].fd);
    return selected;
}

/* -------------------------------------------------------------------------
 * FS_IOC_FIEMAP + Kernel dm-linear (/dev/mapper/control)
 * Maps any .img file on /dev/block/by-name/multiboot to raw UFS sectors!
 * IMPORTANT: All FIEMAP extents MUST be collected & closed BEFORE calling
 * umount2(MB_MNT, 0), because dm_get_device() opens multiboot with FMODE_EXCL
 * and fails with -EBUSY if ext4 still has it mounted.
 * ------------------------------------------------------------------------- */
struct dm_ext {
    uint64_t logical;
    uint64_t physical;
    uint64_t length;
};

struct img_map {
    const char *dm_name;
    char img_path[256];
    const char *fs_type;
    int present;
    int readonly;
    uint64_t total_sectors;
    struct dm_ext *exts;
    size_t ext_cnt;
    unsigned int dm_min;
};

static const char *detect_fs_type(const char *img_path) {
    int fd = open(img_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return "ext4";
    uint8_t buf[2048];
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n >= 1028) {
        uint32_t erofs_magic;
        memcpy(&erofs_magic, buf + 1024, 4);
        if (erofs_magic == 0xE0F5E1E2U) return "erofs";
    }
    return "ext4";
}

static int collect_file_extents(struct img_map *m) {
    int fd = open(m->img_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        klog("collect_extents: cannot open %s: %s", m->img_path, strerror(errno));
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || st.st_size < 4096) {
        close(fd);
        return -1;
    }
    uint64_t file_size = (uint64_t)st.st_size;
    m->total_sectors = file_size / 512ULL;

    struct dm_ext *exts = NULL;
    size_t ext_cnt = 0, ext_cap = 0;

    uint8_t fbuf[sizeof(struct fiemap) + 128 * sizeof(struct fiemap_extent)];
    uint64_t start_off = 0;
    while (start_off < file_size) {
        struct fiemap *fm = (struct fiemap *)fbuf;
        memset(fm, 0, sizeof(*fm));
        fm->fm_start = start_off;
        fm->fm_length = file_size - start_off;
        fm->fm_flags = FIEMAP_FLAG_SYNC;
        fm->fm_extent_count = 128;
        if (ioctl(fd, FS_IOC_FIEMAP, fm) < 0) {
            klog("FIEMAP failed on %s: %s", m->img_path, strerror(errno));
            free(exts);
            close(fd);
            return -1;
        }
        if (fm->fm_mapped_extents == 0) break;
        for (uint32_t i = 0; i < fm->fm_mapped_extents; i++) {
            struct fiemap_extent *fe = &fm->fm_extents[i];
            if (fe->fe_flags & FIEMAP_EXTENT_UNKNOWN) {
                klog("FIEMAP unknown extent in %s", m->img_path);
                free(exts);
                close(fd);
                return -1;
            }
            if (ext_cnt == ext_cap) {
                ext_cap = ext_cap ? ext_cap * 2 : 64;
                exts = realloc(exts, ext_cap * sizeof(*exts));
            }
            uint64_t len = fe->fe_length;
            if (fe->fe_logical + len > file_size) len = file_size - fe->fe_logical;
            exts[ext_cnt++] = (struct dm_ext){ fe->fe_logical, fe->fe_physical, len };
            start_off = fe->fe_logical + fe->fe_length;
            if (fe->fe_flags & FIEMAP_EXTENT_LAST) start_off = file_size;
        }
    }
    close(fd);

    if (ext_cnt == 0) {
        klog("No FIEMAP extents for %s (sparse file not preallocated!)", m->img_path);
        free(exts);
        return -1;
    }

    m->exts = exts;
    m->ext_cnt = ext_cnt;
    m->fs_type = detect_fs_type(m->img_path);
    return 0;
}

static int dm_create_from_extents(struct img_map *m, unsigned int blk_maj, unsigned int blk_min) {
    mkdir_p("/dev/mapper", 0755);
    if (access("/dev/mapper/control", F_OK) != 0) {
        mknod("/dev/mapper/control", S_IFCHR | 0600, makedev(10, 236));
    }
    int dm_fd = open("/dev/mapper/control", O_RDWR | O_CLOEXEC);
    if (dm_fd < 0) {
        klog("Cannot open /dev/mapper/control: %s", strerror(errno));
        return -1;
    }

    /* 1. DM_DEV_CREATE (use DM ABI 4.0.0 so newer userspace headers work on Linux 5.10) */
    struct dm_ioctl dmi;
    memset(&dmi, 0, sizeof(dmi));
    dmi.version[0] = 4;
    dmi.version[1] = 0;
    dmi.version[2] = 0;
    dmi.data_size = sizeof(dmi);
    dmi.data_start = sizeof(dmi);
    snprintf(dmi.name, sizeof(dmi.name), "%s", m->dm_name);
    if (ioctl(dm_fd, DM_DEV_CREATE, &dmi) < 0) {
        klog("DM_DEV_CREATE(%s) failed: %s", m->dm_name, strerror(errno));
        close(dm_fd);
        return -1;
    }

    /* 2. Build DM_TABLE_LOAD buffer (drivers/md/dm-ioctl.c next_target: ts->next is RELATIVE to current ts!) */
    size_t tbl_cap = sizeof(struct dm_ioctl) + (m->ext_cnt + 2) * (sizeof(struct dm_target_spec) + 64) + 4096;
    uint8_t *tbuf = calloc(1, tbl_cap);
    struct dm_ioctl *tdmi = (struct dm_ioctl *)tbuf;
    tdmi->version[0] = 4;
    tdmi->version[1] = 0;
    tdmi->version[2] = 0;
    tdmi->data_size = (uint32_t)tbl_cap;
    tdmi->data_start = sizeof(struct dm_ioctl);
    tdmi->flags = m->readonly ? DM_READONLY_FLAG : 0;
    snprintf(tdmi->name, sizeof(tdmi->name), "%s", m->dm_name);

    uint8_t *cur = tbuf + tdmi->data_start;
    struct dm_target_spec *last_spec = NULL;
    uint32_t tcount = 0;
    uint64_t expected_sec = 0;
    for (size_t i = 0; i < m->ext_cnt; i++) {
        uint64_t lsec = m->exts[i].logical / 512ULL;
        uint64_t psec = m->exts[i].physical / 512ULL;
        uint64_t nsec = m->exts[i].length / 512ULL;
        if (nsec == 0) continue;

        /* Fill any sparse gap with dm-zero */
        if (lsec > expected_sec) {
            struct dm_target_spec *zs = (struct dm_target_spec *)cur;
            zs->sector_start = expected_sec;
            zs->length = lsec - expected_sec;
            snprintf(zs->target_type, sizeof(zs->target_type), "zero");
            size_t step = (sizeof(*zs) + 1 + 7) & ~7ULL;
            zs->next = (uint32_t)step;
            cur += step;
            last_spec = zs;
            tcount++;
            expected_sec = lsec;
        }

        struct dm_target_spec *ts = (struct dm_target_spec *)cur;
        ts->sector_start = lsec;
        ts->length = nsec;
        snprintf(ts->target_type, sizeof(ts->target_type), "linear");
        char *params = (char *)(cur + sizeof(*ts));
        int plen = snprintf(params, 64, "%u:%u %llu", blk_maj, blk_min, (unsigned long long)psec);
        size_t step = (sizeof(*ts) + (size_t)plen + 1 + 7) & ~7ULL;
        ts->next = (uint32_t)step;
        cur += step;
        last_spec = ts;
        tcount++;
        expected_sec = lsec + nsec;
    }
    if (expected_sec < m->total_sectors) {
        struct dm_target_spec *zs = (struct dm_target_spec *)cur;
        zs->sector_start = expected_sec;
        zs->length = m->total_sectors - expected_sec;
        snprintf(zs->target_type, sizeof(zs->target_type), "zero");
        size_t step = (sizeof(*zs) + 1 + 7) & ~7ULL;
        zs->next = (uint32_t)step;
        cur += step;
        last_spec = zs;
        tcount++;
    }
    if (last_spec) last_spec->next = 0;
    tdmi->target_count = tcount;

    if (ioctl(dm_fd, DM_TABLE_LOAD, tdmi) < 0) {
        klog("DM_TABLE_LOAD(%s, %u targets) failed: %s", m->dm_name, tcount, strerror(errno));
        free(tbuf);
        close(dm_fd);
        return -1;
    }
    free(tbuf);

    /* 3. DM_DEV_SUSPEND with flags=0 (resumes/activates loaded table) */
    memset(&dmi, 0, sizeof(dmi));
    dmi.version[0] = 4;
    dmi.version[1] = 0;
    dmi.version[2] = 0;
    dmi.data_size = sizeof(dmi);
    dmi.data_start = sizeof(dmi);
    snprintf(dmi.name, sizeof(dmi.name), "%s", m->dm_name);
    if (ioctl(dm_fd, DM_DEV_SUSPEND, &dmi) < 0) {
        klog("DM_DEV_SUSPEND(%s) failed: %s", m->dm_name, strerror(errno));
        close(dm_fd);
        return -1;
    }

    unsigned int dm_maj = major(dmi.dev);
    unsigned int dm_min = minor(dmi.dev);
    char node_path[128];
    snprintf(node_path, sizeof(node_path), "/dev/mapper/%s", m->dm_name);
    unlink(node_path);
    mknod(node_path, S_IFBLK | 0600, makedev(dm_maj, dm_min));

    klog("Mapped %s -> %s (%u:%u, %llu MiB, %u targets)",
         m->dm_name, m->img_path, dm_maj, dm_min,
         (unsigned long long)(m->total_sectors / 2048ULL), tcount);

    m->dm_min = dm_min;
    close(dm_fd);
    return 0;
}

/* -------------------------------------------------------------------------
 * Prepare Secondary ROM:
 *   1. Collect FIEMAP extents for all images while /mnt/mb is mounted RO
 *   2. Cleanly unmount /mnt/mb (releases ext4 FMODE_EXCL lock on multiboot!)
 *   3. Create dm-linear block devices on multiboot raw sectors
 *   4. Rewrite /first_stage_ramdisk/fstab.mt6789 in RAM
 *   5. Stamp immutable /gsi/dsu/booted + active=dsu + lp_names=userdata_gsi
 * ------------------------------------------------------------------------- */
static int prepare_secondary_rom(const struct boot_entry *rom, unsigned int mb_maj, unsigned int mb_min) {
    struct img_map maps[5];
    memset(maps, 0, sizeof(maps));

    maps[0].dm_name = "system_gsi";     maps[0].readonly = 1; maps[0].present = 1;
    maps[1].dm_name = "product_gsi";    maps[1].readonly = 1;
    maps[2].dm_name = "system_ext_gsi"; maps[2].readonly = 1;
    maps[3].dm_name = "mb_metadata";    maps[3].readonly = 0; maps[3].present = 1;
    maps[4].dm_name = "userdata_gsi";   maps[4].readonly = 0; maps[4].present = 1;

    snprintf(maps[0].img_path, sizeof(maps[0].img_path), "%s/system.img", rom->dir_path);
    snprintf(maps[1].img_path, sizeof(maps[1].img_path), "%s/product.img", rom->dir_path);
    snprintf(maps[2].img_path, sizeof(maps[2].img_path), "%s/system_ext.img", rom->dir_path);
    snprintf(maps[3].img_path, sizeof(maps[3].img_path), "%s/metadata.img", rom->dir_path);
    snprintf(maps[4].img_path, sizeof(maps[4].img_path), "%s/userdata.img", rom->dir_path);

    maps[1].present = (access(maps[1].img_path, R_OK) == 0);
    maps[2].present = (access(maps[2].img_path, R_OK) == 0);

    int rc = 0;
    for (int i = 0; i < 5; i++) {
        if (!maps[i].present) continue;
        if (collect_file_extents(&maps[i]) < 0) {
            rc = -1;
            goto cleanup_exts;
        }
    }

    /* Cleanly unmount /mnt/mb BEFORE DM_TABLE_LOAD so ext4 releases FMODE_EXCL on multiboot! */
    int umnt_ok = 0;
    for (int tries = 0; tries < 10; tries++) {
        if (umount2(MB_MNT, 0) == 0) {
            umnt_ok = 1;
            break;
        }
        msleep(50);
    }
    if (!umnt_ok) {
        klog("ERROR: umount2(%s, 0) failed: %s", MB_MNT, strerror(errno));
        rc = -1;
        goto cleanup_exts;
    }
    klog("Unmounted %s cleanly; creating dm-linear mappings on %u:%u", MB_MNT, mb_maj, mb_min);

    for (int i = 0; i < 5; i++) {
        if (!maps[i].present) continue;
        if (dm_create_from_extents(&maps[i], mb_maj, mb_min) < 0) {
            rc = -1;
            goto cleanup_exts;
        }
    }

    /* Rewrite /first_stage_ramdisk/fstab.mt6789 in RAM using exact /dev/block/dm-N nodes */
    FILE *in = fopen(FSTAB_PATH, "r");
    if (!in) {
        klog("Cannot open %s for patching: %s", FSTAB_PATH, strerror(errno));
        rc = -1;
        goto cleanup_exts;
    }
    char *out_buf = calloc(1, 32768);
    size_t pos = 0;
    pos += (size_t)snprintf(out_buf + pos, 32768 - pos,
                            "# Patched in RAM by X6833B MultiBoot Manager for %s\n"
                            "/dev/block/dm-%u /system %s ro wait,first_stage_mount\n",
                            rom->id, maps[0].dm_min, maps[0].fs_type);
    if (maps[1].present) {
        pos += (size_t)snprintf(out_buf + pos, 32768 - pos,
                                "/dev/block/dm-%u /product %s ro wait,first_stage_mount\n",
                                maps[1].dm_min, maps[1].fs_type);
    }
    if (maps[2].present) {
        pos += (size_t)snprintf(out_buf + pos, 32768 - pos,
                                "/dev/block/dm-%u /system_ext %s ro wait,first_stage_mount\n",
                                maps[2].dm_min, maps[2].fs_type);
    }
    pos += (size_t)snprintf(out_buf + pos, 32768 - pos,
                            "/dev/block/dm-%u /metadata ext4 noatime,nosuid,nodev wait,check,formattable,first_stage_mount\n",
                            maps[3].dm_min);

    char line[1024];
    while (fgets(line, sizeof(line), in)) {
        char src[128] = {0}, mp[128] = {0};
        if (sscanf(line, "%127s %127s", src, mp) == 2 && src[0] != '#') {
            if (strcmp(mp, "/system") == 0) continue;
            if (strcmp(mp, "/metadata") == 0) continue;
            if (maps[1].present && strcmp(mp, "/product") == 0) continue;
            if (maps[2].present && strcmp(mp, "/system_ext") == 0) continue;
        }
        size_t l = strlen(line);
        if (pos + l < 32760) {
            memcpy(out_buf + pos, line, l);
            pos += l;
        }
    }
    fclose(in);

    write_str_file(FSTAB_PATH, out_buf);
    free(out_buf);
    klog("Rewrote %s for %s (dm-%u sys=%s, dm-%u prod, dm-%u sext, dm-%u meta, dm-%u userdata_gsi)",
         FSTAB_PATH, rom->id, maps[0].dm_min, maps[0].fs_type,
         maps[1].dm_min, maps[2].dm_min, maps[3].dm_min, maps[4].dm_min);

    /* Build exact comma-separated AOSP DSU lp_names list (no trailing newline!) */
    char lp_names[256];
    snprintf(lp_names, sizeof(lp_names), "system_gsi%s%s,userdata_gsi",
             maps[1].present ? ",product_gsi" : "",
             maps[2].present ? ",system_ext_gsi" : "");

    /* Mark immutable /gsi/dsu/booted + active=dsu + lp_names so vold/init TransformFstabForDsu maps all *_gsi devices */
    mkdir_p(MB_META_MNT, 0755);
    if (mount("/dev/mapper/mb_metadata", MB_META_MNT, "ext4", 0, NULL) == 0) {
        mkdir_p(MB_META_MNT "/gsi/dsu", 0755);
        unlink(MB_META_MNT "/gsi/dsu/install_status");
        unlink(MB_META_MNT "/gsi/dsu/one_shot_boot");
        write_str_file(MB_META_MNT "/gsi/dsu/active", "dsu");
        write_str_file(MB_META_MNT "/gsi/dsu/lp_names", lp_names);

        const char *booted = MB_META_MNT "/gsi/dsu/booted";
        int bfd = open(booted, O_RDWR | O_CREAT | O_CLOEXEC, 0644);
        if (bfd >= 0) {
            int flags = 0;
            if (ioctl(bfd, FS_IOC_GETFLAGS, &flags) == 0) {
                flags |= FS_IMMUTABLE_FL;
                ioctl(bfd, FS_IOC_SETFLAGS, &flags);
            }
            close(bfd);
        }
        klog("Stamped immutable /gsi/dsu/booted + active=dsu + lp_names=%s", lp_names);
        write_str_file(MB_META_MNT "/bootmgr.log", bootlog_buf);
        sync();
        umount2(MB_META_MNT, 0);
    } else {
        klog("WARN: mount mb_metadata failed: %s", strerror(errno));
    }

cleanup_exts:
    for (int i = 0; i < 5; i++) free(maps[i].exts);
    return rc;
}

static int load_default_entry(int mb_mounted) {
    if (!mb_mounted) return 0;
    const char *cfg_paths[] = { MB_MNT "/next_boot.cfg", MB_MNT "/default.cfg" };
    for (int c = 0; c < 2; c++) {
        FILE *f = fopen(cfg_paths[c], "r");
        if (!f) continue;
        char want[64] = {0};
        int found_idx = -1;
        if (fgets(want, sizeof(want), f)) {
            want[strcspn(want, "\r\n \t")] = '\0';
            for (int i = 0; i < entry_count; i++) {
                if (strcmp(entries[i].id, want) == 0) {
                    found_idx = i;
                    break;
                }
            }
        }
        fclose(f);
        if (c == 0) {
            /* Consume one-shot next_boot.cfg so a failed secondary boot never loops */
            if (mount(NULL, MB_MNT, NULL, MS_REMOUNT, NULL) == 0) {
                unlink(MB_MNT "/next_boot.cfg");
                sync();
                mount(NULL, MB_MNT, NULL, MS_REMOUNT | MS_RDONLY, NULL);
            }
        }
        if (found_idx >= 0) {
            klog("Pre-selected '%s' from %s (entry %d)", want, cfg_paths[c], found_idx);
            return found_idx;
        }
    }
    return 0;
}

static int read_proc_file(const char *path, char *buf, size_t sz) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sz - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return (int)n;
}

/* Match AOSP first_stage_init: pass straight through on Recovery or Offline Charger boot! */
static int is_normal_android_boot(void) {
    char cfg[8192];
    size_t len = 0;
    len += (size_t)read_proc_file("/proc/bootconfig", cfg + len, sizeof(cfg) - len);
    if (len < sizeof(cfg) - 2) {
        cfg[len++] = '\n';
        cfg[len] = '\0';
        len += (size_t)read_proc_file("/proc/cmdline", cfg + len, sizeof(cfg) - len);
    }

    if (strstr(cfg, "androidboot.slot_suffix = \"_a\"") ||
        strstr(cfg, "androidboot.slot_suffix=_a")) {
        snprintf(active_slot_label, sizeof(active_slot_label), "Slot A");
    } else if (strstr(cfg, "androidboot.slot_suffix = \"_b\"") ||
               strstr(cfg, "androidboot.slot_suffix=_b")) {
        snprintf(active_slot_label, sizeof(active_slot_label), "Slot B");
    }

    if (strstr(cfg, "androidboot.mode = \"charger\"") ||
        strstr(cfg, "androidboot.mode=charger") ||
        strstr(cfg, "kpoc_charger")) {
        return 0;
    }

    if (access("/system/bin/recovery", F_OK) == 0 || access("/sbin/recovery", F_OK) == 0) {
        int force_normal = (strstr(cfg, "androidboot.force_normal_boot = \"1\"") != NULL ||
                            strstr(cfg, "androidboot.force_normal_boot=1") != NULL);
        if (!force_normal) return 0;
    }
    return 1;
}

/* -------------------------------------------------------------------------
 * Main PID 1 Entrypoint
 * ------------------------------------------------------------------------- */
int main(int argc, char **argv) {
    (void)argc;

    mkdir("/proc", 0755);
    mount("proc", "/proc", "proc", 0, NULL);

    /* Bypass MultiBoot completely during Recovery or Offline Charger boot (<1ms) */
    if (!is_normal_android_boot()) {
        umount2("/proc", MNT_DETACH);
        argv[0] = NEXT_INIT_PATH;
        execv(NEXT_INIT_PATH, argv);
        execv("/init.real", argv);
        return 1;
    }

    mkdir("/sys", 0755);
    mkdir("/dev", 0755);
    mount("sysfs", "/sys", "sysfs", 0, NULL);
    /* Android GKI 5.10 has no devtmpfs: mount tmpfs and mknod /dev nodes from /sys */
    if (mount("devtmpfs", "/dev", "devtmpfs", 0, "mode=0755") != 0) {
        mount("tmpfs", "/dev", "tmpfs", MS_NOSUID, "mode=0755");
    }
    mknod("/dev/null", S_IFCHR | 0666, makedev(1, 3));
    mknod("/dev/kmsg", S_IFCHR | 0600, makedev(1, 11));

    klog("Starting X6833B MultiBoot Manager v1.0 (pid=%d, fstab=%d, mods=%d)",
         getpid(), access(FSTAB_PATH, R_OK) == 0, access(MODULES_LOAD, R_OK) == 0);

    load_kernel_modules();
    populate_dev_nodes();

    /* Wait briefly for UFS partitions & input devices to settle */
    char mb_dev[128] = {0};
    unsigned int mb_maj = 0, mb_min = 0;
    int mb_found = 0;
    for (int i = 0; i < 40; i++) {
        if (find_partition_by_name("multiboot", mb_dev, sizeof(mb_dev), &mb_maj, &mb_min) == 0) {
            mb_found = 1;
            break;
        }
        /* Once sdc exists without multiboot, stop waiting early after 500ms */
        if (i >= 10 && access("/sys/class/block/sdc", F_OK) == 0) break;
        msleep(50);
    }

    int mb_mounted = 0;
    if (mb_found) {
        mkdir_p(MB_MNT, 0755);
        if (mount(mb_dev, MB_MNT, "ext4", MS_RDONLY, NULL) == 0) {
            mb_mounted = 1;
            klog("Mounted multiboot partition (%u:%u) at %s", mb_maj, mb_min, MB_MNT);
        } else {
            klog("Found multiboot (%u:%u) but mount failed: %s", mb_maj, mb_min, strerror(errno));
        }
    }

    scan_boot_entries(mb_mounted);

    int initial_sel = load_default_entry(mb_mounted);
    int choice = initial_sel;
    struct mb_drm drm;
    if (drm_init(&drm) == 0) {
        choice = run_menu(&drm, mb_mounted, initial_sel);
        drm_close(&drm);
    } else {
        klog("DRM unavailable; falling through directly to default entry %d", initial_sel);
    }

    if (choice < 0 || choice >= entry_count) choice = 0;
    klog("Selected entry [%d]: %s (kind=%d)", choice, entries[choice].title, entries[choice].kind);

    if (entries[choice].kind == KIND_RECOVERY) {
        flush_bootlog_to_metadata();
        if (mb_mounted) umount2(MB_MNT, MNT_DETACH);
        write_misc_bcb("boot-recovery");
        sync();
        syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                LINUX_REBOOT_CMD_RESTART2, "recovery");
        msleep(1000);
    } else if (entries[choice].kind == KIND_FASTBOOT) {
        flush_bootlog_to_metadata();
        if (mb_mounted) umount2(MB_MNT, MNT_DETACH);
        write_misc_bcb("bootonce-bootloader");
        sync();
        syscall(SYS_reboot, LINUX_REBOOT_MAGIC1, LINUX_REBOOT_MAGIC2,
                LINUX_REBOOT_CMD_RESTART2, "bootloader");
        msleep(1000);
    } else if (entries[choice].kind == KIND_SECONDARY && mb_mounted) {
        if (prepare_secondary_rom(&entries[choice], mb_maj, mb_min) != 0) {
            klog("ERROR: Secondary ROM prep failed; falling back to Primary ROM");
            umount2(MB_MNT, MNT_DETACH);
        }
    } else {
        if (mb_mounted) umount2(MB_MNT, MNT_DETACH);
    }

    flush_bootlog_to_metadata();

    if (kmsg_fd >= 0) {
        close(kmsg_fd);
        kmsg_fd = -1;
    }

    /* Cleanly unmount early pseudo-filesystems so Android first_stage_init sees a pristine boot state */
    umount2("/dev", MNT_DETACH);
    umount2("/sys", MNT_DETACH);
    umount2("/proc", MNT_DETACH);

    argv[0] = NEXT_INIT_PATH;
    execv(NEXT_INIT_PATH, argv);

    /* Last-resort emergency fallback */
    execv("/init.real", argv);
    return 1;
}
