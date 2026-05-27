/*
 * micromount_main.c
 * Minimal PS5 PFS mount brute-forcer
 *
 * -----------------------------------------------------------------------
 * CONFIGURE BELOW:
 *   MM_GAME_ID   - game/title ID (no extension)
 *   MM_STOP_ON_SUCCESS  - 1 to stop after first working combo, 0 to try all
 *   MM_WAIT_AFTER_MOUNT_SEC - seconds to wait before listing (and unmounting)
 * -----------------------------------------------------------------------
 *
 * The payload will:
 *   1. Open /data/<MM_GAME_ID>.pfs
 *   2. Brute-force LVD attach + PFS nmount parameter combinations
 *   3. On each successful mount: wait, list files, unmount
 *   4. Log every attempt (pass/fail) to /data/micromount.log AND stdout
 *
 * No sm_* modules are used. This file is self-contained.
 */

/* =========================================================================
 * CONFIGURATION
 * ========================================================================= */

#define MM_GAME_ID               "PPSA07923"   /* <-- change to your game ID  */
#define MM_STOP_ON_SUCCESS       1             /* 1=stop on first success     */
#define MM_WAIT_AFTER_MOUNT_SEC  10             /* wait before listing dir     */
#define MM_LOG_FILE              "/data/micromount.log"
#define MM_DEEP_BRUTE            0             /* 1=try ALL lvd/nm combos     */

/* =========================================================================
 * INCLUDES
 * ========================================================================= */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

/* =========================================================================
 * DERIVED PATHS
 * ========================================================================= */

#define MM_PFS_FILE    "/data/homebrew/" MM_GAME_ID ".pfs"
#define MM_MOUNT_POINT "/mnt/sandbox/pfsmnt/" MM_GAME_ID "-app0"
/* fallback if sandbox path is unusable */
#define MM_MOUNT_FALLBACK "/data/mm_pfsmnt"

/* =========================================================================
 * AUTHID / PROCESS
 * ========================================================================= */

#define MM_AUTHID_BASE  0x4800000000000006ull

/* =========================================================================
 * LVD IOCTL DEFINITIONS  (mirrored from sm_mount_defs.h / sm_types.h)
 * ========================================================================= */

#define MM_LVD_CTRL_PATH         "/dev/lvdctl"
#define MM_SCE_LVD_IOC_ATTACH_V0 0xC0286D00
#define MM_SCE_LVD_IOC_DETACH    0xC0286D01
#define MM_LVD_ENTRY_TYPE_FILE   1
#define MM_LVD_ENTRY_FLAG_NO_BITMAP 0x1
#define MM_LVD_NODE_WAIT_US      100000
#define MM_LVD_NODE_WAIT_RETRIES 60

typedef struct {
    uint16_t source_type;
    uint16_t flags;
    uint32_t reserved0;
    const char *path;
    uint64_t offset;
    uint64_t size;
    const char *bitmap_path;
    uint64_t bitmap_offset;
    uint64_t bitmap_size;
} mm_lvd_layer_t;

typedef struct {
    uint32_t io_version;   /* 0 */
    int32_t  device_id;    /* -1 = auto */
    uint32_t sector_size;
    uint32_t secondary_unit;
    uint16_t flags;        /* normalized */
    uint16_t image_type;
    uint32_t layer_count;
    uint64_t device_size;
    mm_lvd_layer_t *layers_ptr;
} mm_lvd_attach_t;

typedef struct {
    uint32_t reserved0;
    int32_t  device_id;
    uint8_t  reserved[0x20];
} mm_lvd_detach_t;

/* =========================================================================
 * IOVEC HELPERS  (same as in sm_platform.h)
 * ========================================================================= */

#define MM_IOVEC(x) \
    {(void*)(uintptr_t)(x), \
     ((const char*)(x) == NULL ? 0u : (size_t)(strlen((const char*)(x)) + 1u))}
#define MM_IOVEC_NULL  {NULL, 0}

/* =========================================================================
 * PFS ZERO EKPFS KEY (64 hex chars = 32 zero bytes)
 * ========================================================================= */

