/*
 * =============================================================================
 * micromount_main.c
 * PS5 PFS Mount Parameter Discovery Tool  —  crash-resumable brute-forcer
 * =============================================================================
 *
 * PURPOSE
 * -------
 * The PS5 Playstation File System (PFS) requires a precise combination of LVD
 * (Logical Volume Device) attach parameters and nmount(2) options in order to
 * successfully mount a game image extracted to a .pfs file.  The exact values
 * differ per title and are not publicly documented.  This tool systematically
 * tries every known-valid combination of those parameters until one works,
 * effectively "brute-forcing" the mount settings for any given game image.
 *
 * WHY THIS APPROACH
 * -----------------
 * Mounting a PFS image involves two independent layers, each with its own
 * opaque kernel parameters:
 *
 *   1. LVD attach  (/dev/lvdctl ioctl)
 *      Maps a raw .pfs file as a block device (/dev/lvdN).  The kernel
 *      validates image_type, sector_size, secondary_unit and a flags field
 *      whose meaning is partially reversed-engineered.  Wrong values cause
 *      the ioctl to fail silently or produce an unusable block device.
 *
 *   2. PFS nmount  (nmount(2) syscall)
 *      Mounts the block device as a PS5 filesystem.  Beyond the standard
 *      "from"/"fspath"/"fstype" fields, the PFS VFS driver inspects several
 *      proprietary options (mkeymode, budgetid, sigverify, playgo, disc,
 *      ekpfs) whose legal values are title-class-dependent.
 *
 * Because neither layer documents which combination applies to a given title,
 * and because the kernel may panic during incorrect mount attempts, an
 * exhaustive search is the only reliable method when keys or metadata are
 * unavailable.
 *
 * CRASH TOLERANCE & RESUMABILITY
 * --------------------------------
 * The PS5 kernel can panic mid-operation (especially during filesystem probing
 * or stat on certain PFS-internal files like eboot.bin).  To survive repeated
 * crashes without losing progress, this tool implements a two-file persistence
 * scheme under /data/micromount/<GAME_ID>/:
 *
 *   scan_logs.log  — append-only human-readable log.  Every run appends a
 *                    clearly delimited "RUN START … RUN END" block so the full
 *                    history of all attempts across all reboots is preserved.
 *                    Writes are immediately flushed + fsync'd so no data is
 *                    lost in a crash.
 *
 *   attempts.jsonl — append-only JSONL state machine.  Each line is a JSON
 *                    object representing a single state transition for one
 *                    attempt (status: "start" | "fail" | "success" |
 *                    "crash_assumed").  On the next boot the entire file is
 *                    replayed in-order to reconstruct which attempts are done
 *                    and which were interrupted by a crash.
 *
 * CORRELATION IDs (cid)
 * ----------------------
 * Each attempt is assigned a unique correlation ID of the form:
 *
 *   <run_id>-A<7-digit-attempt-index>
 *   e.g.  run-1779193249-pid-111-A0000017
 *
 * The cid appears in both scan_logs.log and attempts.jsonl, allowing any log
 * line to be cross-referenced with its full parameter record in the JSONL file
 * and vice-versa.
 *
 * RESUME LOGIC
 * ------------
 * On startup the tool:
 *   a) Builds the full ordered list of (LVD params × nmount params) combos
 *      (the "scan plan") — this is deterministic and always generates the
 *      same attempt indices for the same config flags.
 *   b) Replays attempts.jsonl to mark which attempt indices are complete.
 *   c) For any attempt index that has a "start" event but no terminal event,
 *      appends a "crash_assumed" event (the kernel must have crashed after
 *      the start was written but before the result was written).
 *   d) Logs a summary: completed/total, recovered crashes, next pending index
 *      and its full decoded parameter set so the operator can see exactly
 *      where the scan will resume.
 *   e) Skips all already-completed indices in the scan loops and continues
 *      from the first pending attempt.
 *
 * SCAN PARAMETER SPACE
 * --------------------
 * In non-deep mode (MM_DEEP_BRUTE=0, default) the tool tries:
 *   LVD: 4 image types × 2 sector sizes × 2 flag pairs × 1 secondary mode
 *        = 16 LVD combos
 *   NM:  3 fstypes × 2 mkeymodes × 2 budgetids × 1 spd preset × 2 ekpfs
 *        × 2 rdonly × 2 force = 96 nmount combos per LVD attach
 *   Total: 1,536 attempts
 *
 * In deep mode (MM_DEEP_BRUTE=1) all table entries are used:
 *   13 × 5 × 6 × 2 × 3 × 3 × 2 × 4 × 2 × 2 × 2 = ~112,320 attempts
 *
 * DIRECTORY LISTING SAFETY
 * -------------------------
 * After a successful mount the tool lists the root of the mounted filesystem.
 * Some PS5-internal files (notably eboot.bin) trigger a kernel panic when
 * stat(2) is called on them from outside a proper game process context.
 * The listing therefore:
 *   - Logs the full path BEFORE calling stat so the last log line before a
 *     crash identifies exactly which file caused it.
 *   - Honours the MM_SKIP_EBOOT_STATS flag: when set, stat is skipped for
 *     eboot.bin and eboot.elf and the entry is logged as [SKIP] instead.
 *
 * OUTPUT FILES
 * ------------
 * All output lives under:  /data/micromount/<MM_GAME_ID>/
 *
 *   scan_logs.log   Human-readable, append-only, unbuffered.
 *                   Log format: [MM HH:MM:SS <run_id>] <message>
 *
 *   attempts.jsonl  Machine-readable, append-only, unbuffered.
 *                   One JSON object per line, fields:
 *                     ts, run, cid, op, attempt_index, total_attempts,
 *                     lvd_index, total_lvd, status, params{...},
 *                     errno, err, note
 *
 * CONFIGURATION DEFINES  (top of file)
 * -------------------------------------
 *   MM_GAME_ID              Title ID string, e.g. "PPSA07923"
 *   MM_STOP_ON_SUCCESS      1 = stop after first working combo (default)
 *                           0 = continue and log all working combos
 *   MM_SKIP_UNMOUNT_ON_SUCCESS
 *                           1 = keep the first successful mount active and
 *                               leave its LVD attachment in place
 *                           0 = unmount after post-mount actions
 *   MM_WAIT_AFTER_MOUNT_SEC Seconds to wait after a successful mount before
 *                           listing the directory (default 15)
 *   MM_DEEP_BRUTE           0 = fast scan (1,536 attempts)
 *                           1 = full scan (all table combinations)
 *   MM_LIST_AFTER_MOUNT     1 = list mounted files before benchmark
 *                           0 = skip listing entirely
 *   MM_LIST_RECURSIVE       1 = walk the entire mounted tree recursively
 *                           0 = list the root directory only
 *   MM_BENCH_ENABLED        1 = run a read-speed benchmark after listing
 *                           0 = skip benchmark
 *   MM_BENCH_TARGET_PATH    Empty string = benchmark mounted tree
 *                           Non-empty = benchmark one specific file only.
 *                           Absolute paths are used as-is; relative paths are
 *                           resolved against the mount root first, then
 *                           /data/homebrew/.
 *   MM_BENCH_PASSES         Number of full-tree read passes for the benchmark
 *                           (default 10); average and median are reported
 *   MM_BENCH_BUF_SIZE       Read buffer size in bytes (default 256 KiB)
 *   mm_forbidden_rel_paths  Array of paths relative to the mount root whose
 *                           stat() and open() calls are skipped.  Extend this
 *                           list as new crash-causing files are discovered.
 *
 * SELF-CONTAINED
 * --------------
 * No sm_* ShadowMount modules are used.  The file links only against the PS5
 * SDK libc stubs, ps5/kernel.h for kernel_set_ucred_authid, and a small set
 * of SCE service functions declared as forward references.
 * =============================================================================
 */

/* =========================================================================
 * CONFIGURATION
 * ========================================================================= */

#define MM_GAME_ID               "PPSA07923"   /* <-- change to your game ID  */
#define MM_STOP_ON_SUCCESS       1             /* 1=stop on first success     */
#define MM_SKIP_UNMOUNT_ON_SUCCESS 1           /* 1=keep first successful mount active */
#define MM_WAIT_AFTER_MOUNT_SEC  2             /* wait before listing dir     */
#define MM_DEEP_BRUTE            0             /* 1=try ALL lvd/nm combos     */
#define MM_LIST_AFTER_MOUNT      0             /* 1=list mounted fs before bench */
#define MM_LIST_RECURSIVE        1             /* 1=list mounted fs recursively*/
#define MM_BENCH_ENABLED         1             /* 1=run read benchmark after list */
#define MM_BENCH_TARGET_PATH     "PPSA0792.ffpkg" /* empty=mounted tree, else single file */
#define MM_BENCH_PASSES          1             /* number of full-tree read passes */
#define MM_BENCH_BUF_SIZE        (4*1024)      /* read buffer size (bytes)    */
#define MM_BENCH_FILE_TIMEOUT_SEC 300            /* per-file read timeout (secs) */
#define MM_BENCH_TOTAL_TIMEOUT_SEC 300          /* watchdog for whole benchmark */
#define MM_LIST_STAT_TIMEOUT_SEC  5            /* per-file stat timeout (secs) */
#define MM_USE_SANDBOX_MOUNT_BASE 0            /* 0=prefer /data mount base (safer) */
#define MM_PRE_UNMOUNT_BASE_PATH  0            /* 1=try unmount(base) at startup */
#define MM_PRE_UNMOUNT_ATTEMPT_MP 0            /* 1=try unmount(attempt_mp) before mount */
#define MM_OPTIMIZED_MODE         3            /* 0=off, 1=conservative quick, 2=aggressive quick, 3=representative sampled */
#define MM_KSTUFFLITE_PROBE       1            /* 1=try a kstuff-lite-style probe first */

/* =========================================================================
 * FORBIDDEN FILES  (paths relative to the mounted content root, leading /)
 *
 * stat() and open() are skipped for any file whose path, relative to the
 * mount root, matches one of these entries (case-insensitive).
 * The goal is to discover which files crash the kernel: run once with an
 * empty list, note the last "stat-pre" log line before the panic, add that
 * path here, repeat until the full tree can be walked safely.
 * ========================================================================= */
static const char *mm_forbidden_rel_paths[] = {
    "/eboot.bin",       /* crashes kernel on stat() outside a game process */
    /* add more as discovered, e.g.:  "/sce_sys/param.sfo" */
};
#define MM_FORBIDDEN_COUNT \
    ((int)(sizeof(mm_forbidden_rel_paths)/sizeof(mm_forbidden_rel_paths[0])))

/* =========================================================================
 * INCLUDES
 * ========================================================================= */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <setjmp.h>
#include <signal.h>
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
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <ps5/kernel.h>

/* =========================================================================
 * DERIVED PATHS
 * ========================================================================= */

#define MM_PFS_FILE    "/data/homebrew/" MM_GAME_ID ".pfs"
#define MM_MOUNT_POINT_PREFIX "/mnt/sandbox/pfsmnt/"
/* fallback if sandbox path is unusable */
#define MM_MOUNT_FALLBACK_ROOT "/data/homebrew"
#define MM_MOUNT_FALLBACK_PREFIX MM_MOUNT_FALLBACK_ROOT "/" MM_GAME_ID

#define MM_LOG_BASE_DIR  "/data/micromount/" MM_GAME_ID
#define MM_SCAN_LOG_FILE MM_LOG_BASE_DIR "/scan_logs.log"
#define MM_ATTEMPTS_FILE MM_LOG_BASE_DIR "/attempts.jsonl"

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
    5, 0, 2, 1, 3, 4, 6, 7, 8, 9, 10, 11, 12
};
#define MM_IMAGE_TYPE_COUNT ((int)(sizeof(mm_image_types)/sizeof(mm_image_types[0])))
#define MM_SHALLOW_IMAGE_TYPE_COUNT 3

/*
 * LVD sector sizes to try (bytes).
 *
 * For raw PFS work, 512-byte sectors with a fixed 64 KiB secondary unit are a
 * strong first guess, while 32 KiB is the runtime default and 64 KiB directly
 * matches images created with `--block-size 65536`.
 */
static const uint32_t mm_sector_sizes[] = {
    512, 32768, 65536, 4096, 2048, 8192, 16384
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

typedef struct {
    uint16_t image_type;
    uint32_t sector_size;
    bool fixed_secondary_unit;
    uint16_t raw_flags;
    const char *fstype;
    const char *mkeymode;
    const char *budgetid;
    bool rdonly;
    bool force;
} mm_representative_mount_t;

/*
 * MM_OPTIMIZED_MODE=3 keeps only a very small, deliberately ordered set of
 * mount combinations.  Front-load profiles that better match unsigned PS4/PS5
 * `.ffpfs` images built with a 64 KiB block size: pfs + zero ekpfs +
 * mkeymode=SD + budgetid=game, with image_type 0/5 first and a fixed 64 KiB
 * secondary unit where appropriate.
 */
static const mm_representative_mount_t mm_representative_mounts[] = {
    {0,   512, true,  0x9, "pfs",             "AC", "game",   true,  false}, /* OK content-key fallback before older GD/system path */
    {5,   512, true,  0x9, "pfs",             "GD", "system", true,  false}, /* OK legacy kstuff-lite-inspired fallback */
    {0,   512, true,  0x9, "pfs",             "SD", "game",   true,  false}, /* closest to strict 512/64K single-profile guess */
    {0, 32768, false, 0x9, "pfs",             "SD", "game",   true,  false}, /* repo default PFS sector */
    {0, 65536, false, 0x9, "pfs",             "SD", "game",   true,  false}, /* exact match for 64 KiB block images */
    {5,   512, true,  0x9, "pfs",             "SD", "game",   true,  false}, /* image_type=5 fallback with same mount class */
    {5, 32768, false, 0x9, "pfs",             "SD", "game",   true,  false}, /* save-data style attach + default PFS sector */
    {0,   512, true,  0x8, "pfs",             "SD", "game",   false, false}, /* same profile without RO/raw0x9 coupling */
    {5,   512, true,  0x8, "pfs",             "SD", "game",   false, false}, /* image_type=5 RW counterpart */
    {0, 32768, false, 0x9, "transaction_pfs", "SD", "game",   true,  false}, /* transactional fallback, keep same core knobs */
    {2,   512, true,  0x9, "pfs",             "SD", "game",   true,  false}, /* keep one img=2 sample after preferred families */
    {2,   512, true,  0x8, "transaction_pfs", "SD", "game",   false, false}, /* last representative alt family */
};
#define MM_REPRESENTATIVE_MOUNT_COUNT ((int)(sizeof(mm_representative_mounts)/sizeof(mm_representative_mounts[0])))

/* =========================================================================
 * LOGGING
 * ========================================================================= */

typedef struct {
    int max_image_types;
    int max_sector_sizes;
    int max_flags;
    int secondary_modes;
    int max_fstypes;
    int max_mkeymodes;
    int max_budgetids;
    int max_spd;
    int max_ekpfs;
    int max_rdonly;
    int max_force;
    int total_lvd_max;
    int raw_nm_per_lvd;
    int total_nm_per_lvd;
    int total_nm_max;
    int min_nm_per_lvd;
    int max_nm_per_lvd;
    int total_pruned;
    struct mm_lvd_combo *lvd_combos;
    struct mm_nm_candidate *nm_candidates;
} mm_scan_plan_t;

typedef struct mm_nm_candidate {
    uint8_t ift;
    uint8_t imk;
    uint8_t ibu;
    uint8_t ispd;
    uint8_t iek;
    uint8_t iro;
    uint8_t ifo;
} mm_nm_candidate_t;

typedef struct mm_lvd_combo {
    uint8_t it;
    uint8_t is;
    uint8_t ifp;
    uint8_t isu;
    int nm_offset;
    int nm_count;
} mm_lvd_combo_t;

typedef struct {
    bool *done;
    bool *started;
    int total;
    int completed;
    int recovered_crashes;
} mm_attempt_tracker_t;

static FILE *g_scan_logfp = NULL;
static FILE *g_attempts_fp = NULL;
static char g_run_id[64];
static char g_active_cid[96];
static char g_exec_id[6];
static char g_mount_point_base[PATH_MAX];
static char g_mount_fallback_base[PATH_MAX];
static mm_attempt_tracker_t g_tracker = {0};

static void mm_init_exec_id_and_mount_base(void) {
    unsigned int seed = (unsigned int)time(NULL) ^ (unsigned int)getpid();
    srand(seed);

    int id = rand() % 100000;
    snprintf(g_exec_id, sizeof(g_exec_id), "%05d", id);

    snprintf(g_mount_point_base, sizeof(g_mount_point_base), "%s%s-%s",
             MM_MOUNT_POINT_PREFIX, MM_GAME_ID, g_exec_id);
    snprintf(g_mount_fallback_base, sizeof(g_mount_fallback_base), "%s-%s",
             MM_MOUNT_FALLBACK_PREFIX, g_exec_id);
}

static void mm_flush_file(FILE *fp) {
    if (!fp)
        return;
    fflush(fp);
    int fd = fileno(fp);
    if (fd >= 0)
        (void)fsync(fd);
}

static void mm_build_run_id(void) {
    time_t now = time(NULL);
    snprintf(g_run_id, sizeof(g_run_id), "run-%lld-pid-%d",
             (long long)now, (int)getpid());
}

static void mm_ensure_log_dirs(void) {
    (void)mkdir("/data", 0777);
    (void)mkdir("/data/micromount", 0777);
    (void)mkdir(MM_MOUNT_FALLBACK_ROOT, 0777);
    (void)mkdir(MM_LOG_BASE_DIR, 0777);
}

static void mm_log_open(void) {
    if (g_scan_logfp)
        return;
    g_scan_logfp = fopen(MM_SCAN_LOG_FILE, "a");
    if (g_scan_logfp)
        setvbuf(g_scan_logfp, NULL, _IONBF, 0);
    setvbuf(stdout, NULL, _IONBF, 0);
}

static void mm_log(const char *fmt, ...) {
    va_list ap;
    char ts[24];
    char msg[3072];
    time_t t = time(NULL);
    struct tm tm_loc;
    if (localtime_r(&t, &tm_loc) != NULL)
        strftime(ts, sizeof(ts), "%H:%M:%S", &tm_loc);
    else
        snprintf(ts, sizeof(ts), "??:??:??");

    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);

    /* Single printf call — whole line is pre-built so concurrent parent/child
     * writes produce at most one interleaved line, not individual characters. */
    printf("[MM %s] %s\n", ts, msg);
    fflush(stdout);

    /* file */
    if (g_scan_logfp) {
        fprintf(g_scan_logfp, "[MM %s %s] %s\n",
                ts, g_run_id[0] ? g_run_id : "run-unknown", msg);
        mm_flush_file(g_scan_logfp);
    }
}

static void mm_log_close(void) {
    if (g_scan_logfp) {
        fclose(g_scan_logfp);
        g_scan_logfp = NULL;
    }
}

static void mm_attempts_open_append(void) {
    if (g_attempts_fp)
        return;
    g_attempts_fp = fopen(MM_ATTEMPTS_FILE, "a");
    if (g_attempts_fp)
        setvbuf(g_attempts_fp, NULL, _IONBF, 0);
}

static void mm_attempts_close(void) {
    if (g_attempts_fp) {
        fclose(g_attempts_fp);
        g_attempts_fp = NULL;
    }
}

static bool mm_is_terminal_attempt_status(const char *status) {
    return strcmp(status, "success") == 0 ||
           strcmp(status, "fail") == 0 ||
           strcmp(status, "crash_assumed") == 0 ||
           strcmp(status, "pruned") == 0;
}

static void mm_extract_json_string(const char *line, const char *key, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":\"", key);
    const char *p = strstr(line, pat);
    if (!p) return;
    p += strlen(pat);
    size_t i = 0;
    while (*p && *p != '"' && i + 1 < out_sz) {
        if (*p == '\\' && p[1] != '\0')
            p++;
        out[i++] = *p++;
    }
    out[i] = '\0';
}

static int mm_extract_json_int(const char *line, const char *key, int defv) {
    char pat[64];
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    const char *p = strstr(line, pat);
    if (!p)
        return defv;
    p += strlen(pat);
    return atoi(p);
}

static void mm_tracker_reset(int total_attempts) {
    free(g_tracker.done);
    free(g_tracker.started);
    memset(&g_tracker, 0, sizeof(g_tracker));
    g_tracker.total = total_attempts;
    g_tracker.done = (bool *)calloc((size_t)total_attempts, sizeof(bool));
    g_tracker.started = (bool *)calloc((size_t)total_attempts, sizeof(bool));
}

static void mm_tracker_load_from_attempts_file(int total_attempts) {
    mm_tracker_reset(total_attempts);
    FILE *fp = fopen(MM_ATTEMPTS_FILE, "r");
    if (!fp)
        return;

    char line[4096];
    char status[64];
    while (fgets(line, sizeof(line), fp) != NULL) {
        int idx = mm_extract_json_int(line, "attempt_index", -1);
        if (idx < 1 || idx > total_attempts)
            continue;
        mm_extract_json_string(line, "status", status, sizeof(status));
        int z = idx - 1;
        if (strcmp(status, "start") == 0) {
            if (!g_tracker.done[z])
                g_tracker.started[z] = true;
        } else if (mm_is_terminal_attempt_status(status)) {
            if (!g_tracker.done[z]) {
                g_tracker.done[z] = true;
                g_tracker.completed++;
            }
            g_tracker.started[z] = false;
        }
    }
    fclose(fp);
}

static void mm_json_escape(const char *in, char *out, size_t out_sz) {
    if (!out || out_sz == 0)
        return;
    out[0] = '\0';
    if (!in)
        return;
    size_t j = 0;
    for (size_t i = 0; in[i] != '\0' && j + 2 < out_sz; i++) {
        char c = in[i];
        if (c == '"' || c == '\\') {
            out[j++] = '\\';
            out[j++] = c;
        } else if (c == '\n') {
            out[j++] = '\\';
            out[j++] = 'n';
        } else if ((unsigned char)c < 0x20) {
            out[j++] = ' ';
        } else {
            out[j++] = c;
        }
    }
    out[j] = '\0';
}

static void mm_attempt_log_event(const char *cid,
                                 int attempt_index,
                                 int total_attempts,
                                 int lvd_index,
                                 int total_lvd,
                                 uint16_t image_type,
                                 uint32_t sector_size,
                                 uint32_t secondary_unit,
                                 uint16_t raw_flags,
                                 uint16_t norm_flags,
                                 const char *fstype,
                                 const char *mkeymode,
                                 const char *budgetid,
                                 bool sigverify,
                                 bool playgo,
                                 bool disc,
                                 bool use_ekpfs,
                                 bool rdonly,
                                 bool force,
                                 const char *status,
                                 int err_no,
                                 const char *err_msg,
                                 const char *note)
{
    if (!g_attempts_fp)
        return;

    char esc_err[512];
    char esc_note[512];
    mm_json_escape(err_msg ? err_msg : "", esc_err, sizeof(esc_err));
    mm_json_escape(note ? note : "", esc_note, sizeof(esc_note));

    fprintf(g_attempts_fp,
            "{\"ts\":%lld,\"run\":\"%s\",\"cid\":\"%s\",\"op\":\"nmount\","
            "\"attempt_index\":%d,\"total_attempts\":%d,\"lvd_index\":%d,\"total_lvd\":%d,"
            "\"status\":\"%s\",\"params\":{\"image_type\":%u,\"sector_size\":%u,\"secondary_unit\":%u,"
            "\"raw_flags\":%u,\"norm_flags\":%u,\"fstype\":\"%s\",\"mkeymode\":\"%s\",\"budgetid\":\"%s\","
            "\"sigverify\":%d,\"playgo\":%d,\"disc\":%d,\"use_ekpfs\":%d,\"rdonly\":%d,\"force\":%d},"
            "\"errno\":%d,\"err\":\"%s\",\"note\":\"%s\"}\n",
            (long long)time(NULL), g_run_id, cid,
            attempt_index, total_attempts, lvd_index, total_lvd,
            status,
            (unsigned)image_type, (unsigned)sector_size, (unsigned)secondary_unit,
            (unsigned)raw_flags, (unsigned)norm_flags,
            fstype ? fstype : "", mkeymode ? mkeymode : "", budgetid ? budgetid : "",
            sigverify ? 1 : 0, playgo ? 1 : 0, disc ? 1 : 0,
            use_ekpfs ? 1 : 0, rdonly ? 1 : 0, force ? 1 : 0,
            err_no, esc_err, esc_note);
    mm_flush_file(g_attempts_fp);
}