#define MM_EKPFS_ZERO \
    "0000000000000000000000000000000000000000000000000000000000000000"

/* =========================================================================
 * BRUTE-FORCE PARAMETER TABLES
 * ========================================================================= */

/*
 * LVD image_type values.
 * 0..0xC are accepted by the kernel validator.
 * 5 = PFS save-data, 7 = UFS download-data, 0 = single.
 * We try 5 first (most likely for a game PFS image), then the rest.
 */
static const uint16_t mm_image_types[] = {
    5, 0, 1, 2, 3, 4, 6, 7, 8, 9, 10, 11, 12
};
#define MM_IMAGE_TYPE_COUNT ((int)(sizeof(mm_image_types)/sizeof(mm_image_types[0])))

/*
 * LVD sector sizes to try (bytes).
 */
static const uint32_t mm_sector_sizes[] = {
    4096, 512, 2048, 8192, 16384
};
#define MM_SECTOR_SIZE_COUNT ((int)(sizeof(mm_sector_sizes)/sizeof(mm_sector_sizes[0])))

/*
 * Raw LVD flags -> the kernel normalises them internally.
 * bit3(0x8): DONT_MAP_BM style,  bit2(0x4): DD/LWFS family,  bit0: RO variant.
 * Most likely for a game PFS: 0x8 (single RW) or 0x9 (single RO).
 */
typedef struct { uint16_t raw; uint16_t norm; } mm_flags_pair_t;
static const mm_flags_pair_t mm_flag_pairs[] = {
    {0x8, 0x14},   /* single RW - primary guess  */
    {0x9, 0x1C},   /* single RO                  */
    {0xC, 0x16},   /* DD/download-data RW        */
    {0xD, 0x1E},   /* DD/download-data RO        */
    {0x0, 0x04},   /* small raw 0 -> norm 4      */
    {0x1, 0x0C},   /* small raw 1 -> norm 12     */
};
#define MM_FLAGS_COUNT ((int)(sizeof(mm_flag_pairs)/sizeof(mm_flag_pairs[0])))

/* secondary_unit options: match sector_size, or fixed 0x10000 (exFAT style) */
#define MM_SECONDARY_UNIT_MATCH_SECTOR 0
#define MM_SECONDARY_UNIT_FIXED        0x10000u

/*
 * PFS nmount fstype strings to try.
 */
static const char *mm_fstypes[] = {
    "pfs", "transaction_pfs", "ppr_pfs"
};
#define MM_FSTYPE_COUNT  ((int)(sizeof(mm_fstypes)/sizeof(mm_fstypes[0])))

/*
 * mkeymode values: SD (save-data), GD (game-disc), AC (content).
 */
static const char *mm_mkeymodes[] = {
    "SD", "GD", "AC"
};
#define MM_MKEYMODE_COUNT ((int)(sizeof(mm_mkeymodes)/sizeof(mm_mkeymodes[0])))

/*
 * budgetid: "game" or "system".
 */
static const char *mm_budgetids[] = {
    "game", "system"
};
#define MM_BUDGETID_COUNT ((int)(sizeof(mm_budgetids)/sizeof(mm_budgetids[0])))

/* =========================================================================
 * LOGGING
 * ========================================================================= */

static FILE *g_logfp = NULL;

static void mm_log_open(void) {
    if (g_logfp)
        return;
    g_logfp = fopen(MM_LOG_FILE, "a");
}

static void mm_log(const char *fmt, ...) {
    va_list ap, ap2;
    char ts[24];
    time_t t = time(NULL);
    struct tm tm_loc;
    if (localtime_r(&t, &tm_loc) != NULL)
        strftime(ts, sizeof(ts), "%H:%M:%S", &tm_loc);
    else
        snprintf(ts, sizeof(ts), "??:??:??");

    va_start(ap, fmt);
    va_copy(ap2, ap);

    /* stdout */
    printf("[MM %s] ", ts);
    vprintf(fmt, ap);
    putchar('\n');
    fflush(stdout);

    /* file */
    if (g_logfp) {
        fprintf(g_logfp, "[MM %s] ", ts);
        vfprintf(g_logfp, fmt, ap2);
        fputc('\n', g_logfp);
        fflush(g_logfp);
    }

    va_end(ap2);
    va_end(ap);
}

static void mm_log_close(void) {
    if (g_logfp) {
        fclose(g_logfp);
        g_logfp = NULL;
    }
}

/* =========================================================================
 * SLEEP HELPER
 * ========================================================================= */

int sceKernelUsleep(unsigned int microseconds);

static void mm_sleep_us(unsigned int us) {
    sceKernelUsleep(us);
}

static void mm_sleep_sec(unsigned int sec) {
    mm_sleep_us(sec * 1000000u);
}

/* =========================================================================
 * MOUNT POINT SETUP
 * ========================================================================= */

static const char *mm_ensure_mount_point(void) {
    /* try primary sandbox path */
    if (mkdir(MM_MOUNT_POINT, 0777) == 0 || errno == EEXIST) {
        mm_log("Mount point: %s", MM_MOUNT_POINT);
        return MM_MOUNT_POINT;
    }
    int saved = errno;

    /* try creating parent directory */
    (void)mkdir("/mnt/sandbox/pfsmnt", 0777);
    if (mkdir(MM_MOUNT_POINT, 0777) == 0 || errno == EEXIST) {
        mm_log("Mount point: %s", MM_MOUNT_POINT);
        return MM_MOUNT_POINT;
    }

    mm_log("Primary mount point %s inaccessible: %s (errno=%d)",
           MM_MOUNT_POINT, strerror(saved), saved);
    mm_log("Falling back to %s", MM_MOUNT_FALLBACK);
    (void)mkdir(MM_MOUNT_FALLBACK, 0777);
    return MM_MOUNT_FALLBACK;
}

/* =========================================================================
 * WAIT FOR /dev/lvdN NODE
 * ========================================================================= */

static bool mm_wait_for_dev_node(const char *devname, bool should_exist) {
    for (int i = 0; i < MM_LVD_NODE_WAIT_RETRIES; i++) {
        struct stat st;
        bool exists = (stat(devname, &st) == 0);
        if (exists == should_exist)
            return true;
        mm_sleep_us(MM_LVD_NODE_WAIT_US);
    }
    return false;
}

/* =========================================================================
 * LVD ATTACH / DETACH
 * ========================================================================= */

/*
 * Returns unit_id (>=0) on success, -1 on failure.
 * devname_out must be at least 16 bytes.
 */
static int mm_lvd_attach(const char *pfs_file, off_t file_size,
                          uint16_t image_type,
                          uint32_t sector_size,
                          uint32_t secondary_unit,
                          uint16_t norm_flags,
                          char *devname_out)
{
    int fd = open(MM_LVD_CTRL_PATH, O_RDWR);
    if (fd < 0) {
        mm_log("  lvd_attach: open %s failed: %s", MM_LVD_CTRL_PATH, strerror(errno));
        return -1;
    }

    mm_lvd_layer_t layer;
    memset(&layer, 0, sizeof(layer));
    layer.source_type = MM_LVD_ENTRY_TYPE_FILE;
    layer.flags       = MM_LVD_ENTRY_FLAG_NO_BITMAP;
    layer.path        = pfs_file;
    layer.offset      = 0;
    layer.size        = (uint64_t)file_size;

    mm_lvd_attach_t req;
    memset(&req, 0, sizeof(req));
    req.io_version    = 0;
    req.device_id     = -1;
    req.sector_size   = sector_size;
    req.secondary_unit= secondary_unit;
    req.flags         = norm_flags;
    req.image_type    = image_type;
    req.layer_count   = 1;
    req.device_size   = (uint64_t)file_size;
    req.layers_ptr    = &layer;

    int ret = ioctl(fd, MM_SCE_LVD_IOC_ATTACH_V0, &req);
    int saved_errno = errno;
    close(fd);

    if (ret != 0) {
        errno = saved_errno;
        /* only log on the first few attempts to avoid log spam */
        return -1;
    }

    int unit_id = req.device_id;
    if (unit_id < 0) {
        mm_log("  lvd_attach: invalid unit id %d", unit_id);
        return -1;
    }

    snprintf(devname_out, 32, "/dev/lvd%d", unit_id);
    if (!mm_wait_for_dev_node(devname_out, true)) {
        mm_log("  lvd_attach: device node did not appear: %s", devname_out);
        /* detach */
        mm_lvd_detach_t det;
        memset(&det, 0, sizeof(det));
        det.device_id = unit_id;
        int dfd = open(MM_LVD_CTRL_PATH, O_RDWR);
        if (dfd >= 0) {
            (void)ioctl(dfd, MM_SCE_LVD_IOC_DETACH, &det);
            close(dfd);
        }
        return -1;
    }

    return unit_id;
}