static void mm_attempt_mark_recovered_crashes(void) {
    for (int i = 0; i < g_tracker.total; i++) {
        if (!g_tracker.done[i] && g_tracker.started[i]) {
            char cid[96];
            snprintf(cid, sizeof(cid), "%s-recover-A%07d", g_run_id, i + 1);
            mm_attempt_log_event(cid,
                                 i + 1, g_tracker.total,
                                 0, 0,
                                 0, 0, 0, 0, 0,
                                 "", "", "",
                                 false, false, false, false, false, false,
                                 "crash_assumed",
                                 0,
                                 "",
                                 "inferred from start-without-terminal-status in previous run");
            g_tracker.done[i] = true;
            g_tracker.started[i] = false;
            g_tracker.completed++;
            g_tracker.recovered_crashes++;
        }
    }
}

static int mm_tracker_next_pending_attempt(void) {
    for (int i = 0; i < g_tracker.total; i++) {
        if (!g_tracker.done[i])
            return i + 1;
    }
    return -1;
}

static bool mm_should_prune_nmount_combo(uint16_t raw_flags,
                                         const char *fstype,
                                         const char *mkeymode,
                                         bool sigverify,
                                         bool playgo,
                                         bool disc,
                                         bool use_ekpfs,
                                         bool rdonly,
                                         bool force,
                                         const char **reason_out);

static const char *mm_optimized_mode_desc(void);

static int mm_lvd_attach(const char *pfs_file, off_t file_size,
                         uint16_t image_type,
                         uint32_t sector_size,
                         uint32_t secondary_unit,
                         uint16_t norm_flags,
                         char *devname_out);

static void mm_lvd_detach(int unit_id);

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
                              size_t      combo_sz,
                              char       *errmsg_out,
                              size_t      errmsg_out_sz,
                              int        *errno_out);

static void mm_free_scan_plan(mm_scan_plan_t *p) {
    if (!p)
        return;
    free(p->lvd_combos);
    free(p->nm_candidates);
    p->lvd_combos = NULL;
    p->nm_candidates = NULL;
}

static int mm_find_image_type_index(uint16_t image_type) {
    for (int i = 0; i < MM_IMAGE_TYPE_COUNT; i++) {
        if (mm_image_types[i] == image_type)
            return i;
    }
    return -1;
}

static int mm_find_sector_size_index(uint32_t sector_size) {
    for (int i = 0; i < MM_SECTOR_SIZE_COUNT; i++) {
        if (mm_sector_sizes[i] == sector_size)
            return i;
    }
    return -1;
}

static int mm_find_flag_pair_index(uint16_t raw_flags) {
    for (int i = 0; i < MM_FLAGS_COUNT; i++) {
        if (mm_flag_pairs[i].raw == raw_flags)
            return i;
    }
    return -1;
}

static int mm_find_fstype_index(const char *fstype) {
    for (int i = 0; i < MM_FSTYPE_COUNT; i++) {
        if (strcmp(mm_fstypes[i], fstype) == 0)
            return i;
    }
    return -1;
}

static int mm_find_mkeymode_index(const char *mkeymode) {
    for (int i = 0; i < MM_MKEYMODE_COUNT; i++) {
        if (strcmp(mm_mkeymodes[i], mkeymode) == 0)
            return i;
    }
    return -1;
}

static int mm_find_budgetid_index(const char *budgetid) {
    for (int i = 0; i < MM_BUDGETID_COUNT; i++) {
        if (strcmp(mm_budgetids[i], budgetid) == 0)
            return i;
    }
    return -1;
}

static mm_scan_plan_t mm_build_representative_scan_plan(void) {
    mm_scan_plan_t p;
    memset(&p, 0, sizeof(p));

    p.max_image_types = MM_SHALLOW_IMAGE_TYPE_COUNT;
    p.max_sector_sizes = MM_SECTOR_SIZE_COUNT;
    p.max_flags = 2;
    p.secondary_modes = 2;
    p.max_fstypes = MM_FSTYPE_COUNT;
    p.max_mkeymodes = MM_MKEYMODE_COUNT;
    p.max_budgetids = MM_BUDGETID_COUNT;
    p.max_spd = 1;
    p.max_ekpfs = 1;
    p.max_rdonly = 2;
    p.max_force = 2;

    p.total_lvd_max = MM_REPRESENTATIVE_MOUNT_COUNT;
    p.raw_nm_per_lvd = 1;
    p.total_nm_per_lvd = 1;
    p.total_nm_max = MM_REPRESENTATIVE_MOUNT_COUNT;
    p.min_nm_per_lvd = 1;
    p.max_nm_per_lvd = 1;
    p.total_pruned = 0;

    p.lvd_combos = (mm_lvd_combo_t *)calloc((size_t)MM_REPRESENTATIVE_MOUNT_COUNT, sizeof(mm_lvd_combo_t));
    p.nm_candidates = (mm_nm_candidate_t *)calloc((size_t)MM_REPRESENTATIVE_MOUNT_COUNT, sizeof(mm_nm_candidate_t));
    if (!p.lvd_combos || !p.nm_candidates) {
        mm_free_scan_plan(&p);
        memset(&p, 0, sizeof(p));
        return p;
    }

    int used = 0;
    for (int i = 0; i < MM_REPRESENTATIVE_MOUNT_COUNT; i++) {
        const mm_representative_mount_t *rep = &mm_representative_mounts[i];
        int it = mm_find_image_type_index(rep->image_type);
        int is = mm_find_sector_size_index(rep->sector_size);
        int ifp = mm_find_flag_pair_index(rep->raw_flags);
        int ift = mm_find_fstype_index(rep->fstype);
        int imk = mm_find_mkeymode_index(rep->mkeymode);
        int ibu = mm_find_budgetid_index(rep->budgetid);
        if (it < 0 || is < 0 || ifp < 0 || ift < 0 || imk < 0 || ibu < 0)
            continue;

        mm_lvd_combo_t *lvd = &p.lvd_combos[used];
        mm_nm_candidate_t *nm = &p.nm_candidates[used];

        lvd->it = (uint8_t)it;
        lvd->is = (uint8_t)is;
        lvd->ifp = (uint8_t)ifp;
        lvd->isu = (uint8_t)(rep->fixed_secondary_unit ? 1 : 0);
        lvd->nm_offset = used;
        lvd->nm_count = 1;

        nm->ift = (uint8_t)ift;
        nm->imk = (uint8_t)imk;
        nm->ibu = (uint8_t)ibu;
        nm->ispd = 0;
        nm->iek = 0;
        nm->iro = (uint8_t)(rep->rdonly ? 1 : 0);
        nm->ifo = (uint8_t)(rep->force ? 1 : 0);
        used++;
    }

    p.total_lvd_max = used;
    p.total_nm_max = used;
    if (used <= 0) {
        mm_free_scan_plan(&p);
        memset(&p, 0, sizeof(p));
        return p;
    }

    return p;
}

static mm_scan_plan_t mm_build_scan_plan(void) {
    if (MM_OPTIMIZED_MODE == 3)
        return mm_build_representative_scan_plan();

    mm_scan_plan_t p;
    memset(&p, 0, sizeof(p));
    p.max_image_types  = MM_DEEP_BRUTE ? MM_IMAGE_TYPE_COUNT : MM_SHALLOW_IMAGE_TYPE_COUNT;
    p.max_sector_sizes = MM_DEEP_BRUTE ? MM_SECTOR_SIZE_COUNT : 2;
    p.max_flags        = MM_DEEP_BRUTE ? MM_FLAGS_COUNT : 2;
    p.secondary_modes  = MM_DEEP_BRUTE ? 2 : 1;
    p.max_fstypes      = MM_FSTYPE_COUNT;
    p.max_mkeymodes    = MM_DEEP_BRUTE ? MM_MKEYMODE_COUNT : 2;
    p.max_budgetids    = MM_BUDGETID_COUNT;
    p.max_spd          = MM_DEEP_BRUTE ? 4 : 1;
    p.max_ekpfs        = 2;
    p.max_rdonly       = 2;
    p.max_force        = 2;
    p.total_lvd_max = p.max_image_types * p.max_sector_sizes * p.max_flags * p.secondary_modes;
    p.raw_nm_per_lvd = p.max_fstypes * p.max_mkeymodes * p.max_budgetids *
                       p.max_spd * p.max_ekpfs * p.max_rdonly * p.max_force;

    p.lvd_combos = (mm_lvd_combo_t *)calloc((size_t)p.total_lvd_max, sizeof(mm_lvd_combo_t));
    p.nm_candidates = (mm_nm_candidate_t *)calloc((size_t)p.total_lvd_max * (size_t)p.raw_nm_per_lvd,
                                                  sizeof(mm_nm_candidate_t));
    if (!p.lvd_combos || !p.nm_candidates) {
        mm_free_scan_plan(&p);
        memset(&p, 0, sizeof(p));
        return p;
    }

    p.min_nm_per_lvd = INT_MAX;

    int lvd_index = 0;
    int nm_used = 0;
    for (int it = 0; it < p.max_image_types; it++) {
    for (int is = 0; is < p.max_sector_sizes; is++) {
    for (int ifp = 0; ifp < p.max_flags; ifp++) {
    for (int isu = 0; isu < p.secondary_modes; isu++) {
        mm_lvd_combo_t *lvd = &p.lvd_combos[lvd_index++];
        lvd->it = (uint8_t)it;
        lvd->is = (uint8_t)is;
        lvd->ifp = (uint8_t)ifp;
        lvd->isu = (uint8_t)isu;
        lvd->nm_offset = nm_used;

        uint16_t raw_flags = mm_flag_pairs[ifp].raw;
        for (int ift = 0; ift < p.max_fstypes; ift++) {
        for (int imk = 0; imk < p.max_mkeymodes; imk++) {
        for (int ibu = 0; ibu < p.max_budgetids; ibu++) {
        for (int ispd = 0; ispd < p.max_spd; ispd++) {
        for (int iek = 0; iek < p.max_ekpfs; iek++) {
        for (int iro = 0; iro < p.max_rdonly; iro++) {
        for (int ifo = 0; ifo < p.max_force; ifo++) {
            bool sv = (ispd == 3);
            bool pg = (ispd == 2);
            bool disc = (ispd == 1);
            bool use_ekpfs = (iek == 0);
            bool rdonly = (iro == 1);
            bool force = (ifo == 1);
            const char *reason = NULL;

            if (mm_should_prune_nmount_combo(raw_flags,
                                             mm_fstypes[ift],
                                             mm_mkeymodes[imk],
                                             sv, pg, disc,
                                             use_ekpfs, rdonly, force,
                                             &reason)) {
                (void)reason;
                p.total_pruned++;
                continue;
            }

            mm_nm_candidate_t *nm = &p.nm_candidates[nm_used++];
            nm->ift = (uint8_t)ift;
            nm->imk = (uint8_t)imk;
            nm->ibu = (uint8_t)ibu;
            nm->ispd = (uint8_t)ispd;
            nm->iek = (uint8_t)iek;
            nm->iro = (uint8_t)iro;
            nm->ifo = (uint8_t)ifo;
        }}}}}}}

        lvd->nm_count = nm_used - lvd->nm_offset;
        if (lvd->nm_count < p.min_nm_per_lvd)
            p.min_nm_per_lvd = lvd->nm_count;
        if (lvd->nm_count > p.max_nm_per_lvd)
            p.max_nm_per_lvd = lvd->nm_count;
    }}}}

    if (p.min_nm_per_lvd == INT_MAX)
        p.min_nm_per_lvd = 0;
    p.total_nm_max = nm_used;
    p.total_nm_per_lvd = (p.total_lvd_max > 0) ? (p.total_nm_max / p.total_lvd_max) : 0;
    return p;
}

/*
 * Empirical pruning rules from prior runs.
 *
 * Mode 1 (conservative): only prune combinations that are strongly supported
 * as no-win by observed data and/or kernel-enforced constraints.
 *   - fstype=ppr_pfs
 *   - mkeymode=SD
 *   - use_ekpfs=0
 *   - raw_flags=0x9 with rdonly=0 (EROFS)
 *
 * Mode 2 (aggressive): additionally prune dimensions that look redundant from
 * current partial data but are not yet proven impossible for all remaining
 * search space.
 *   - sigverify/playgo/disc non-zero
 *   - force=1
 *
 * Mode 3 (representative sampled): apply the conservative no-win rules below,
 * then keep only a tiny curated set of known-good representatives.
 */
static bool mm_should_prune_nmount_combo(uint16_t raw_flags,
                                         const char *fstype,
                                         const char *mkeymode,
                                         bool sigverify,
                                         bool playgo,
                                         bool disc,
                                         bool use_ekpfs,
                                         bool rdonly,
                                         bool force,
                                         const char **reason_out)
{
    if (!MM_OPTIMIZED_MODE)
        return false;

    if (fstype && strcmp(fstype, "ppr_pfs") == 0) {
        if (reason_out) *reason_out = "prune:fstype_ppr_pfs";
        return true;
    }
    if (mkeymode && strcmp(mkeymode, "SD") == 0) {
        if (reason_out) *reason_out = "prune:mkeymode_sd_no_successes";
        return true;
    }
    if (!use_ekpfs) {
        if (reason_out) *reason_out = "prune:ekpfs_required";
        return true;
    }
    if (raw_flags == 0x9 && !rdonly) {
        if (reason_out) *reason_out = "prune:raw0x9_requires_ro";
        return true;
    }

    if (MM_OPTIMIZED_MODE >= 2) {
        if (sigverify || playgo || disc) {
            if (reason_out) *reason_out = "prune:sv_pg_disc_nonzero";
            return true;
        }
        if (force) {
            if (reason_out) *reason_out = "prune:force_redundant_in_partial_data";
            return true;
        }
    }

    return false;
}

static const char *mm_optimized_mode_desc(void) {
    switch (MM_OPTIMIZED_MODE) {
        case 0: return "off";
        case 1: return "conservative";
        case 2: return "aggressive";
        case 3: return "representative-sampled";
        default: return "custom";
    }
}


static void mm_describe_attempt_index(const mm_scan_plan_t *p,
                                      int attempt_index,
                                      char *out,
                                      size_t out_sz)
{
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!p || attempt_index < 1 || attempt_index > p->total_nm_max)
        return;

    int z = attempt_index - 1;
    const mm_lvd_combo_t *lvd = NULL;
    const mm_nm_candidate_t *nm = NULL;
    for (int i = 0; i < p->total_lvd_max; i++) {
        const mm_lvd_combo_t *cand = &p->lvd_combos[i];
        if (z >= cand->nm_offset && z < cand->nm_offset + cand->nm_count) {
            lvd = cand;
            nm = &p->nm_candidates[z];
            break;
        }
    }
    if (!lvd || !nm)
        return;

    int it = lvd->it;
    int is = lvd->is;
    int ifp = lvd->ifp;
    int isu = lvd->isu;
    int ift = nm->ift;
    int imk = nm->imk;
    int ibu = nm->ibu;
    int ispd = nm->ispd;
    int iek = nm->iek;
    int iro = nm->iro;
    int ifo = nm->ifo;

    uint16_t image_type    = mm_image_types[it];
    uint32_t sector_size   = mm_sector_sizes[is];
    uint16_t raw_flags     = mm_flag_pairs[ifp].raw;
    uint32_t secondary_unit= (isu == 0) ? sector_size : MM_SECONDARY_UNIT_FIXED;

    bool sv   = (ispd == 3);
    bool pg   = (ispd == 2);
    bool disc = (ispd == 1);
    bool use_ekpfs = (iek == 0);
    bool rdonly = (iro == 1);
    bool force = (ifo == 1);

    snprintf(out, out_sz,
             "next#%d: img=%u sec=%u sec2=%u raw=0x%X fstype=%s mkey=%s budget=%s sv=%d pg=%d disc=%d ekpfs=%d ro=%d force=%d",
             attempt_index,
             (unsigned)image_type,
             (unsigned)sector_size,
             (unsigned)secondary_unit,
             (unsigned)raw_flags,
             mm_fstypes[ift],
             mm_mkeymodes[imk],
             mm_budgetids[ibu],
             sv ? 1 : 0,
             pg ? 1 : 0,
             disc ? 1 : 0,
             use_ekpfs ? 1 : 0,
             rdonly ? 1 : 0,
             force ? 1 : 0);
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
    const char *primary = g_mount_point_base;
    const char *fallback = g_mount_fallback_base;

    if (!MM_USE_SANDBOX_MOUNT_BASE) {
        mm_log("Mount base policy: sandbox disabled, using fallback base only");
        if (mkdir(fallback, 0777) != 0 && errno != EEXIST) {
            mm_log("Fallback mount base mkdir failed: %s (errno=%d %s)",
                   fallback, errno, strerror(errno));
            return NULL;
        }
        mm_log("Mount point: %s", fallback);
        return fallback;
    }

    /* try primary sandbox path */
    if (mkdir(primary, 0777) == 0 || errno == EEXIST) {
        mm_log("Mount point: %s", primary);
        return primary;
    }
    int saved = errno;

    /* try creating parent directory */
    (void)mkdir("/mnt/sandbox/pfsmnt", 0777);
    if (mkdir(primary, 0777) == 0 || errno == EEXIST) {
        mm_log("Mount point: %s", primary);
        return primary;
    }

    mm_log("Primary mount point %s inaccessible: %s (errno=%d)",
           primary, strerror(saved), saved);
    mm_log("Falling back to %s", fallback);
    if (mkdir(fallback, 0777) == 0 || errno == EEXIST)
        return fallback;

    mm_log("Fallback mount point %s inaccessible: %s (errno=%d)",
           fallback, strerror(errno), errno);
    return NULL;
}

/* Build a unique mount point per attempt, e.g. <base>-17. */
static bool mm_build_attempt_mount_point(const char *mount_base,
                                         int attempt_index,
                                         char *out,
                                         size_t out_sz)
{
    if (!mount_base || !out || out_sz == 0 || attempt_index <= 0)
        return false;
    int n = snprintf(out, out_sz, "%s-%d", mount_base, attempt_index);
    return (n > 0 && (size_t)n < out_sz);
}

/* Ensure attempt mount directory exists and pre-unmount any stale mount. */
static bool mm_prepare_attempt_mount_point(const char *mount_base,
                                           int attempt_index,
                                           char *out,
                                           size_t out_sz)
{
    if (!mm_build_attempt_mount_point(mount_base, attempt_index, out, out_sz)) {
        mm_log("  mountpoint build failed: base=%s idx=%d", mount_base, attempt_index);
        return false;
    }
    if (mkdir(out, 0777) != 0 && errno != EEXIST) {
        mm_log("  mountpoint mkdir failed: %s errno=%d %s", out, errno, strerror(errno));
        return false;
    }
    if (MM_PRE_UNMOUNT_ATTEMPT_MP) {
        if (unmount(out, MNT_FORCE) != 0 && errno != EINVAL && errno != ENOENT)
            mm_log("  mountpoint pre-unmount failed: %s errno=%d %s", out, errno, strerror(errno));
    }
    return true;
}

static bool mm_prepare_named_mount_point(const char *mount_base,
                                         const char *suffix,
                                         char *out,
                                         size_t out_sz)
{
    if (!mount_base || !suffix || !out || out_sz == 0)
        return false;
    if (snprintf(out, out_sz, "%s-%s", mount_base, suffix) < 0)
        return false;
    if (mkdir(out, 0777) != 0 && errno != EEXIST) {
        mm_log("  mountpoint mkdir failed: %s errno=%d %s", out, errno, strerror(errno));
        return false;
    }
    if (MM_PRE_UNMOUNT_ATTEMPT_MP) {
        if (unmount(out, MNT_FORCE) != 0 && errno != EINVAL && errno != ENOENT)
            mm_log("  mountpoint pre-unmount failed: %s errno=%d %s", out, errno, strerror(errno));
    }
    return true;
}

static void mm_run_kstufflite_probe(const char *pfs_file,
                                    off_t file_size,
                                    const char *mount_base)
{
    if (!MM_KSTUFFLITE_PROBE)
        return;

    /*
     * Despite the historic function name, the up-front probe should mirror the
     * current best guess for unsigned game-root `.ffpfs` images: SINGLE attach,
     * 512-byte primary sectors, fixed 64 KiB secondary unit, zero ekpfs,
     * mkeymode=SD, budget=game, and a read-only raw-flag profile.
     */
    const uint16_t probe_image_type = 0;
    const uint32_t probe_sector_size = 512u;
    const uint32_t probe_secondary_unit = MM_SECONDARY_UNIT_FIXED;
    const uint16_t probe_norm_flags = 0x1C;
    const uint16_t probe_raw_flags = 0x9;
    const char *probe_fstype = "pfs";
    const char *probe_mkeymode = "SD";
    const char *probe_budgetid = "game";
    const bool probe_sigverify = false;
    const bool probe_playgo = false;
    const bool probe_disc = false;
    const bool probe_use_ekpfs = true;
    const bool probe_rdonly = true;
    const bool probe_force = false;

    char probe_mount_point[PATH_MAX];
    char devname[32] = {0};
    char combo[256];
    char cid[96];
    char errbuf[256];
    int attempt_errno = 0;

    snprintf(cid, sizeof(cid), "%s-KSTUFFLITE", g_run_id);
    snprintf(combo, sizeof(combo),
             "fstype=%s mkeymode=%s budget=%s sv=0 pg=0 disc=0 ekpfs=zero ro=1 force=0",
             probe_fstype, probe_mkeymode, probe_budgetid);

    mm_log("KSTUFFLITE PROBE start: cid=%s", cid);

    if (!mm_prepare_named_mount_point(mount_base, "kstufflite", probe_mount_point, sizeof(probe_mount_point))) {
        mm_log("KSTUFFLITE PROBE mountpoint prep failed");
        mm_attempt_log_event(cid,
                             0, 0,
                             0, 0,
                             probe_image_type, probe_sector_size, probe_secondary_unit,
                             probe_raw_flags, probe_norm_flags,
                             probe_fstype, probe_mkeymode, probe_budgetid,
                             probe_sigverify, probe_playgo, probe_disc,
                             probe_use_ekpfs, probe_rdonly, probe_force,
                             "fail",
                             EINVAL,
                             "mountpoint_prepare_failed",
                             "kstufflite probe mountpoint prep failed");
        return;
    }

    int unit_id = mm_lvd_attach(pfs_file, file_size,
                                probe_image_type, probe_sector_size,
                                probe_secondary_unit, probe_norm_flags,
                                devname);
    if (unit_id < 0) {
        mm_log("KSTUFFLITE PROBE LVD attach failed");
        mm_attempt_log_event(cid,
                             0, 0,
                             0, 0,
                             probe_image_type, probe_sector_size, probe_secondary_unit,
                             probe_raw_flags, probe_norm_flags,
                             probe_fstype, probe_mkeymode, probe_budgetid,
                             probe_sigverify, probe_playgo, probe_disc,
                             probe_use_ekpfs, probe_rdonly, probe_force,
                             "fail",
                             errno,
                             strerror(errno),
                             "kstufflite probe lvd attach failed");
        return;
    }

    errbuf[0] = '\0';
    bool ok = mm_try_pfs_nmount(devname, probe_mount_point,
                                 probe_fstype,
                                 probe_mkeymode,
                                 probe_budgetid,
                                 probe_sigverify, probe_playgo, probe_disc,
                                 probe_use_ekpfs, probe_rdonly, probe_force,
                                 combo, sizeof(combo),
                                 errbuf, sizeof(errbuf),
                                 &attempt_errno);

    if (ok) {
        mm_log("KSTUFFLITE PROBE success cid=%s dev=%s mp=%s", cid, devname, probe_mount_point);
        mm_attempt_log_event(cid,
                             0, 0,
                             0, 0,
                             probe_image_type, probe_sector_size, probe_secondary_unit,
                             probe_raw_flags, probe_norm_flags,
                             probe_fstype, probe_mkeymode, probe_budgetid,
                             probe_sigverify, probe_playgo, probe_disc,
                             probe_use_ekpfs, probe_rdonly, probe_force,
                             "success",
                             0,
                             "",
                             "kstufflite probe succeeded");
    } else {
        mm_log("KSTUFFLITE PROBE fail cid=%s err=%d %s", cid, attempt_errno, errbuf[0] ? errbuf : strerror(attempt_errno));
        mm_attempt_log_event(cid,
                             0, 0,
                             0, 0,
                             probe_image_type, probe_sector_size, probe_secondary_unit,
                             probe_raw_flags, probe_norm_flags,
                             probe_fstype, probe_mkeymode, probe_budgetid,
                             probe_sigverify, probe_playgo, probe_disc,
                             probe_use_ekpfs, probe_rdonly, probe_force,
                             "fail",
                             attempt_errno,
                             errbuf,
                             "kstufflite probe failed");
    }

    mm_lvd_detach(unit_id);
    if (unmount(probe_mount_point, MNT_FORCE) != 0 && errno != EINVAL && errno != ENOENT)
        mm_log("KSTUFFLITE PROBE unmount failed: %s", strerror(errno));
    (void)rmdir(probe_mount_point);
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
                               size_t      combo_sz,
                               char       *errmsg_out,
                               size_t      errmsg_out_sz,
                               int        *errno_out)
{
    char errmsg[256];
    memset(errmsg, 0, sizeof(errmsg));
    if (errmsg_out && errmsg_out_sz)
        errmsg_out[0] = '\0';
    if (errno_out)
        *errno_out = 0;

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

    if (errno_out)
        *errno_out = errno;
    if (errmsg_out && errmsg_out_sz) {
        if (errmsg[0] != '\0') {
            strncpy(errmsg_out, errmsg, errmsg_out_sz - 1);
            errmsg_out[errmsg_out_sz - 1] = '\0';
        }
    }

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

/* =========================================================================
 * FORBIDDEN FILE HELPERS
 * ========================================================================= */

/*
 * Returns true if the path relative to the mount root is in the forbidden
 * list (case-insensitive).  rel_path must start with '/'.
 * e.g. root="/mnt/sandbox/pfsmnt/PPSA07923-app0"
 *      full="/mnt/sandbox/pfsmnt/PPSA07923-app0/eboot.bin"
 *      -> rel = "/eboot.bin"
 */
static bool mm_is_forbidden(const char *mount_root, const char *full_path) {
    size_t root_len = strlen(mount_root);
    if (strncmp(full_path, mount_root, root_len) != 0)
        return false;
    const char *rel = full_path + root_len;  /* starts with '/' */
    for (int i = 0; i < MM_FORBIDDEN_COUNT; i++) {
        if (strcasecmp(rel, mm_forbidden_rel_paths[i]) == 0)
            return true;
    }
    return false;
}

/* =========================================================================
 * LIST STAT TIMEOUT + EVENT LOGGING
 * ========================================================================= */

static int                   g_list_timeout_total = 0;

typedef struct {
    int rc;
    int err;
    struct stat st;
} mm_stat_reply_t;

/*
 * Guard stat() in a child process so parent can continue if stat blocks.
 * Returns:
 *   0  -> success, st_out valid
 *  -1  -> stat failed (errno set from child)
 *  -2  -> timed out (errno=ETIMEDOUT)
 */
static int mm_stat_with_guard(const char *path,
                              struct stat *st_out,
                              unsigned int timeout_sec)
{
    int pfd[2];
    if (pipe(pfd) != 0)
        return -1;

    int flags = fcntl(pfd[0], F_GETFL, 0);
    if (flags >= 0)
        (void)fcntl(pfd[0], F_SETFL, flags | O_NONBLOCK);

    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return -1;
    }

    if (pid == 0) {
        mm_stat_reply_t rep;
        memset(&rep, 0, sizeof(rep));
        close(pfd[0]);
        rep.rc = stat(path, &rep.st);
        rep.err = errno;
        (void)write(pfd[1], &rep, sizeof(rep));
        close(pfd[1]);
        _exit(0);
    }

    close(pfd[1]);
    mm_stat_reply_t rep;
    memset(&rep, 0, sizeof(rep));
    bool got_reply = false;
    time_t start = time(NULL);

    while (true) {
        ssize_t n = read(pfd[0], &rep, sizeof(rep));
        if (n == (ssize_t)sizeof(rep)) {
            got_reply = true;
            break;
        }

        if (time(NULL) - start >= (time_t)timeout_sec)
            break;

        int status = 0;
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid && !got_reply)
            break;

        mm_sleep_us(100000);
    }

    close(pfd[0]);

    if (!got_reply) {
        (void)kill(pid, SIGKILL);
        for (int i = 0; i < 20; i++) {
            int status = 0;
            pid_t w = waitpid(pid, &status, WNOHANG);
            if (w == pid)
                break;
            mm_sleep_us(50000);
        }
        errno = ETIMEDOUT;
        return -2;
    }

    int status = 0;
    (void)waitpid(pid, &status, 0);

    if (rep.rc == 0) {
        if (st_out)
            *st_out = rep.st;
        return 0;
    }

    errno = rep.err;
    return -1;
}