static void mm_lvd_detach(int unit_id) {
    if (unit_id < 0) return;

    mm_lvd_detach_t det;
    memset(&det, 0, sizeof(det));
    det.device_id = unit_id;

    int fd = open(MM_LVD_CTRL_PATH, O_RDWR);
    if (fd < 0) {
        mm_log("  lvd_detach: open failed: %s", strerror(errno));
        return;
    }
    (void)ioctl(fd, MM_SCE_LVD_IOC_DETACH, &det);
    close(fd);
}

/* =========================================================================
 * UNMOUNT HELPER
 * ========================================================================= */

static void mm_try_unmount(const char *path) {
    struct statfs sfs;
    if (statfs(path, &sfs) != 0)
        return; /* not mounted */
    if (unmount(path, MNT_FORCE) != 0)
        mm_log("  unmount %s failed: %s", path, strerror(errno));
}

/* =========================================================================
 * PFS NMOUNT ATTEMPT
 * ========================================================================= */

/*
 * Returns true on success (nmount returned 0).
 * combo_str is filled with a human-readable description of the combo tried.
 */
static bool mm_try_pfs_nmount(const char *devname,
                               const char *mount_point,
                               const char *fstype,
                               const char *mkeymode,
                               const char *budgetid,
                               bool        sigverify,
                               bool        playgo,
                               bool        disc,
                               bool        use_ekpfs,
                               bool        rdonly,
                               bool        force,
                               char       *combo_str,
                               size_t      combo_sz)
{
    char errmsg[256];
    memset(errmsg, 0, sizeof(errmsg));

    const char *sv  = sigverify ? "1" : "0";
    const char *pg  = playgo   ? "1" : "0";
    const char *dc  = disc     ? "1" : "0";

    snprintf(combo_str, combo_sz,
             "fstype=%s mkeymode=%s budget=%s sv=%s pg=%s disc=%s ekpfs=%s ro=%s force=%s",
             fstype, mkeymode, budgetid, sv, pg, dc,
             use_ekpfs ? "zero" : "none",
             rdonly ? "1" : "0",
             force  ? "1" : "0");

    /* Build iovec table.
     * We use a fixed-size array and an index counter. */
    struct iovec iov[64];
    int n = 0;

#define IOV_STR(key, val) \
    do { iov[n].iov_base = (void*)(uintptr_t)(key); \
         iov[n].iov_len  = strlen(key)+1; n++; \
         if ((val) != NULL) { \
           iov[n].iov_base = (void*)(uintptr_t)(val); \
           iov[n].iov_len  = strlen(val)+1; \
         } else { iov[n].iov_base = NULL; iov[n].iov_len = 0; } \
         n++; } while(0)
#define IOV_NULL(key) \
    do { iov[n].iov_base = (void*)(uintptr_t)(key); \
         iov[n].iov_len  = strlen(key)+1; n++; \
         iov[n].iov_base = NULL; iov[n].iov_len = 0; n++; } while(0)
#define IOV_BUF(key, buf, bufsz) \
    do { iov[n].iov_base = (void*)(uintptr_t)(key); \
         iov[n].iov_len  = strlen(key)+1; n++; \
         iov[n].iov_base = (void*)(buf); \
         iov[n].iov_len  = (bufsz); n++; } while(0)

    IOV_STR("from",       devname);
    IOV_STR("fspath",     mount_point);
    IOV_STR("fstype",     fstype);
    IOV_STR("sigverify",  sv);
    IOV_STR("mkeymode",   mkeymode);
    IOV_STR("budgetid",   budgetid);
    IOV_STR("playgo",     pg);
    IOV_STR("disc",       dc);
    if (use_ekpfs) {
        IOV_STR("ekpfs",  MM_EKPFS_ZERO);
    }
    IOV_NULL("async");
    IOV_NULL("noatime");
    IOV_NULL("automounted");
    IOV_BUF( "errmsg",    errmsg, sizeof(errmsg));
    if (force) {
        IOV_NULL("force");
    }

#undef IOV_STR
#undef IOV_NULL
#undef IOV_BUF

    unsigned int mflags = rdonly ? MNT_RDONLY : 0u;

    int rc = nmount(iov, (unsigned int)n, (int)mflags);
    if (rc == 0)
        return true;

    /* log the error message from the kernel if available */
    if (errmsg[0] != '\0')
        mm_log("  FAIL [%s] errmsg: %s (errno=%d %s)",
               combo_str, errmsg, errno, strerror(errno));
    /* else: caller will log the brief failure */

    return false;
}

/* =========================================================================
 * DIRECTORY LISTING
 * ========================================================================= */

static void mm_list_dir(const char *path) {
    DIR *d = opendir(path);
    if (!d) {
        mm_log("  list_dir: opendir(%s) failed: %s", path, strerror(errno));
        return;
    }

    mm_log("  Directory listing: %s", path);
    int count = 0;
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' &&
            (e->d_name[1] == '\0' ||
             (e->d_name[1] == '.' && e->d_name[2] == '\0')))
            continue;

        char full[1024];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);
        struct stat st;
        if (stat(full, &st) == 0) {
            const char *type = S_ISDIR(st.st_mode) ? "DIR"  :
                               S_ISREG(st.st_mode) ? "FILE" : "OTHER";
            mm_log("    [%s] %s  (%lld bytes)",
                   type, e->d_name, (long long)st.st_size);
        } else {
            mm_log("    [?  ] %s  (stat failed: %s)", e->d_name, strerror(errno));
        }
        count++;
    }
    closedir(d);
    mm_log("  Total entries: %d", count);
}

/* =========================================================================
 * BRUTE-FORCE ENGINE
 * ========================================================================= */

/*
 * One complete brute-force pass.
 * Returns the number of successful mounts observed.
 */
static int mm_brute_force(const char *pfs_file, off_t file_size,
                           const char *mount_point)
{
    int successes = 0;
    int total_lvd_tries   = 0;
    int total_lvd_success = 0;
    int total_nm_tries    = 0;
    int total_nm_success  = 0;

    /* ---- determine iteration depth ---- */
    int max_image_types   = MM_DEEP_BRUTE ? MM_IMAGE_TYPE_COUNT : 4;  /* 5,0,1,7 */
    int max_sector_sizes  = MM_DEEP_BRUTE ? MM_SECTOR_SIZE_COUNT : 2;  /* 4k, 512 */
    int max_flags         = MM_DEEP_BRUTE ? MM_FLAGS_COUNT : 2;        /* 0x8,0x9 */
    int secondary_modes   = MM_DEEP_BRUTE ? 2 : 1;                    /* 0=match, 1=0x10000 */

    int max_fstypes       = MM_FSTYPE_COUNT;   /* always try all 3 */
    int max_mkeymodes     = MM_DEEP_BRUTE ? MM_MKEYMODE_COUNT : 2;     /* SD, GD */
    int max_budgetids     = MM_BUDGETID_COUNT; /* always try both */

    mm_log("=== BRUTE FORCE START: %s -> %s ===", pfs_file, mount_point);
    mm_log("    deep=%d  stop_on_success=%d", MM_DEEP_BRUTE, MM_STOP_ON_SUCCESS);

    /* ================================================================
     * Outer loop: LVD attach parameters
     * ================================================================ */
    for (int it = 0; it < max_image_types && !(MM_STOP_ON_SUCCESS && successes); it++) {
    for (int is = 0; is < max_sector_sizes && !(MM_STOP_ON_SUCCESS && successes); is++) {
    for (int ifp = 0; ifp < max_flags && !(MM_STOP_ON_SUCCESS && successes); ifp++) {
    for (int isu = 0; isu < secondary_modes && !(MM_STOP_ON_SUCCESS && successes); isu++) {

        uint16_t image_type    = mm_image_types[it];
        uint32_t sector_size   = mm_sector_sizes[is];
        uint16_t norm_flags    = mm_flag_pairs[ifp].norm;
        uint16_t raw_flags     = mm_flag_pairs[ifp].raw;
        uint32_t secondary_unit= (isu == 0) ? sector_size : MM_SECONDARY_UNIT_FIXED;

        char devname[32] = {0};
        total_lvd_tries++;

        int unit_id = mm_lvd_attach(pfs_file, file_size,
                                     image_type, sector_size,
                                     secondary_unit, norm_flags,
                                     devname);
        if (unit_id < 0) {
            /* LVD attach failed; skip all nmount combos for this set */
            continue;
        }

        total_lvd_success++;
        mm_log("--- LVD OK: unit=%d dev=%s imgtype=%u sec=%u sec2=%u rawflags=0x%X normflags=0x%X",
               unit_id, devname, image_type, sector_size, secondary_unit,
               (unsigned)raw_flags, (unsigned)norm_flags);

        /* ============================================================
         * Inner loop: nmount / PFS parameters
         * ============================================================ */
        bool detach_needed = true;

        for (int ift = 0; ift < max_fstypes && !(MM_STOP_ON_SUCCESS && successes); ift++) {
        for (int imk = 0; imk < max_mkeymodes && !(MM_STOP_ON_SUCCESS && successes); imk++) {
        for (int ibu = 0; ibu < max_budgetids && !(MM_STOP_ON_SUCCESS && successes); ibu++) {

            /* sigverify/playgo/disc presets:
             *   0: sv=0 pg=0 disc=0  (most likely)
             *   1: sv=0 pg=0 disc=1
             *   2: sv=0 pg=1 disc=0
             *   3: sv=1 pg=0 disc=0  (requires valid sig, usually fails)
             */
            int max_spd = MM_DEEP_BRUTE ? 4 : 1;
            for (int ispd = 0; ispd < max_spd && !(MM_STOP_ON_SUCCESS && successes); ispd++) {

                bool sv   = (ispd == 3);
                bool pg   = (ispd == 2);
                bool disc = (ispd == 1);

                int max_ekpfs = MM_DEEP_BRUTE ? 2 : 2; /* always try both */
                for (int iek = 0; iek < max_ekpfs && !(MM_STOP_ON_SUCCESS && successes); iek++) {
                for (int iro = 0; iro < 2 && !(MM_STOP_ON_SUCCESS && successes); iro++) {

                    bool use_ekpfs = (iek == 0);   /* try with ekpfs first */
                    bool rdonly    = (iro == 1);

                    /* try without force first, then with force */
                    int max_force = MM_DEEP_BRUTE ? 2 : 2;
                    for (int ifo = 0; ifo < max_force && !(MM_STOP_ON_SUCCESS && successes); ifo++) {
                        bool force = (ifo == 1);

                        char combo[512];
                        total_nm_tries++;

                        bool ok = mm_try_pfs_nmount(devname, mount_point,
                                                     mm_fstypes[ift],
                                                     mm_mkeymodes[imk],
                                                     mm_budgetids[ibu],
                                                     sv, pg, disc,
                                                     use_ekpfs, rdonly, force,
                                                     combo, sizeof(combo));
                        if (ok) {
                            total_nm_success++;
                            successes++;
                            mm_log("*** SUCCESS combo #%d ***", successes);
                            mm_log("    LVD: imgtype=%u sec=%u sec2=%u rawflags=0x%X",
                                   image_type, sector_size, secondary_unit,
                                   (unsigned)raw_flags);
                            mm_log("    NM:  %s", combo);
                            mm_log("    dev=%s -> %s", devname, mount_point);

                            /* wait and list */
                            mm_log("Waiting %d sec before listing...", MM_WAIT_AFTER_MOUNT_SEC);
                            mm_sleep_sec((unsigned)MM_WAIT_AFTER_MOUNT_SEC);
                            mm_list_dir(mount_point);

                            /* unmount */
                            if (unmount(mount_point, MNT_FORCE) != 0)
                                mm_log("  unmount failed: %s", strerror(errno));
                            else
                                mm_log("  unmounted OK");

                            /* If stop on success, also signal outer loops */
                            if (MM_STOP_ON_SUCCESS)
                                goto done_mount_attempts;

                        } else {
                            /* brief log only – full errmsg already logged inside */
                            mm_log("  FAIL #%d: LVD imgtype=%u sec=%u fls=0x%X | %s",
                                   total_nm_tries, image_type, sector_size,
                                   (unsigned)raw_flags, combo);
                        }
                    } /* force */
                } /* rdonly */
                } /* ekpfs */
            } /* sigverify/playgo/disc */

        } /* budgetid */
        } /* mkeymode */
        } /* fstype */

done_mount_attempts:
        if (detach_needed) {
            mm_lvd_detach(unit_id);
            mm_log("--- LVD unit=%d detached", unit_id);
        }

    } /* secondary_unit */
    } /* flags */
    } /* sector_size */
    } /* image_type */

    mm_log("=== BRUTE FORCE DONE: lvd_tries=%d lvd_ok=%d nm_tries=%d nm_ok=%d ===",
           total_lvd_tries, total_lvd_success, total_nm_tries, total_nm_success);

    return successes;
}