static void mm_log_list_timeout_event(const char *path) {
    if (!g_attempts_fp || !path || g_active_cid[0] == '\0')
        return;

    char esc_path[1024];
    mm_json_escape(path, esc_path, sizeof(esc_path));

    fprintf(g_attempts_fp,
            "{\"ts\":%lld,\"run\":\"%s\",\"cid\":\"%s\",\"op\":\"list\","
            "\"status\":\"timeout\",\"timeout_sec\":%d,\"path\":\"%s\","
            "\"note\":\"stat timeout during recursive listing\"}\n",
            (long long)time(NULL), g_run_id, g_active_cid,
            MM_LIST_STAT_TIMEOUT_SEC, esc_path);
    mm_flush_file(g_attempts_fp);
}

static void mm_log_bench_watchdog_event(const char *cid,
                                        const char *mount_root,
                                        const char *status,
                                        int timeout_sec,
                                        const char *note)
{
    if (!g_attempts_fp)
        return;

    char esc_root[1024];
    char esc_note[512];
    mm_json_escape(mount_root ? mount_root : "", esc_root, sizeof(esc_root));
    mm_json_escape(note ? note : "", esc_note, sizeof(esc_note));

    fprintf(g_attempts_fp,
            "{\"ts\":%lld,\"run\":\"%s\",\"cid\":\"%s\",\"op\":\"bench\","
            "\"status\":\"%s\",\"timeout_sec\":%d,\"root\":\"%s\",\"note\":\"%s\"}\n",
            (long long)time(NULL), g_run_id, cid ? cid : "",
            status ? status : "unknown", timeout_sec, esc_root, esc_note);
    mm_flush_file(g_attempts_fp);
}

static void mm_format_size_human(unsigned long long bytes,
                                 char *buf,
                                 size_t buf_size)
{
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    double value = (double)bytes;
    int unit = 0;

    if (!buf || buf_size == 0)
        return;

    while (value >= 1024.0 && unit < (int)(sizeof(units) / sizeof(units[0])) - 1) {
        value /= 1024.0;
        unit++;
    }

    if (unit == 0)
        snprintf(buf, buf_size, "%llu %s", bytes, units[unit]);
    else
        snprintf(buf, buf_size, "%.2f %s", value, units[unit]);
}

static bool mm_try_get_file_size_by_seek(const char *path,
                                         unsigned long long *size_out)
{
    int fd;
    off_t end;
    int saved_errno;

    if (!path || !size_out)
        return false;

    fd = open(path, O_RDONLY);
    if (fd < 0)
        return false;

    errno = 0;
    end = lseek(fd, (off_t)0, SEEK_END);
    saved_errno = errno;
    close(fd);

    if (end < 0) {
        errno = saved_errno;
        return false;
    }

    *size_out = (unsigned long long)end;
    return true;
}



static void mm_log_list_sized_entry(const char *kind,
                                    const char *path,
                                    unsigned long long size_bytes,
                                    const char *note)
{
    char human[64];

    mm_format_size_human(size_bytes, human, sizeof(human));
    if (note && note[0] != '\0') {
        mm_log("  LIST [%s] %s  (%s, %llu bytes; %s)",
               kind, path, human, size_bytes, note);
    } else {
        mm_log("  LIST [%s] %s  (%s, %llu bytes)",
               kind, path, human, size_bytes);
    }
}

static bool mm_handle_stat_overflow_entry(const char *full_path,
                                          const struct dirent *entry,
                                          bool *is_dir_out,
                                          unsigned long long *size_out)
{
    if (is_dir_out)
        *is_dir_out = false;
    if (size_out)
        *size_out = 0;

#ifdef DT_DIR
    if (entry && entry->d_type == DT_DIR) {
        if (is_dir_out)
            *is_dir_out = true;
        return true;
    }
#endif

#ifdef DT_REG
    if (entry && entry->d_type == DT_REG) {
        unsigned long long probed_size = 0;
        if (mm_try_get_file_size_by_seek(full_path, &probed_size)) {
            if (size_out)
                *size_out = probed_size;
        }
        return true;
    }
#endif

    {
        DIR *probe_dir = opendir(full_path);
        if (probe_dir) {
            closedir(probe_dir);
            if (is_dir_out)
                *is_dir_out = true;
            return true;
        }
    }

    {
        unsigned long long probed_size = 0;
        if (mm_try_get_file_size_by_seek(full_path, &probed_size)) {
            if (size_out)
                *size_out = probed_size;
            return true;
        }
    }

    return false;
}

/* =========================================================================
 * RECURSIVE DIRECTORY LISTING
 * ========================================================================= */

/*
 * Walk the directory tree rooted at 'path', logging every entry.
 * Skips stat() for forbidden paths.  If MM_LIST_RECURSIVE is 1 descends
 * into sub-directories.
 *
 * Returns total files + dirs encountered (excluding '.' and '..').
 */
static int mm_list_dir_recursive(const char *mount_root,
                                 const char *path,
                                 int depth)
{
    DIR *d = opendir(path);
    if (!d) {
        mm_log("  list_dir: opendir(%s) failed: errno=%d %s",
               path, errno, strerror(errno));
        return 0;
    }

    if (depth == 0)
        mm_log("LIST root=%s  recursive=%d", path, MM_LIST_RECURSIVE);

    int count = 0;
    if (depth == 0)
        g_list_timeout_total = 0;

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' &&
            (e->d_name[1] == '\0' ||
             (e->d_name[1] == '.' && e->d_name[2] == '\0')))
            continue;

        count++;
        char full[2048];
        snprintf(full, sizeof(full), "%s/%s", path, e->d_name);

        /* Log name BEFORE any syscall — last log line pinpoints a crash */
        mm_log("  LIST stat-pre depth=%d %s", depth, full);

        if (mm_is_forbidden(mount_root, full)) {
            mm_log("  LIST [FORBIDDEN] %s  (skipped per forbidden list)", full);
            continue;
        }

        struct stat st;
        int stat_rc = mm_stat_with_guard(full, &st, (unsigned int)MM_LIST_STAT_TIMEOUT_SEC);
        int saved_errno = errno;

        if (stat_rc == -2) {
            g_list_timeout_total++;
            mm_log("  LIST [TIMEOUT] %s  (stat guard exceeded %ds, skipping)",
                   full, MM_LIST_STAT_TIMEOUT_SEC);
            mm_log_list_timeout_event(full);
            continue;
        }

        if (stat_rc != 0) {
            if (saved_errno == EOVERFLOW) {
                bool inferred_dir = false;
                unsigned long long overflow_size = 0;
                if (mm_handle_stat_overflow_entry(full, e, &inferred_dir, &overflow_size)) {
                    if (inferred_dir) {
                        mm_log("  LIST [DIR ] %s  (size unavailable; stat overflow)", full);
                        if (MM_LIST_RECURSIVE)
                            count += mm_list_dir_recursive(mount_root, full, depth + 1);
                    } else if (overflow_size > 0 ||
#ifdef DT_REG
                               (e->d_type == DT_REG)
#else
                               false
#endif
                    ) {
                        mm_log_list_sized_entry("FILE", full, overflow_size,
                                                "stat overflow; size via lseek fallback");
                    } else {
                        mm_log("  LIST [FILE] %s  (size unavailable; stat overflow)", full);
                    }
                    continue;
                }
            }
            mm_log("  LIST [STATERR] %s  errno=%d %s", full, saved_errno, strerror(saved_errno));
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            mm_log_list_sized_entry("DIR ", full, (unsigned long long)st.st_size, NULL);
            if (MM_LIST_RECURSIVE)
                count += mm_list_dir_recursive(mount_root, full, depth + 1);
        } else if (S_ISREG(st.st_mode)) {
            mm_log_list_sized_entry("FILE", full, (unsigned long long)st.st_size, NULL);
        } else {
            mm_log("  LIST [OTHR] %s  (mode=0x%X)", full, (unsigned)st.st_mode);
        }
    }

    closedir(d);

    if (depth == 0)
        mm_log("LIST done: total_entries=%d stat_timeouts=%d", count, g_list_timeout_total);

    return count;
}

/* =========================================================================
 * READ BENCHMARK
 * ========================================================================= */

static bool mm_append_bench_file(char ***paths_out,
                                 int *count_out,
                                 int *cap_out,
                                 const char *path)
{
    if (!paths_out || !count_out || !cap_out || !path)
        return false;

    if (*paths_out == NULL || *count_out >= *cap_out) {
        int new_cap = (*cap_out <= 0) ? 16 : (*cap_out * 2);
        char **tmp = (char **)realloc(*paths_out, (size_t)new_cap * sizeof(char *));
        if (!tmp)
            return false;
        *paths_out = tmp;
        *cap_out = new_cap;
    }

    (*paths_out)[*count_out] = strdup(path);
    if (!(*paths_out)[*count_out])
        return false;

    (*count_out)++;
    return true;
}

/*
 * Resolve MM_BENCH_TARGET_PATH relative to the active mount root.
 * The path is always treated as relative to mount_root (even if it begins
 * with '/').  We only check that the file can be opened for reading—no
 * stat(), no size probing.  Returns true on success and fills *resolved.
 */
static bool mm_resolve_bench_target_file(const char *mount_root,
                                         char *resolved,
                                         size_t resolved_size)
{
    const char *target = MM_BENCH_TARGET_PATH;
    if (!target || target[0] == '\0' || !resolved || resolved_size == 0)
        return false;

    /* Strip any leading '/' so the path is always treated as relative. */
    while (*target == '/')
        target++;

    char full[2048];
    if (mount_root && mount_root[0] != '\0')
        snprintf(full, sizeof(full), "%s/%s", mount_root, target);
    else
        snprintf(full, sizeof(full), "%s", target);

    int fd = open(full, O_RDONLY);
    if (fd < 0) {
        int saved_errno = errno;
        if (saved_errno == ENOENT || saved_errno == ENOTDIR)
            mm_log("BENCH: target file not found: %s", full);
        else
            mm_log("BENCH: target file not readable: %s (errno=%d %s)",
                   full, saved_errno, strerror(saved_errno));
        return false;
    }

    close(fd);
    snprintf(resolved, resolved_size, "%s", full);
    return true;
}

/*
 * Collect all regular non-forbidden file paths under 'root' into a
 * dynamically allocated string array.  Returns count; *paths_out must be
 * freed by caller (each string too).
 */
static void mm_collect_files_recursive(const char *mount_root,
                                       const char *dir,
                                       char ***paths_out,
                                       int *count_out,
                                       int *cap_out)
{
    DIR *d = opendir(dir);
    if (!d)
        return;

    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
        if (e->d_name[0] == '.' &&
            (e->d_name[1] == '\0' ||
             (e->d_name[1] == '.' && e->d_name[2] == '\0')))
            continue;

        char full[2048];
        snprintf(full, sizeof(full), "%s/%s", dir, e->d_name);

        if (mm_is_forbidden(mount_root, full))
            continue;

        struct stat st;
        int stat_rc = mm_stat_with_guard(full, &st, (unsigned int)MM_LIST_STAT_TIMEOUT_SEC);
        if (stat_rc == -2) {
            mm_log("  BENCH [TIMEOUT] collect stat %s (>%ds), skipping",
                   full, MM_LIST_STAT_TIMEOUT_SEC);
            mm_log_list_timeout_event(full);
            continue;
        }
        if (stat_rc != 0) {
            if (errno == EOVERFLOW) {
                bool inferred_dir = false;
                unsigned long long overflow_size = 0;
                if (mm_handle_stat_overflow_entry(full, e, &inferred_dir, &overflow_size)) {
                    if (inferred_dir) {
                        mm_collect_files_recursive(mount_root, full, paths_out, count_out, cap_out);
                    } else {
                        (void)mm_append_bench_file(paths_out, count_out, cap_out, full);
                    }
                }
            }
            continue;
        }

        if (S_ISDIR(st.st_mode)) {
            mm_collect_files_recursive(mount_root, full, paths_out, count_out, cap_out);
        } else if (S_ISREG(st.st_mode)) {
            (void)mm_append_bench_file(paths_out, count_out, cap_out, full);
        }
    }
    closedir(d);
}

static int mm_collect_files(const char *mount_root,
                            const char *dir,
                            char ***paths_out,
                            int *cap_out)
{
    int count = 0;
    mm_collect_files_recursive(mount_root, dir, paths_out, &count, cap_out);
    return count;
}

/* qsort comparator for double (ascending) */
static int mm_cmp_double(const void *a, const void *b) {
    double da = *(const double *)a;
    double db = *(const double *)b;
    if (da < db) return -1;
    if (da > db) return  1;
    return 0;
}

/*
 * Benchmark: read every non-forbidden file in the tree MM_BENCH_PASSES times,
 * discard data, record bytes/sec per pass.  Logs + writes to attempts.jsonl.
 */
/* =========================================================================
 * PER-FILE READ TIMEOUT  (SIGALRM + siglongjmp)
 *
 * Before opening each file we arm a MM_BENCH_FILE_TIMEOUT_SEC second alarm.
 * If the read blocks (hung PFS node, kernel stall, etc.) the SIGALRM fires,
 * the handler calls siglongjmp back to the per-file recovery point, we log
 * the timeout and skip to the next file.  alarm(0) cancels the timer after
 * a successful read.
 * ========================================================================= */

static volatile sig_atomic_t g_bench_timed_out = 0;
static sigjmp_buf             g_bench_timeout_jmp;

static void mm_bench_alarm_handler(int sig) {
    (void)sig;
    g_bench_timed_out = 1;
    siglongjmp(g_bench_timeout_jmp, 1);
}

/*
 * Read all bytes of fd into /dev/null equivalent (count only).
 * Returns bytes read, or -1 if an alarm fires mid-read.
 * Caller must arm the alarm BEFORE calling this and cancel it after.
 */
static long long mm_read_file_with_timeout(int fd, char *buf, size_t bufsz) {
    long long total = 0;
    ssize_t nr;
    while ((nr = read(fd, buf, bufsz)) > 0)
        total += nr;
    return total;
}

static bool mm_run_read_benchmark_inner(const char *mount_root,
                                        const char *cid)
{
    mm_log("BENCH start: root=%s passes=%d buf=%d",
           mount_root, MM_BENCH_PASSES, MM_BENCH_BUF_SIZE);

    char **files = NULL;
    int cap = 0;
    int nfiles = 0;
    long long total_bytes = 0;

    if (MM_BENCH_TARGET_PATH[0] != '\0') {
        char target_file[2048];
        if (!mm_resolve_bench_target_file(mount_root, target_file, sizeof(target_file))) {
            /* error already logged inside the resolver */
            return false;
        }
        if (!mm_append_bench_file(&files, &nfiles, &cap, target_file)) {
            mm_log("BENCH: failed to allocate target file entry, skipping");
            free(files);
            return false;
        }
        mm_log("BENCH: single-file mode target=%s", target_file);
    } else {
        /* ----- collect file list ----- */
        nfiles = mm_collect_files(mount_root, mount_root, &files, &cap);
    }

    if (nfiles == 0) {
        mm_log("BENCH: no readable files found, skipping");
        if (files) free(files);
        return false;
    }

    if (MM_BENCH_TARGET_PATH[0] == '\0') {
        /* calculate total bytes once (stat again for size) */
        for (int i = 0; i < nfiles; i++) {
            struct stat st;
            int stat_rc = mm_stat_with_guard(files[i], &st, (unsigned int)MM_LIST_STAT_TIMEOUT_SEC);
            if (stat_rc == -2) {
                mm_log("  BENCH [TIMEOUT] size stat %s (>%ds), skipping size",
                       files[i], MM_LIST_STAT_TIMEOUT_SEC);
                mm_log_list_timeout_event(files[i]);
                continue;
            }
            if (stat_rc == 0) {
                total_bytes += (long long)st.st_size;
            } else if (errno == EOVERFLOW) {
                unsigned long long overflow_size = 0;
                if (mm_try_get_file_size_by_seek(files[i], &overflow_size))
                    total_bytes += (long long)overflow_size;
            }
        }
    }
    mm_log("BENCH: %d files, %.2f MiB total", nfiles,
           (double)total_bytes / (1024.0 * 1024.0));

    char *buf = (char *)malloc((size_t)MM_BENCH_BUF_SIZE);
    if (!buf) {
        mm_log("BENCH: malloc failed, skipping");
        for (int i = 0; i < nfiles; i++) free(files[i]);
        free(files);
        return false;
    }

    double pass_speeds[MM_BENCH_PASSES]; /* bytes/sec per pass */
    int valid_passes = 0;
    int total_timeouts = 0;

    for (int p = 0; p < MM_BENCH_PASSES; p++) {
        mm_log("BENCH pass %d/%d start", p + 1, MM_BENCH_PASSES);

        struct timespec t0, t1;
        clock_gettime(CLOCK_MONOTONIC, &t0);

        long long pass_bytes = 0;
        int pass_timeouts = 0;

        /* Install SIGALRM handler once per pass (safe to re-install). */
        struct sigaction sa, sa_old;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = mm_bench_alarm_handler;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = 0; /* no SA_RESTART so read() will be interrupted */
        sigaction(SIGALRM, &sa, &sa_old);

        for (int i = 0; i < nfiles; i++) {
            /* log the file we are about to open so a crash is traceable */
            mm_log("  BENCH read-pre: pass=%d/file=%d timeout=%ds %s",
                   p + 1, i + 1, MM_BENCH_FILE_TIMEOUT_SEC, files[i]);

            g_bench_timed_out = 0;

            /* Arm the timeout.  If siglongjmp fires we land here. */
            if (sigsetjmp(g_bench_timeout_jmp, 1) != 0) {
                /* came back from the alarm handler */
                alarm(0); /* cancel any residual alarm */
                mm_log("  BENCH TIMEOUT (%ds): pass=%d/file=%d %s – skipping",
                       MM_BENCH_FILE_TIMEOUT_SEC, p + 1, i + 1, files[i]);
                pass_timeouts++;
                continue;
            }

            alarm((unsigned int)MM_BENCH_FILE_TIMEOUT_SEC);

            int fd = open(files[i], O_RDONLY);
            if (fd < 0) {
                alarm(0);
                mm_log("  BENCH open failed: %s errno=%d %s",
                       files[i], errno, strerror(errno));
                continue;
            }

            long long file_bytes = mm_read_file_with_timeout(fd, buf, (size_t)MM_BENCH_BUF_SIZE);
            alarm(0); /* read finished in time – cancel the alarm */
            close(fd);

            if (g_bench_timed_out) {
                /* alarm fired between read returning and alarm(0) – still counts */
                mm_log("  BENCH TIMEOUT (late): pass=%d/file=%d %s",
                       p + 1, i + 1, files[i]);
                pass_timeouts++;
            } else {
                pass_bytes += file_bytes;
            }
        }

        /* Restore original SIGALRM disposition */
        sigaction(SIGALRM, &sa_old, NULL);

        clock_gettime(CLOCK_MONOTONIC, &t1);
        double elapsed = (double)(t1.tv_sec - t0.tv_sec)
                       + (double)(t1.tv_nsec - t0.tv_nsec) * 1e-9;

        if (elapsed > 0.0 && pass_bytes > 0) {
            double speed = (double)pass_bytes / elapsed;
            pass_speeds[valid_passes++] = speed;
            total_timeouts += pass_timeouts;
            mm_log("BENCH pass %d/%d: %.2f MiB in %.3f s -> %.2f MiB/s  (timeouts=%d)",
                   p + 1, MM_BENCH_PASSES,
                   (double)pass_bytes / (1024.0 * 1024.0),
                   elapsed,
                   speed / (1024.0 * 1024.0),
                   pass_timeouts);
        } else {
            total_timeouts += pass_timeouts;
            mm_log("BENCH pass %d/%d: no bytes or zero time (bytes=%lld elapsed=%.6f timeouts=%d)",
                   p + 1, MM_BENCH_PASSES, pass_bytes, elapsed, pass_timeouts);
        }
    }

    free(buf);

    /* ----- statistics ----- */
    if (valid_passes == 0) {
        mm_log("BENCH: no valid passes, cannot compute statistics");
        for (int i = 0; i < nfiles; i++) free(files[i]);
        free(files);
        return false;
    }

    double sum = 0.0;
    for (int i = 0; i < valid_passes; i++) sum += pass_speeds[i];
    double avg_speed = sum / (double)valid_passes;

    double sorted[MM_BENCH_PASSES];
    for (int i = 0; i < valid_passes; i++) sorted[i] = pass_speeds[i];
    qsort(sorted, (size_t)valid_passes, sizeof(double), mm_cmp_double);
    double median_speed = (valid_passes % 2 == 1)
        ? sorted[valid_passes / 2]
        : (sorted[valid_passes / 2 - 1] + sorted[valid_passes / 2]) / 2.0;

    mm_log("BENCH RESULT: files=%d total_MiB=%.2f valid_passes=%d total_timeouts=%d "
           "avg=%.2f MiB/s median=%.2f MiB/s",
           nfiles, (double)total_bytes / (1024.0 * 1024.0),
           valid_passes, total_timeouts,
           avg_speed / (1024.0 * 1024.0),
           median_speed / (1024.0 * 1024.0));

    /* ----- persist to attempts.jsonl ----- */
    if (g_attempts_fp) {
        fprintf(g_attempts_fp,
                "{\"ts\":%lld,\"run\":\"%s\",\"cid\":\"%s\",\"op\":\"bench\","
                "\"status\":\"done\","
                "\"bench\":{\"files\":%d,\"total_bytes\":%lld,"
                "\"passes_valid\":%d,\"passes_requested\":%d,"
                "\"total_timeouts\":%d,\"timeout_sec\":%d,"
                "\"avg_bps\":%.0f,\"median_bps\":%.0f,"
                "\"avg_mibps\":%.3f,\"median_mibps\":%.3f}}\n",
                (long long)time(NULL), g_run_id, cid ? cid : "",
                nfiles, total_bytes,
                valid_passes, MM_BENCH_PASSES,
                total_timeouts, MM_BENCH_FILE_TIMEOUT_SEC,
                avg_speed, median_speed,
                avg_speed / (1024.0 * 1024.0),
                median_speed / (1024.0 * 1024.0));
        mm_flush_file(g_attempts_fp);
    }

    for (int i = 0; i < nfiles; i++) free(files[i]);
    free(files);
    return true;
}