/* =========================================================================
 * MAIN
 * ========================================================================= */

int sceUserServiceInitialize(void *);
void sceUserServiceTerminate(void);
int sceAppInstUtilInitialize(void);

int main(void) {
    /* Elevate privileges */
    kernel_set_ucred_authid(-1, MM_AUTHID_BASE);

    /* Set process name */
    syscall(SYS_thr_set_name, -1, "micromount.elf");

    /* Open log */
    (void)mkdir("/data", 0777);
    mm_log_open();

    /* Init SCE services (minimal set) */
    sceUserServiceInitialize(NULL);
    sceAppInstUtilInitialize();

    mm_log("micromount.elf starting");
    mm_log("Game ID   : %s", MM_GAME_ID);
    mm_log("PFS file  : %s", MM_PFS_FILE);
    mm_log("Mount pt  : %s", MM_MOUNT_POINT);
    mm_log("Deep brute: %s", MM_DEEP_BRUTE ? "YES" : "NO (set MM_DEEP_BRUTE=1 for full scan)");

    /* Verify PFS file exists and get size */
    struct stat st;
    if (stat(MM_PFS_FILE, &st) != 0) {
        mm_log("ERROR: stat(%s) failed: %s", MM_PFS_FILE, strerror(errno));
        mm_log("Ensure /data/%s.pfs exists on the PS5.", MM_GAME_ID);
        mm_log_close();
        sceUserServiceTerminate();
        return 1;
    }
    if (st.st_size <= 0) {
        mm_log("ERROR: %s is empty or has invalid size %lld",
               MM_PFS_FILE, (long long)st.st_size);
        mm_log_close();
        sceUserServiceTerminate();
        return 1;
    }
    mm_log("PFS file size: %lld bytes (%.2f MiB)",
           (long long)st.st_size,
           (double)st.st_size / (1024.0 * 1024.0));

    /* Ensure mount point exists */
    const char *mount_point = mm_ensure_mount_point();

    /* Unmount anything currently at the mount point first */
    mm_try_unmount(mount_point);

    /* Run brute force */
    int successes = mm_brute_force(MM_PFS_FILE, st.st_size, mount_point);

    if (successes == 0)
        mm_log("No working combination found. Check logs for hints.");
    else
        mm_log("Done. %d successful mount(s) found.", successes);

    mm_log("micromount.elf finished.");
    mm_log_close();
    sceUserServiceTerminate();
    return 0;
}