/*
 * Run benchmark in a child process so parent scan can continue even if
 * benchmark path traversal/read hangs in kernel state.
 */
static bool mm_run_read_benchmark(const char *mount_root,
                                  const char *cid)
{
    pid_t pid = fork();
    if (pid < 0) {
        mm_log("BENCH watchdog: fork failed errno=%d %s (skipping benchmark)",
               errno, strerror(errno));
        mm_log_bench_watchdog_event(cid, mount_root, "fork_failed",
                                    MM_BENCH_TOTAL_TIMEOUT_SEC,
                                    "benchmark watchdog fork failed");
        return false;
    }

    if (pid == 0) {
        /* ---- child process ----
         * Silence stdout so child output doesn't interleave with parent's
         * live log stream.  Reopen the scan log file with a fresh fd so the
         * child gets its own file position and buffer, independent of the
         * parent's FILE*.  The attempts file is closed for the same reason;
         * benchmark inner code doesn't need to write JSONL events. */
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            close(devnull);
        }

        /* Replace shared scan log FILE* with a fresh one for this child. */
        if (g_scan_logfp) {
            fclose(g_scan_logfp);
            g_scan_logfp = NULL;
        }
        g_scan_logfp = fopen(MM_SCAN_LOG_FILE, "a");
        if (g_scan_logfp)
            setvbuf(g_scan_logfp, NULL, _IONBF, 0);

        /* Close attempts file — benchmark inner doesn't need JSONL events. */
        if (g_attempts_fp) {
            fclose(g_attempts_fp);
            g_attempts_fp = NULL;
        }

        bool ok = mm_run_read_benchmark_inner(mount_root, cid);
        _exit(ok ? 0 : 1);
    }

    /* ---- parent: log watchdog info after child is fully set up ---- */
    mm_log("BENCH watchdog: child=%d timeout=%ds", (int)pid, MM_BENCH_TOTAL_TIMEOUT_SEC);

    time_t start = time(NULL);
    while (true) {
        int status = 0;
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid) {
            if (WIFEXITED(status)) {
                mm_log("BENCH watchdog: child exited status=%d", WEXITSTATUS(status));
                return WEXITSTATUS(status) == 0;
            } else if (WIFSIGNALED(status)) {
                mm_log("BENCH watchdog: child killed by signal=%d", WTERMSIG(status));
                return false;
            } else {
                mm_log("BENCH watchdog: child finished (status=0x%X)", status);
                return false;
            }
        }

        if (time(NULL) - start >= (time_t)MM_BENCH_TOTAL_TIMEOUT_SEC)
            break;

        mm_sleep_us(200000);
    }

    mm_log("BENCH watchdog TIMEOUT: exceeded %ds, killing benchmark child=%d",
           MM_BENCH_TOTAL_TIMEOUT_SEC, (int)pid);
    mm_log_bench_watchdog_event(cid, mount_root, "timeout",
                                MM_BENCH_TOTAL_TIMEOUT_SEC,
                                "benchmark watchdog timeout; child killed");
    (void)kill(pid, SIGKILL);

    /* Best-effort reap without blocking the scan forever. */
    for (int i = 0; i < 25; i++) {
        int status = 0;
        pid_t w = waitpid(pid, &status, WNOHANG);
        if (w == pid)
            return false;
        mm_sleep_us(100000);
    }
    mm_log("BENCH watchdog: child not reaped quickly; continuing scan");
    return false;
}

/* =========================================================================
 * BRUTE-FORCE ENGINE
 * ========================================================================= */

/*
 * One complete brute-force pass.
 * Returns the number of successful mounts observed.
 */
static int mm_brute_force(const char *pfs_file, off_t file_size,
                           const char *mount_point,
                           const mm_scan_plan_t *plan)
{
    int successes = 0;
    bool preserve_active_mount = false;
    int total_lvd_tries   = 0;
    int total_lvd_success = 0;
    int total_nm_tries    = 0; /* executed in this run */
    int total_nm_success  = 0;
    int total_nm_skipped  = 0;

    const int total_lvd_max = plan->total_lvd_max;
    const int total_nm_max = plan->total_nm_max;

    mm_log("=== BRUTE FORCE START: %s -> %s ===", pfs_file, mount_point);
    mm_log("    deep=%d  stop_on_success=%d  skip_unmount_on_success=%d",
           MM_DEEP_BRUTE, MM_STOP_ON_SUCCESS, MM_SKIP_UNMOUNT_ON_SUCCESS);
    mm_log("    planned: lvd=%d nmount=%d", total_lvd_max, total_nm_max);
    if (MM_OPTIMIZED_MODE) {
        int raw_total_nm = plan->total_lvd_max * plan->raw_nm_per_lvd;
        mm_log("    optimized_mode=%d (%s) raw_total_nm=%d kept=%d pruned=%d (%.1f%% pruned)",
               MM_OPTIMIZED_MODE, mm_optimized_mode_desc(), raw_total_nm,
               total_nm_max, plan->total_pruned,
               raw_total_nm > 0 ? (100.0 * (double)plan->total_pruned / (double)raw_total_nm) : 0.0);
        mm_log("    nm_per_lvd: min=%d max=%d avg=%.2f raw=%d",
               plan->min_nm_per_lvd, plan->max_nm_per_lvd,
               total_lvd_max > 0 ? ((double)total_nm_max / (double)total_lvd_max) : 0.0,
               plan->raw_nm_per_lvd);
    } else {
        mm_log("    optimized_mode=0 (full brute-force)");
    }

    /* ================================================================
     * Outer loop: LVD attach parameters
     * ================================================================ */
    for (int lvd_linear_index = 0;
         lvd_linear_index < plan->total_lvd_max &&
         !(MM_STOP_ON_SUCCESS && successes) &&
         !preserve_active_mount;
         lvd_linear_index++) {

        const mm_lvd_combo_t *lvd = &plan->lvd_combos[lvd_linear_index];
        int it = lvd->it;
        int is = lvd->is;
        int ifp = lvd->ifp;
        int isu = lvd->isu;

        uint16_t image_type     = mm_image_types[it];
        uint32_t sector_size    = mm_sector_sizes[is];
        uint16_t norm_flags     = mm_flag_pairs[ifp].norm;
        uint16_t raw_flags      = mm_flag_pairs[ifp].raw;
        uint32_t secondary_unit = (isu == 0) ? sector_size : MM_SECONDARY_UNIT_FIXED;

        char devname[32] = {0};
        total_lvd_tries++;

        mm_log("LVD ATTEMPT [%d/%d] imgtype=%u sec=%u sec2=%u rawflags=0x%X normflags=0x%X",
               total_lvd_tries, total_lvd_max, image_type, sector_size, secondary_unit,
               (unsigned)raw_flags, (unsigned)norm_flags);

        int unit_id = mm_lvd_attach(pfs_file, file_size,
                                     image_type, sector_size,
                                     secondary_unit, norm_flags,
                                     devname);
        if (unit_id < 0) {
            /* LVD attach failed; skip all nmount combos for this set */
            mm_log("LVD FAIL [%d/%d]", total_lvd_tries, total_lvd_max);
            continue;
        }

        total_lvd_success++;
        mm_log("LVD OK [%d/%d] unit=%d dev=%s imgtype=%u sec=%u sec2=%u rawflags=0x%X normflags=0x%X",
               total_lvd_tries, total_lvd_max, unit_id, devname, image_type,
               sector_size, secondary_unit, (unsigned)raw_flags, (unsigned)norm_flags);

        /* ============================================================
         * Inner loop: nmount / PFS parameters
         * ============================================================ */
        bool detach_needed = true;

        for (int nm_local_index = 0;
             nm_local_index < lvd->nm_count &&
             !(MM_STOP_ON_SUCCESS && successes) &&
             !preserve_active_mount;
             nm_local_index++) {
                        const mm_nm_candidate_t *nm = &plan->nm_candidates[lvd->nm_offset + nm_local_index];
                        int ift = nm->ift;
                        int imk = nm->imk;
                        int ibu = nm->ibu;
                        int ispd = nm->ispd;
                        int iek = nm->iek;
                        int iro = nm->iro;
                        int ifo = nm->ifo;

                        bool sv        = (ispd == 3);
                        bool pg        = (ispd == 2);
                        bool disc      = (ispd == 1);
                        bool use_ekpfs = (iek == 0);
                        bool rdonly    = (iro == 1);
                        bool force     = (ifo == 1);

                        int attempt_index = lvd->nm_offset + nm_local_index + 1;
                        int z = attempt_index - 1;
                        if (z >= 0 && z < g_tracker.total && g_tracker.done[z]) {
                            total_nm_skipped++;
                            continue;
                        }

                        char combo[512];
                        char cid[96];
                        char errbuf[256];
                        int attempt_errno = 0;
                        const char *svs = sv ? "1" : "0";
                        const char *pgs = pg ? "1" : "0";
                        const char *dcs = disc ? "1" : "0";
                        errbuf[0] = '\0';
                        snprintf(cid, sizeof(cid), "%s-A%07d", g_run_id, attempt_index);
                        snprintf(combo, sizeof(combo),
                                 "fstype=%s mkeymode=%s budget=%s sv=%s pg=%s disc=%s ekpfs=%s ro=%s force=%s",
                                 mm_fstypes[ift], mm_mkeymodes[imk], mm_budgetids[ibu],
                                 svs, pgs, dcs,
                                 use_ekpfs ? "zero" : "none",
                                 rdonly ? "1" : "0",
                                 force ? "1" : "0");

                        total_nm_tries++;

                        char attempt_mount_point[PATH_MAX];
                        if (!mm_prepare_attempt_mount_point(mount_point,
                                                            attempt_index,
                                                            attempt_mount_point,
                                                            sizeof(attempt_mount_point))) {
                            mm_attempt_log_event(cid,
                                                 attempt_index, total_nm_max,
                                                 lvd_linear_index + 1, total_lvd_max,
                                                 image_type, sector_size, secondary_unit,
                                                 raw_flags, norm_flags,
                                                 mm_fstypes[ift], mm_mkeymodes[imk], mm_budgetids[ibu],
                                                 sv, pg, disc, use_ekpfs, rdonly, force,
                                                 "fail",
                                                 EINVAL,
                                                 "mountpoint_prepare_failed",
                                                 "failed to prepare attempt mountpoint");
                            if (z >= 0 && z < g_tracker.total && !g_tracker.done[z]) {
                                g_tracker.done[z] = true;
                                g_tracker.started[z] = false;
                                g_tracker.completed++;
                            }
                            continue;
                        }

                        mm_attempt_log_event(cid,
                                             attempt_index, total_nm_max,
                                             lvd_linear_index + 1, total_lvd_max,
                                             image_type, sector_size, secondary_unit,
                                             raw_flags, norm_flags,
                                             mm_fstypes[ift], mm_mkeymodes[imk], mm_budgetids[ibu],
                                             sv, pg, disc, use_ekpfs, rdonly, force,
                                             "start",
                                             0,
                                             "",
                                             "starting nmount attempt");
                        if (z >= 0 && z < g_tracker.total)
                            g_tracker.started[z] = true;
                        mm_log("NM START cid=%s scan=[%d/%d] mp=%s %s",
                               cid, attempt_index, total_nm_max, attempt_mount_point, combo);

                        bool ok = mm_try_pfs_nmount(devname, attempt_mount_point,
                                                     mm_fstypes[ift],
                                                     mm_mkeymodes[imk],
                                                     mm_budgetids[ibu],
                                                     sv, pg, disc,
                                                     use_ekpfs, rdonly, force,
                                                     combo, sizeof(combo),
                                                     errbuf, sizeof(errbuf),
                                                     &attempt_errno);
                        if (ok) {
                            bool benchmark_ok = true;

                            mm_log("NM MOUNTED scan=[%d/%d] cid=%s dev=%s mp=%s img=%u sec=%u sec2=%u raw=0x%X nm={%s}",
                                   attempt_index, total_nm_max,
                                   cid, devname, attempt_mount_point,
                                   image_type, sector_size, secondary_unit,
                                   (unsigned)raw_flags, combo);

                            /* wait, optionally list, benchmark */
                            snprintf(g_active_cid, sizeof(g_active_cid), "%s", cid);
                            mm_log("Waiting %d sec before post-mount actions...", MM_WAIT_AFTER_MOUNT_SEC);
                            mm_sleep_sec((unsigned)MM_WAIT_AFTER_MOUNT_SEC);
                            if (MM_LIST_AFTER_MOUNT) {
                                mm_list_dir_recursive(attempt_mount_point, attempt_mount_point, 0);
                            } else {
                                mm_log("LIST skipped: MM_LIST_AFTER_MOUNT=0");
                            }
                            if (MM_BENCH_ENABLED)
                                benchmark_ok = mm_run_read_benchmark(attempt_mount_point, cid);
                            g_active_cid[0] = '\0';

                            if (!benchmark_ok) {
                                mm_log("  benchmark validation failed; treating mount attempt as failure");
                                if (unmount(attempt_mount_point, MNT_FORCE) != 0)
                                    mm_log("  unmount after benchmark failure failed: %s", strerror(errno));
                                else
                                    mm_log("  unmounted after benchmark failure");
                                mm_attempt_log_event(cid,
                                                     attempt_index, total_nm_max,
                                                     lvd_linear_index + 1, total_lvd_max,
                                                     image_type, sector_size, secondary_unit,
                                                     raw_flags, norm_flags,
                                                     mm_fstypes[ift], mm_mkeymodes[imk], mm_budgetids[ibu],
                                                     sv, pg, disc, use_ekpfs, rdonly, force,
                                                     "fail",
                                                     0,
                                                     "benchmark_validation_failed",
                                                     "nmount succeeded but benchmark validation failed");
                                if (z >= 0 && z < g_tracker.total && !g_tracker.done[z]) {
                                    g_tracker.done[z] = true;
                                    g_tracker.started[z] = false;
                                    g_tracker.completed++;
                                }
                                continue;
                            }

                            total_nm_success++;
                            successes++;
                            mm_attempt_log_event(cid,
                                                 attempt_index, total_nm_max,
                                                 lvd_linear_index + 1, total_lvd_max,
                                                 image_type, sector_size, secondary_unit,
                                                 raw_flags, norm_flags,
                                                 mm_fstypes[ift], mm_mkeymodes[imk], mm_budgetids[ibu],
                                                 sv, pg, disc, use_ekpfs, rdonly, force,
                                                 "success",
                                                 0,
                                                 "",
                                                 "nmount and post-mount validation succeeded");
                            mm_log("*** SUCCESS scan=[%d/%d] success#%d cid=%s dev=%s mp=%s img=%u sec=%u sec2=%u raw=0x%X nm={%s} ***",
                                   attempt_index, total_nm_max, successes,
                                   cid, devname, attempt_mount_point,
                                   image_type, sector_size, secondary_unit,
                                   (unsigned)raw_flags, combo);
                            if (z >= 0 && z < g_tracker.total && !g_tracker.done[z]) {
                                g_tracker.done[z] = true;
                                g_tracker.started[z] = false;
                                g_tracker.completed++;
                            }

                            if (MM_SKIP_UNMOUNT_ON_SUCCESS) {
                                mm_log("  unmount skipped: preserving mount at %s and keeping LVD attached",
                                       attempt_mount_point);
                                detach_needed = false;
                                preserve_active_mount = true;
                            } else {
                                if (unmount(attempt_mount_point, MNT_FORCE) != 0)
                                    mm_log("  unmount failed: %s", strerror(errno));
                                else
                                    mm_log("  unmounted OK");
                            }

                            /* If stop on success, also signal outer loops */
                            if (MM_STOP_ON_SUCCESS || preserve_active_mount)
                                goto done_mount_attempts;

                        } else {
                            /* brief log only – full errmsg already logged inside */
                            mm_log("  FAIL scan=[%d/%d]: LVD imgtype=%u sec=%u fls=0x%X | %s",
                                   attempt_index, total_nm_max, image_type, sector_size,
                                   (unsigned)raw_flags, combo);
                            mm_attempt_log_event(cid,
                                                 attempt_index, total_nm_max,
                                                 lvd_linear_index + 1, total_lvd_max,
                                                 image_type, sector_size, secondary_unit,
                                                 raw_flags, norm_flags,
                                                 mm_fstypes[ift], mm_mkeymodes[imk], mm_budgetids[ibu],
                                                 sv, pg, disc, use_ekpfs, rdonly, force,
                                                 "fail",
                                                 attempt_errno,
                                                 errbuf,
                                                 "nmount failed");
                            if (z >= 0 && z < g_tracker.total && !g_tracker.done[z]) {
                                g_tracker.done[z] = true;
                                g_tracker.started[z] = false;
                                g_tracker.completed++;
                            }
                        }
        } /* nmount candidate */

done_mount_attempts:
        if (detach_needed) {
            mm_lvd_detach(unit_id);
            mm_log("--- LVD unit=%d detached", unit_id);
        }

    } /* lvd combo */

    mm_log("=== BRUTE FORCE DONE: lvd_tries=%d lvd_ok=%d nm_exec=%d nm_skip_resume=%d nm_ok=%d completed_total=%d/%d ===",
           total_lvd_tries, total_lvd_success, total_nm_tries,
           total_nm_skipped, total_nm_success, g_tracker.completed, g_tracker.total);
    if (preserve_active_mount)
        mm_log("preserved successful mount because MM_SKIP_UNMOUNT_ON_SUCCESS=1");

    return successes;
}

/* =========================================================================
 * MAIN
 * ========================================================================= */

int sceUserServiceInitialize(void *);
void sceUserServiceTerminate(void);
int sceAppInstUtilInitialize(void);

int main(void) {
    mm_log("================ APPLICATION START ================");
    /* Elevate privileges */
    mm_log("trying to elevate privileges...");
    kernel_set_ucred_authid(-1, MM_AUTHID_BASE);

    /* Set process name */
    mm_log("setting process name to micromount.elf");
    syscall(SYS_thr_set_name, -1, "micromount.elf");

    mm_log("start of mm_init_exec_id_and_mount_base");
    mm_init_exec_id_and_mount_base();

    mm_log("start of mm_build_run_id");
    mm_build_run_id();

    mm_log("start of mm_ensure_log_dirs");
    mm_ensure_log_dirs();

    mm_log("start of mm_log_open");
    mm_log_open();

    mm_log("start of mm_attempts_open_append");
    mm_attempts_open_append();

    mm_log("================ RUN START ================");
    mm_log("run_id=%s", g_run_id);
    mm_log("paths: scan_log=%s attempts=%s", MM_SCAN_LOG_FILE, MM_ATTEMPTS_FILE);

    /* Init SCE services (minimal set) */
    sceUserServiceInitialize(NULL);
    sceAppInstUtilInitialize();

    mm_log("micromount.elf starting");
    mm_log("Game ID   : %s", MM_GAME_ID);
    mm_log("Exec ID   : %s", g_exec_id);
    mm_log("PFS file  : %s", MM_PFS_FILE);
    mm_log("Mount base: %s", g_mount_point_base);
    mm_log("Mount fb  : %s", g_mount_fallback_base);
    mm_log("Mount cfg : sandbox=%d pre_unmount_base=%d pre_unmount_attempt=%d",
           MM_USE_SANDBOX_MOUNT_BASE, MM_PRE_UNMOUNT_BASE_PATH, MM_PRE_UNMOUNT_ATTEMPT_MP);
    mm_log("Search cfg: optimized_mode=%d (%s)", MM_OPTIMIZED_MODE, mm_optimized_mode_desc());
    mm_log("Deep brute: %s", MM_DEEP_BRUTE ? "YES" : "NO (set MM_DEEP_BRUTE=1 for full scan)");

    mm_scan_plan_t plan = mm_build_scan_plan();
    if (plan.total_lvd_max <= 0 || plan.total_nm_max <= 0 || !plan.lvd_combos || !plan.nm_candidates) {
        mm_log("ERROR: failed to build scan plan (lvd=%d nm=%d)", plan.total_lvd_max, plan.total_nm_max);
        mm_attempts_close();
        mm_log_close();
        sceUserServiceTerminate();
        return 1;
    }
    mm_tracker_load_from_attempts_file(plan.total_nm_max);
    mm_attempt_mark_recovered_crashes();

    int next_pending = mm_tracker_next_pending_attempt();
    mm_log("resume: completed=%d/%d recovered_crashes=%d next_pending=%d",
           g_tracker.completed, g_tracker.total, g_tracker.recovered_crashes, next_pending);
    mm_log("scan plan: total_lvd=%d total_nm=%d raw_nm_per_lvd=%d kept_nm_per_lvd[min=%d max=%d avg=%.2f] pruned=%d",
           plan.total_lvd_max, plan.total_nm_max, plan.raw_nm_per_lvd,
           plan.min_nm_per_lvd, plan.max_nm_per_lvd,
           plan.total_lvd_max > 0 ? ((double)plan.total_nm_max / (double)plan.total_lvd_max) : 0.0,
           plan.total_pruned);
    if (next_pending > 0) {
        char next_desc[512];
        mm_describe_attempt_index(&plan, next_pending, next_desc, sizeof(next_desc));
        mm_log("resume next: %s", next_desc);
    } else {
        mm_log("resume next: no pending attempts left");
    }

    /* Verify PFS file exists and get size */
    struct stat st;
    if (stat(MM_PFS_FILE, &st) != 0) {
        mm_log("ERROR: stat(%s) failed: %s", MM_PFS_FILE, strerror(errno));
        mm_log("Ensure /data/%s.pfs exists on the PS5.", MM_GAME_ID);
        mm_log("================ RUN END (error) ================");
        mm_free_scan_plan(&plan);
        mm_attempts_close();
        mm_log_close();
        sceUserServiceTerminate();
        return 1;
    }
    if (st.st_size <= 0) {
        mm_log("ERROR: %s is empty or has invalid size %lld",
               MM_PFS_FILE, (long long)st.st_size);
        mm_log("================ RUN END (error) ================");
        mm_free_scan_plan(&plan);
        mm_attempts_close();
        mm_log_close();
        sceUserServiceTerminate();
        return 1;
    }
    mm_log("PFS file size: %lld bytes (%.2f MiB)",
           (long long)st.st_size,
           (double)st.st_size / (1024.0 * 1024.0));

    /* Ensure mount point exists */
    const char *mount_point = mm_ensure_mount_point();
    if (!mount_point) {
        mm_log("ERROR: could not prepare any mount base path");
        mm_log("================ RUN END (error) ================");
        mm_free_scan_plan(&plan);
        mm_attempts_close();
        mm_log_close();
        sceUserServiceTerminate();
        return 1;
    }

    /* The per-attempt mount path is <mount_point>-<attempt_index>. */
    mm_log("PREP: using mount base prefix %s (attempts mount at suffix -N)", mount_point);
    if (MM_PRE_UNMOUNT_BASE_PATH) {
        mm_log("PREP: unmount pre-existing mount at base %s (if mounted)", mount_point);
        mm_try_unmount(mount_point);
        mm_log("PREP: unmount check done");
    } else {
        mm_log("PREP: base pre-unmount disabled");
    }

    /* One-shot compatibility probe matching the visible kstuff-lite setup. */
    mm_run_kstufflite_probe(MM_PFS_FILE, st.st_size, mount_point);

    /* Run brute force */
    int successes = mm_brute_force(MM_PFS_FILE, st.st_size, mount_point, &plan);

    if (successes == 0)
        mm_log("No working combination found. Check logs for hints.");
    else
        mm_log("Done. %d successful mount(s) found.", successes);

    mm_log("resume-final: completed=%d/%d", g_tracker.completed, g_tracker.total);
    mm_log("micromount.elf finished.");
    mm_log("================ RUN END ================");
    mm_free_scan_plan(&plan);
    mm_attempts_close();
    mm_log_close();
    sceUserServiceTerminate();
    return 0;
}
