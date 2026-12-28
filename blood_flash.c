#define _GNU_SOURCE
#include <dlfcn.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include <android/sharedmem.h>

// ---------------------------------------------------------------------------
// Constants
// ---------------------------------------------------------------------------

#define DSU_SLOT           "dsu"
#define DSU_DATA_DIR       "/data/gsi/dsu/dsu"
#define DSU_META_DIR       "/metadata/gsi/dsu"
#define DSU_ONESHOT_FILE   "/metadata/gsi/dsu/one_shot_boot"
#define META_ENC_PARENT    "/metadata/vold/metadata_encryption/dsu"
#define META_ENC_DIR       "/metadata/vold/metadata_encryption/dsu/dsu"
#define KEEP_DATA_BAK      "/data/gsi/.blood_keep_ud"
#define KEEP_META_ENC_BAK  "/metadata/vold/metadata_encryption/.blood_keep_enc"
#define TMP_DIR            "/data/local/tmp"
#define PROG_FILE          "/data/local/tmp/.blood_dsu_prog"
#define LOG_FILE           "/data/local/tmp/.blood_dsu_log"
#define CHUNK_SIZE         (1024 * 1024)

#define DSU_DESCRIPTOR     "android.os.image.IDynamicSystemService"

// Verified on Android 16 (10c248ab) via dexdump of /system/framework/framework.jar
#define TX_START_INSTALLATION     1u
#define TX_CREATE_PARTITION       2u
#define TX_CLOSE_PARTITION        3u
#define TX_FINISH_INSTALLATION    4u
#define TX_GET_INSTALL_PROGRESS   5u
#define TX_ABORT                  6u
#define TX_IS_IN_USE              7u
#define TX_IS_INSTALLED           8u
#define TX_IS_ENABLED             9u
#define TX_REMOVE                10u
#define TX_SET_ENABLE            11u
#define TX_SET_ASHMEM            12u
#define TX_SUBMIT_FROM_ASHMEM    13u
#define TX_SUGGEST_SCRATCH_SIZE  15u
#define TX_GET_ACTIVE_DSU_SLOT   16u

// OTA payload.bin op types
#define OP_REPLACE     0
#define OP_REPLACE_BZ  1
#define OP_ZERO        6
#define OP_REPLACE_XZ  8

// ---------------------------------------------------------------------------
// Progress & logging
// ---------------------------------------------------------------------------

static bool g_progress_to_file = false;
static FILE *g_log_fp = NULL;
static char g_run_id[64] = {0};

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

static void report_prog(int pct, const char *msg, int done, int err) {
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    if (g_progress_to_file) {
        FILE *fp = fopen(PROG_FILE ".tmp", "w");
        if (fp) {
            if (g_run_id[0] != '\0') fprintf(fp, "RUN=%s\n", g_run_id);
            fprintf(fp, "PCT=%d\nMSG=%s\nDONE=%d\nERR=%d\n", pct, msg, done, err);
            fclose(fp);
            rename(PROG_FILE ".tmp", PROG_FILE);
        }
    }
    fprintf(stdout, "PROGRESS run=%s pct=%d done=%d err=%d %s\n", g_run_id, pct, done, err, msg);
    fflush(stdout);
}

static void log_msg(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (g_log_fp) {
        fprintf(g_log_fp, "%s\n", buf);
        fflush(g_log_fp);
    }
    fprintf(stdout, "LOG %s\n", buf);
    fflush(stdout);
}

static void fmt_gib(uint64_t bytes, char *out, size_t cap) {
    if (bytes >= (1024ULL * 1024ULL * 1024ULL)) {
        snprintf(out, cap, "%.2f GB", (double)bytes / (1024.0 * 1024.0 * 1024.0));
    } else {
        snprintf(out, cap, "%.1f MB", (double)bytes / (1024.0 * 1024.0));
    }
}

static int run_sh(const char *cmd) {
    int rc = system(cmd);
    return (rc == -1) ? -1 : WEXITSTATUS(rc);
}

static void delete_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (S_ISDIR(st.st_mode)) {
        DIR *d = opendir(path);
        if (d) {
            struct dirent *de;
            char sub[PATH_MAX];
            while ((de = readdir(d)) != NULL) {
                if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
                snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
                delete_tree(sub);
            }
            closedir(d);
        }
        rmdir(path);
    } else {
        unlink(path);
    }
}

static char *read_small_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    char *buf = (char *)calloc(1, 4096);
    if (!buf) { fclose(fp); return NULL; }
    size_t n = fread(buf, 1, 4095, fp);
    fclose(fp);
    buf[n] = '\0';
    return buf;
}

static bool write_small_file(const char *path, const char *text) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    size_t len = strlen(text);
    bool ok = (fwrite(text, 1, len, fp) == len);
    fflush(fp);
    fsync(fileno(fp));
    fclose(fp);
    return ok;
}

static bool ends_with_ci(const char *s, const char *suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    if (lf > ls) return false;
    return strcasecmp(s + ls - lf, suf) == 0;
}

// ---------------------------------------------------------------------------
// Dynamic libbinder_ndk.so client (100% pure C, zero Java/DEX)
// ---------------------------------------------------------------------------

typedef struct AIBinder AIBinder;
typedef struct AParcel AParcel;
typedef int32_t binder_status_t;
typedef uint32_t transaction_code_t;
typedef uint32_t binder_flags_t;
typedef const char *(*AParcel_stringAllocator)(void *stringData, int32_t length, char **buffer);

typedef struct {
    void *lib;
    AIBinder *(*getService)(const char *instance);
    void (*decStrong)(AIBinder *binder);
    binder_status_t (*prepareTx)(AIBinder *binder, AParcel **in);
    binder_status_t (*transact)(AIBinder *binder, transaction_code_t code, AParcel **in, AParcel **out, binder_flags_t flags);
    void (*deleteParcel)(AParcel *p);
    binder_status_t (*readStatusHeader)(const AParcel *p, int32_t *status);
    void (*deleteStatus)(void *status);
    bool (*statusIsOk)(const void *status);
    int32_t (*statusGetEx)(const void *status);
    binder_status_t (*writeString)(AParcel *p, const char *s, int32_t len);
    binder_status_t (*writeInt64)(AParcel *p, int64_t v);
    binder_status_t (*writeBool)(AParcel *p, bool v);
    binder_status_t (*writePfd)(AParcel *p, int fd);
    binder_status_t (*readBool)(const AParcel *p, bool *v);
    binder_status_t (*readInt32)(const AParcel *p, int32_t *v);
    binder_status_t (*readInt64)(const AParcel *p, int64_t *v);
    binder_status_t (*readString)(const AParcel *p, void *data, AParcel_stringAllocator alloc);
    binder_status_t (*writeToken)(AParcel *p, const char *desc);
    AIBinder *svc;
} DsuBinder;

static void *utf8_alloc_cb(void *data, int32_t len, char **buf) {
    (void)buf;
    if (len < 0) { *(char **)data = NULL; return NULL; }
    char *s = (char *)calloc(1, (size_t)len + 1);
    *(char **)data = s;
    return s;
}

static bool binder_string_alloc(void *data, int32_t len, char **buf) {
    if (len < 0) { *(char **)data = NULL; *buf = NULL; return true; }
    char *s = (char *)calloc(1, (size_t)len + 1);
    if (!s) return false;
    *(char **)data = s;
    *buf = s;
    return true;
}

// Note: AIDL interface token on Java side uses UTF-16 string + strict mode policy int32.
// AParcel_writeInterfaceToken in libbinder_ndk handles this automatically if present,
// otherwise we write it manually via AParcel_writeInt32(STRICT_MODE=0) + UTF-16!
typedef binder_status_t (*WriteI32Fn)(AParcel *p, int32_t v);
static WriteI32Fn g_write_i32 = NULL;

static bool write_interface_token(DsuBinder *b, AParcel *in) {
    // Try official AParcel_writeInterfaceToken if resolved
    if (b->writeToken) {
        return b->writeToken(in, DSU_DESCRIPTOR) == 0;
    }
    // Fallback: write Android Java Parcel interface header:
    //   int32 strictModePolicy (0), int32 workSourceUid (-1), int32 header (0), string16 descriptor
    // Better: use writeString — wait, Android 16 strict header is handled by libbinder_ndk's
    // AParcel_writeInterfaceToken or AIBinder_Class_define + AIBinder_prepareTransaction!
    return false;
}

typedef struct AIBinder_Class AIBinder_Class;
typedef void *(*OnCreateFn)(void *args);
typedef void (*OnDestroyFn)(void *userData);
typedef binder_status_t (*OnTransactFn)(AIBinder *b, transaction_code_t code, const AParcel *in, AParcel *out);
static AIBinder_Class *(*g_class_define)(const char *desc, OnCreateFn, OnDestroyFn, OnTransactFn) = NULL;
static bool (*g_associate_class)(AIBinder *binder, const AIBinder_Class *clazz) = NULL;
static void (*g_status_delete)(void *st) = NULL;
static bool (*g_status_is_ok)(const void *st) = NULL;

typedef struct AStatus AStatus;
typedef binder_status_t (*ReadStatusHdrFn)(const AParcel *p, AStatus **status);

static void *dummy_on_create(void *args) { (void)args; return NULL; }
static void dummy_on_destroy(void *ud) { (void)ud; }
static binder_status_t dummy_on_transact(AIBinder *b, transaction_code_t c, const AParcel *in, AParcel *out) {
    (void)b; (void)c; (void)in; (void)out; return -38;
}

static bool binder_init(DsuBinder *b) {
    memset(b, 0, sizeof(*b));
    b->lib = dlopen("/system/lib64/libbinder_ndk.so", RTLD_NOW);
    if (!b->lib) {
        log_msg("dlopen libbinder_ndk.so failed: %s", dlerror());
        return false;
    }
    b->getService = dlsym(b->lib, "AServiceManager_getService");
    if (!b->getService) b->getService = dlsym(b->lib, "AServiceManager_checkService");
    b->decStrong = dlsym(b->lib, "AIBinder_decStrong");
    b->prepareTx = dlsym(b->lib, "AIBinder_prepareTransaction");
    b->transact = dlsym(b->lib, "AIBinder_transact");
    b->deleteParcel = dlsym(b->lib, "AParcel_delete");
    b->readStatusHeader = dlsym(b->lib, "AParcel_readStatusHeader");
    b->writeString = dlsym(b->lib, "AParcel_writeString");
    b->writeInt64 = dlsym(b->lib, "AParcel_writeInt64");
    b->writeBool = dlsym(b->lib, "AParcel_writeBool");
    b->writePfd = dlsym(b->lib, "AParcel_writeParcelFileDescriptor");
    b->readBool = dlsym(b->lib, "AParcel_readBool");
    b->readInt32 = dlsym(b->lib, "AParcel_readInt32");
    b->readInt64 = dlsym(b->lib, "AParcel_readInt64");
    b->readString = dlsym(b->lib, "AParcel_readString");
    b->writeToken = dlsym(b->lib, "AParcel_writeInterfaceToken");
    g_write_i32 = dlsym(b->lib, "AParcel_writeInt32");
    g_class_define = dlsym(b->lib, "AIBinder_Class_define");
    g_associate_class = dlsym(b->lib, "AIBinder_associateClass");
    g_status_delete = dlsym(b->lib, "AStatus_delete");
    g_status_is_ok = dlsym(b->lib, "AStatus_isOk");

    if (!b->getService || !b->prepareTx || !b->transact || !b->deleteParcel ||
        !b->writeBool || !b->writeInt64 || !b->writeString || !b->writePfd ||
        !b->readBool || !b->readInt32 || !b->readInt64 || !b->readStatusHeader) {
        log_msg("Missing required libbinder_ndk symbols");
        return false;
    }

    b->svc = b->getService("dynamic_system");
    if (!b->svc) {
        log_msg("AServiceManager_getService(dynamic_system) returned NULL");
        return false;
    }
    if (g_class_define && g_associate_class) {
        AIBinder_Class *cls = g_class_define(DSU_DESCRIPTOR, dummy_on_create, dummy_on_destroy, dummy_on_transact);
        if (cls) {
            bool assoc = g_associate_class(b->svc, cls);
            if (!assoc) log_msg("AIBinder_associateClass(%s) returned false", DSU_DESCRIPTOR);
        } else {
            log_msg("AIBinder_Class_define(%s) returned NULL", DSU_DESCRIPTOR);
        }
    }
    (void)utf8_alloc_cb;
    (void)write_interface_token;
    return true;
}

static void binder_close(DsuBinder *b) {
    if (b->svc && b->decStrong) b->decStrong(b->svc);
    b->svc = NULL;
    if (b->lib) dlclose(b->lib);
    b->lib = NULL;
}

static bool tx_check_status(DsuBinder *b, AParcel *out) {
    AStatus *st = NULL;
    ReadStatusHdrFn fn = (ReadStatusHdrFn)b->readStatusHeader;
    if (fn(out, &st) != 0) return false;
    bool ok = true;
    if (st) {
        if (g_status_is_ok) ok = g_status_is_ok(st);
        if (g_status_delete) g_status_delete(st);
    }
    return ok;
}

static bool tx_noarg_bool(DsuBinder *b, uint32_t code, bool *res_out) {
    AParcel *in = NULL, *out = NULL;
    if (b->prepareTx(b->svc, &in) != 0) return false;
    if (b->transact(b->svc, code, &in, &out, 0) != 0 || !out) return false;
    bool ok = tx_check_status(b, out);
    bool val = false;
    if (ok) ok = (b->readBool(out, &val) == 0);
    b->deleteParcel(out);
    if (res_out) *res_out = val;
    return ok;
}

static bool tx_start_install(DsuBinder *b, const char *slot, bool *res_out) {
    AParcel *in = NULL, *out = NULL;
    if (b->prepareTx(b->svc, &in) != 0) return false;
    if (b->writeString(in, slot, (int32_t)strlen(slot)) != 0) { b->deleteParcel(in); return false; }
    if (b->transact(b->svc, TX_START_INSTALLATION, &in, &out, 0) != 0 || !out) return false;
    bool ok = tx_check_status(b, out);
    bool val = false;
    if (ok) ok = (b->readBool(out, &val) == 0);
    b->deleteParcel(out);
    if (res_out) *res_out = val;
    return ok;
}

static bool tx_create_part(DsuBinder *b, const char *name, int64_t size, bool ro, int32_t *rc_out) {
    AParcel *in = NULL, *out = NULL;
    if (b->prepareTx(b->svc, &in) != 0) return false;
    if (b->writeString(in, name, (int32_t)strlen(name)) != 0 ||
        b->writeInt64(in, size) != 0 ||
        b->writeBool(in, ro) != 0) { b->deleteParcel(in); return false; }
    if (b->transact(b->svc, TX_CREATE_PARTITION, &in, &out, 0) != 0 || !out) return false;
    bool ok = tx_check_status(b, out);
    int32_t rc = -1;
    if (ok) ok = (b->readInt32(out, &rc) == 0);
    b->deleteParcel(out);
    if (rc_out) *rc_out = rc;
    return ok;
}

static bool tx_set_enable(DsuBinder *b, bool enable, bool one_shot, bool *res_out) {
    AParcel *in = NULL, *out = NULL;
    if (b->prepareTx(b->svc, &in) != 0) return false;
    if (b->writeBool(in, enable) != 0 || b->writeBool(in, one_shot) != 0) { b->deleteParcel(in); return false; }
    if (b->transact(b->svc, TX_SET_ENABLE, &in, &out, 0) != 0 || !out) return false;
    bool ok = tx_check_status(b, out);
    bool val = false;
    if (ok) ok = (b->readBool(out, &val) == 0);
    b->deleteParcel(out);
    if (res_out) *res_out = val;
    return ok;
}

static bool tx_set_ashmem(DsuBinder *b, int fd, int64_t size, bool *res_out) {
    AParcel *in = NULL, *out = NULL;
    if (b->prepareTx(b->svc, &in) != 0) return false;
    // Per NDK binder_parcel.h: AParcel_writeParcelFileDescriptor writes android.os.ParcelFileDescriptor directly
    if (b->writePfd(in, fd) != 0 || b->writeInt64(in, size) != 0) { b->deleteParcel(in); return false; }
    if (b->transact(b->svc, TX_SET_ASHMEM, &in, &out, 0) != 0 || !out) return false;
    bool ok = tx_check_status(b, out);
    bool val = false;
    if (ok) ok = (b->readBool(out, &val) == 0);
    b->deleteParcel(out);
    if (res_out) *res_out = val;
    return ok;
}

static bool tx_submit_ashmem(DsuBinder *b, int64_t bytes, bool *res_out) {
    AParcel *in = NULL, *out = NULL;
    if (b->prepareTx(b->svc, &in) != 0) return false;
    if (b->writeInt64(in, bytes) != 0) { b->deleteParcel(in); return false; }
    if (b->transact(b->svc, TX_SUBMIT_FROM_ASHMEM, &in, &out, 0) != 0 || !out) return false;
    bool ok = tx_check_status(b, out);
    bool val = false;
    if (ok) ok = (b->readBool(out, &val) == 0);
    b->deleteParcel(out);
    if (res_out) *res_out = val;
    return ok;
}

static bool tx_suggest_scratch(DsuBinder *b, int64_t *out_sz) {
    AParcel *in = NULL, *out = NULL;
    if (b->prepareTx(b->svc, &in) != 0) return false;
    if (b->transact(b->svc, TX_SUGGEST_SCRATCH_SIZE, &in, &out, 0) != 0 || !out) return false;
    bool ok = tx_check_status(b, out);
    int64_t v = 0;
    if (ok) ok = (b->readInt64(out, &v) == 0);
    b->deleteParcel(out);
    if (out_sz) *out_sz = v;
    return ok;
}

static char *tx_active_slot(DsuBinder *b) {
    AParcel *in = NULL, *out = NULL;
    if (b->prepareTx(b->svc, &in) != 0) return NULL;
    if (b->transact(b->svc, TX_GET_ACTIVE_DSU_SLOT, &in, &out, 0) != 0 || !out) return NULL;
    char *s = NULL;
    if (tx_check_status(b, out) && b->readString) {
        (void)b->readString(out, &s, (AParcel_stringAllocator)binder_string_alloc);
    }
    b->deleteParcel(out);
    return s;
}

// ---------------------------------------------------------------------------
// Dynamic liblzma.so loader (for OTA payload.bin REPLACE_XZ, zero APK bloat!)
// ---------------------------------------------------------------------------

typedef int (*LzmaDecodeFn)(
    const uint64_t *memlimit, uint32_t flags, const void *allocator,
    const uint8_t *in, size_t *in_pos, size_t in_size,
    uint8_t *out, size_t *out_pos, size_t out_size);

static void *g_lzma_lib = NULL;
static LzmaDecodeFn g_lzma_decode = NULL;

static bool ensure_lzma(void) {
    if (g_lzma_decode) return true;
    g_lzma_lib = dlopen("/system/lib64/liblzma.so", RTLD_NOW);
    if (!g_lzma_lib) return false;
    g_lzma_decode = dlsym(g_lzma_lib, "lzma_stream_buffer_decode");
    return g_lzma_decode != NULL;
}

// ---------------------------------------------------------------------------
// Little/Big endian helpers
// ---------------------------------------------------------------------------

static uint16_t u16le(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static uint32_t u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t u64le(const uint8_t *p) {
    return (uint64_t)u32le(p) | ((uint64_t)u32le(p + 4) << 32);
}
static uint32_t u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static uint64_t u64be(const uint8_t *p) {
    return ((uint64_t)u32be(p) << 32) | (uint64_t)u32be(p + 4);
}

static ssize_t pread_all(int fd, void *buf, size_t n, uint64_t off) {
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = pread64(fd, p + got, n - got, (off64_t)(off + got));
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        if (r == 0) break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static ssize_t pwrite_all(int fd, const void *buf, size_t n, uint64_t off) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t put = 0;
    while (put < n) {
        ssize_t w = pwrite64(fd, p + put, n - put, (off64_t)(off + put));
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        put += (size_t)w;
    }
    return (ssize_t)put;
}

// ---------------------------------------------------------------------------
// ZIP / ZIP64 reader (handles 8.9GB+ archives cleanly!)
// ---------------------------------------------------------------------------

typedef struct {
    char name[256];
    uint16_t method;
    uint64_t comp_size;
    uint64_t uncomp_size;
    uint64_t local_off;
    uint64_t data_off; // resolved lazily
} ZipEnt;

typedef struct {
    int fd;
    uint64_t file_size;
    ZipEnt *entries;
    size_t count;
} ZipArc;

static bool zip_open_arc(const char *path, ZipArc *z) {
    memset(z, 0, sizeof(*z));
    z->fd = open(path, O_RDONLY);
    if (z->fd < 0) return false;
    struct stat st;
    if (fstat(z->fd, &st) != 0) { close(z->fd); z->fd = -1; return false; }
    z->file_size = (uint64_t)st.st_size;

    uint64_t max_tail = z->file_size < 65557ULL ? z->file_size : 65557ULL;
    uint64_t tail_off = z->file_size - max_tail;
    uint8_t *tail = (uint8_t *)malloc((size_t)max_tail);
    if (!tail || pread_all(z->fd, tail, (size_t)max_tail, tail_off) != (ssize_t)max_tail) {
        free(tail); close(z->fd); z->fd = -1; return false;
    }

    int64_t eocd = -1;
    for (int64_t i = (int64_t)max_tail - 22; i >= 0; i--) {
        if (tail[i] == 0x50 && tail[i + 1] == 0x4b && tail[i + 2] == 0x05 && tail[i + 3] == 0x06) {
            eocd = i;
            break;
        }
    }
    if (eocd < 0) { free(tail); close(z->fd); z->fd = -1; return false; }

    uint64_t cd_entries = u16le(tail + eocd + 10);
    uint64_t cd_off = u32le(tail + eocd + 16);

    if ((cd_off == 0xFFFFFFFFULL || cd_entries == 0xFFFFULL) && eocd >= 20) {
        int64_t loc = eocd - 20;
        if (tail[loc] == 0x50 && tail[loc + 1] == 0x4b && tail[loc + 2] == 0x06 && tail[loc + 3] == 0x07) {
            uint64_t z64_off = u64le(tail + loc + 8);
            uint8_t z64[56];
            if (pread_all(z->fd, z64, sizeof(z64), z64_off) == sizeof(z64) &&
                z64[0] == 0x50 && z64[1] == 0x4b && z64[2] == 0x06 && z64[3] == 0x06) {
                cd_entries = u64le(z64 + 32);
                cd_off = u64le(z64 + 48);
            }
        }
    }
    free(tail);

    if (cd_entries == 0 || cd_entries > 65536ULL) { close(z->fd); z->fd = -1; return false; }
    z->entries = (ZipEnt *)calloc((size_t)cd_entries, sizeof(ZipEnt));
    if (!z->entries) { close(z->fd); z->fd = -1; return false; }

    uint64_t pos = cd_off;
    for (uint64_t i = 0; i < cd_entries; i++) {
        uint8_t hdr[46];
        if (pread_all(z->fd, hdr, sizeof(hdr), pos) != sizeof(hdr)) break;
        if (hdr[0] != 0x50 || hdr[1] != 0x4b || hdr[2] != 0x01 || hdr[3] != 0x02) break;
        pos += 46;

        uint16_t method = u16le(hdr + 10);
        uint64_t comp_sz = u32le(hdr + 20);
        uint64_t uncomp_sz = u32le(hdr + 24);
        uint16_t nlen = u16le(hdr + 28);
        uint16_t elen = u16le(hdr + 30);
        uint16_t clen = u16le(hdr + 32);
        uint64_t loff = u32le(hdr + 42);

        ZipEnt *e = &z->entries[z->count];
        size_t copy_n = nlen < sizeof(e->name) - 1 ? nlen : sizeof(e->name) - 1;
        if (pread_all(z->fd, e->name, copy_n, pos) != (ssize_t)copy_n) break;
        e->name[copy_n] = '\0';
        pos += nlen;

        if (elen > 0) {
            uint8_t *extra = (uint8_t *)malloc(elen);
            if (extra && pread_all(z->fd, extra, elen, pos) == elen) {
                uint32_t ei = 0;
                while (ei + 4 <= elen) {
                    uint16_t id = u16le(extra + ei);
                    uint16_t sz = u16le(extra + ei + 2);
                    ei += 4;
                    if (id == 0x0001 && ei + sz <= elen) {
                        uint32_t p = ei;
                        if (uncomp_sz == 0xFFFFFFFFULL && p + 8 <= ei + sz) { uncomp_sz = u64le(extra + p); p += 8; }
                        if (comp_sz == 0xFFFFFFFFULL && p + 8 <= ei + sz) { comp_sz = u64le(extra + p); p += 8; }
                        if (loff == 0xFFFFFFFFULL && p + 8 <= ei + sz) { loff = u64le(extra + p); }
                    }
                    ei += sz;
                }
            }
            free(extra);
        }
        pos += elen + clen;

        e->method = method;
        e->comp_size = comp_sz;
        e->uncomp_size = uncomp_sz;
        e->local_off = loff;
        z->count++;
    }
    return true;
}

static bool zip_resolve_data_off(ZipArc *z, ZipEnt *e) {
    if (e->data_off > 0) return true;
    uint8_t lfh[30];
    if (pread_all(z->fd, lfh, sizeof(lfh), e->local_off) != sizeof(lfh)) return false;
    if (lfh[0] != 0x50 || lfh[1] != 0x4b || lfh[2] != 0x03 || lfh[3] != 0x04) return false;
    uint16_t nlen = u16le(lfh + 26);
    uint16_t elen = u16le(lfh + 28);
    e->data_off = e->local_off + 30ULL + nlen + elen;
    return true;
}

static ZipEnt *zip_find(ZipArc *z, const char *name) {
    for (size_t i = 0; i < z->count; i++) {
        if (strcmp(z->entries[i].name, name) == 0) return &z->entries[i];
    }
    return NULL;
}

static void zip_close_arc(ZipArc *z) {
    free(z->entries);
    z->entries = NULL;
    if (z->fd >= 0) close(z->fd);
    z->fd = -1;
}

// Callback receiving decoded chunk bytes
typedef bool (*ChunkSink)(void *ctx, const uint8_t *data, size_t len);

static bool zip_stream_entry(ZipArc *z, ZipEnt *e, ChunkSink sink, void *ctx) {
    if (!zip_resolve_data_off(z, e)) return false;
    uint8_t *inbuf = (uint8_t *)malloc(CHUNK_SIZE);
    if (!inbuf) return false;

    if (e->method == 0) {
        uint64_t left = e->uncomp_size;
        uint64_t off = e->data_off;
        while (left > 0) {
            size_t want = left < CHUNK_SIZE ? (size_t)left : CHUNK_SIZE;
            if (pread_all(z->fd, inbuf, want, off) != (ssize_t)want) { free(inbuf); return false; }
            if (!sink(ctx, inbuf, want)) { free(inbuf); return false; }
            off += want;
            left -= want;
        }
        free(inbuf);
        return true;
    }

    if (e->method == 8) {
        uint8_t *outbuf = (uint8_t *)malloc(CHUNK_SIZE);
        if (!outbuf) { free(inbuf); return false; }
        z_stream zs;
        memset(&zs, 0, sizeof(zs));
        if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) { free(inbuf); free(outbuf); return false; }

        uint64_t left = e->comp_size;
        uint64_t off = e->data_off;
        int rc = Z_OK;
        bool ok = true;
        while (rc != Z_STREAM_END && ok) {
            if (zs.avail_in == 0 && left > 0) {
                size_t want = left < CHUNK_SIZE ? (size_t)left : CHUNK_SIZE;
                if (pread_all(z->fd, inbuf, want, off) != (ssize_t)want) { ok = false; break; }
                off += want; left -= want;
                zs.next_in = inbuf; zs.avail_in = (uInt)want;
            }
            zs.next_out = outbuf; zs.avail_out = CHUNK_SIZE;
            rc = inflate(&zs, Z_NO_FLUSH);
            if (rc != Z_OK && rc != Z_STREAM_END) { ok = false; break; }
            size_t produced = CHUNK_SIZE - zs.avail_out;
            if (produced > 0 && !sink(ctx, outbuf, produced)) { ok = false; break; }
            if (zs.avail_in == 0 && left == 0 && rc != Z_STREAM_END) { ok = false; break; }
        }
        inflateEnd(&zs);
        free(inbuf);
        free(outbuf);
        return ok;
    }

    free(inbuf);
    log_msg("Unsupported ZIP compression method %u for %s", e->method, e->name);
    return false;
}

// ---------------------------------------------------------------------------
// Streaming gzip (.img.gz / .gz) — zero temp file on disk!
// ---------------------------------------------------------------------------

static bool check_gzip_magic(const char *path) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t m[2] = {0, 0};
    bool ok = (read(fd, m, 2) == 2 && m[0] == 0x1F && m[1] == 0x8B);
    close(fd);
    return ok;
}

static bool gzip_stream(const char *path, ChunkSink sink, void *ctx, uint64_t *out_total) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return false;
    uint8_t *inbuf = (uint8_t *)malloc(CHUNK_SIZE);
    uint8_t *outbuf = (uint8_t *)malloc(CHUNK_SIZE);
    if (!inbuf || !outbuf) { free(inbuf); free(outbuf); fclose(fp); return false; }

    z_stream zs;
    memset(&zs, 0, sizeof(zs));
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        free(inbuf); free(outbuf); fclose(fp); return false;
    }

    uint64_t total = 0;
    int rc = Z_OK;
    bool ok = true;
    while (rc != Z_STREAM_END && ok) {
        if (zs.avail_in == 0) {
            size_t n = fread(inbuf, 1, CHUNK_SIZE, fp);
            if (n == 0) { ok = (rc == Z_STREAM_END); break; }
            zs.next_in = inbuf; zs.avail_in = (uInt)n;
        }
        zs.next_out = outbuf; zs.avail_out = CHUNK_SIZE;
        rc = inflate(&zs, Z_NO_FLUSH);
        if (rc != Z_OK && rc != Z_STREAM_END) { ok = false; break; }
        size_t got = CHUNK_SIZE - zs.avail_out;
        if (got > 0) {
            total += got;
            if (sink && !sink(ctx, outbuf, got)) { ok = false; break; }
        }
    }
    inflateEnd(&zs);
    free(inbuf);
    free(outbuf);
    fclose(fp);
    if (out_total) *out_total = total;
    return ok;
}

// ---------------------------------------------------------------------------
// A/B OTA payload.bin (CrAU v2) protobuf parser & extractor
// ---------------------------------------------------------------------------

typedef struct { uint64_t start, count; } PlExtent;
typedef struct {
    int type;
    uint64_t data_off, data_len;
    PlExtent *extents;
    size_t ext_count;
} PlOp;

typedef struct {
    char name[128];
    uint64_t size;
    PlOp *ops;
    size_t op_count;
} PlPart;

typedef struct {
    uint64_t block_size;
    uint64_t data_start_off; // relative to payload.bin start
    PlPart *parts;
    size_t part_count;
    uint64_t total_dyn_bytes;
    uint64_t max_part_bytes;
} PlManifest;

typedef struct { const uint8_t *buf; size_t pos, end; } Proto;

static uint64_t proto_varint(Proto *p) {
    uint64_t res = 0; int shift = 0;
    while (p->pos < p->end) {
        uint8_t b = p->buf[p->pos++];
        res |= (uint64_t)(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return res;
        shift += 7;
        if (shift >= 70) break;
    }
    return res;
}

static void proto_skip(Proto *p, int wt) {
    if (wt == 0) (void)proto_varint(p);
    else if (wt == 1) p->pos = (p->pos + 8 <= p->end) ? p->pos + 8 : p->end;
    else if (wt == 2) { uint64_t l = proto_varint(p); p->pos = (p->pos + l <= p->end) ? p->pos + (size_t)l : p->end; }
    else if (wt == 5) p->pos = (p->pos + 4 <= p->end) ? p->pos + 4 : p->end;
    else p->pos = p->end;
}

static void parse_extent(const uint8_t *buf, size_t s, size_t len, PlExtent *ex) {
    Proto p = { buf, s, s + len };
    ex->start = 0; ex->count = 0;
    while (p.pos < p.end) {
        uint64_t tag = proto_varint(&p);
        int fn = (int)(tag >> 3), wt = (int)(tag & 7);
        if (fn == 1 && wt == 0) ex->start = proto_varint(&p);
        else if (fn == 2 && wt == 0) ex->count = proto_varint(&p);
        else proto_skip(&p, wt);
    }
}

static void parse_op(const uint8_t *buf, size_t s, size_t len, PlOp *op) {
    Proto p = { buf, s, s + len };
    memset(op, 0, sizeof(*op));
    op->type = -1;
    size_t cap = 0;
    while (p.pos < p.end) {
        uint64_t tag = proto_varint(&p);
        int fn = (int)(tag >> 3), wt = (int)(tag & 7);
        if (fn == 1 && wt == 0) op->type = (int)proto_varint(&p);
        else if (fn == 2 && wt == 0) op->data_off = proto_varint(&p);
        else if (fn == 3 && wt == 0) op->data_len = proto_varint(&p);
        else if (fn == 6 && wt == 2) {
            size_t el = (size_t)proto_varint(&p);
            if (op->ext_count == cap) {
                cap = cap ? cap * 2 : 4;
                op->extents = (PlExtent *)realloc(op->extents, cap * sizeof(PlExtent));
            }
            parse_extent(buf, p.pos, el, &op->extents[op->ext_count++]);
            p.pos += el;
        } else proto_skip(&p, wt);
    }
}

static void parse_part_info(const uint8_t *buf, size_t s, size_t len, uint64_t *size_out) {
    Proto p = { buf, s, s + len };
    while (p.pos < p.end) {
        uint64_t tag = proto_varint(&p);
        int fn = (int)(tag >> 3), wt = (int)(tag & 7);
        if (fn == 1 && wt == 0) *size_out = proto_varint(&p);
        else proto_skip(&p, wt);
    }
}

static void parse_part_update(const uint8_t *buf, size_t s, size_t len, PlPart *pt) {
    Proto p = { buf, s, s + len };
    memset(pt, 0, sizeof(*pt));
    size_t cap = 0;
    while (p.pos < p.end) {
        uint64_t tag = proto_varint(&p);
        int fn = (int)(tag >> 3), wt = (int)(tag & 7);
        if (fn == 1 && wt == 2) {
            size_t sl = (size_t)proto_varint(&p);
            size_t cn = sl < sizeof(pt->name) - 1 ? sl : sizeof(pt->name) - 1;
            memcpy(pt->name, buf + p.pos, cn);
            pt->name[cn] = '\0';
            p.pos += sl;
        } else if (fn == 7 && wt == 2) {
            size_t il = (size_t)proto_varint(&p);
            parse_part_info(buf, p.pos, il, &pt->size);
            p.pos += il;
        } else if (fn == 8 && wt == 2) {
            size_t ol = (size_t)proto_varint(&p);
            if (pt->op_count == cap) {
                cap = cap ? cap * 2 : 16;
                pt->ops = (PlOp *)realloc(pt->ops, cap * sizeof(PlOp));
            }
            parse_op(buf, p.pos, ol, &pt->ops[pt->op_count++]);
            p.pos += ol;
        } else proto_skip(&p, wt);
    }
}

typedef struct { char names[32][64]; size_t count; } DynSet;

static void dyn_add(DynSet *d, const uint8_t *buf, size_t len) {
    if (d->count >= 32) return;
    size_t cn = len < 63 ? len : 63;
    char tmp[64];
    memcpy(tmp, buf, cn); tmp[cn] = '\0';
    for (size_t i = 0; i < d->count; i++) if (!strcmp(d->names[i], tmp)) return;
    strcpy(d->names[d->count++], tmp);
}

static bool dyn_has(const DynSet *d, const char *name) {
    for (size_t i = 0; i < d->count; i++) if (!strcmp(d->names[i], name)) return true;
    return false;
}

static void parse_dyn_group(const uint8_t *buf, size_t s, size_t len, DynSet *d) {
    Proto p = { buf, s, s + len };
    while (p.pos < p.end) {
        uint64_t tag = proto_varint(&p);
        int fn = (int)(tag >> 3), wt = (int)(tag & 7);
        if (fn == 3 && wt == 2) {
            size_t nl = (size_t)proto_varint(&p);
            dyn_add(d, buf + p.pos, nl);
            p.pos += nl;
        } else proto_skip(&p, wt);
    }
}

static void parse_dyn_meta(const uint8_t *buf, size_t s, size_t len, DynSet *d) {
    Proto p = { buf, s, s + len };
    while (p.pos < p.end) {
        uint64_t tag = proto_varint(&p);
        int fn = (int)(tag >> 3), wt = (int)(tag & 7);
        if (fn == 1 && wt == 2) {
            size_t gl = (size_t)proto_varint(&p);
            parse_dyn_group(buf, p.pos, gl, d);
            p.pos += gl;
        } else proto_skip(&p, wt);
    }
}

static void free_manifest(PlManifest *m) {
    for (size_t i = 0; i < m->part_count; i++) {
        for (size_t j = 0; j < m->parts[i].op_count; j++) free(m->parts[i].ops[j].extents);
        free(m->parts[i].ops);
    }
    free(m->parts);
    memset(m, 0, sizeof(*m));
}

static bool parse_payload_manifest(int fd, uint64_t base_off, PlManifest *out) {
    memset(out, 0, sizeof(*out));
    out->block_size = 4096ULL;
    uint8_t hdr[24];
    if (pread_all(fd, hdr, sizeof(hdr), base_off) != sizeof(hdr)) return false;
    if (memcmp(hdr, "CrAU", 4) != 0) { log_msg("Invalid payload.bin magic"); return false; }
    uint64_t ver = u64be(hdr + 4);
    if (ver != 2ULL) { log_msg("Unsupported payload version %" PRIu64, ver); return false; }
    uint64_t mlen = u64be(hdr + 12);
    uint32_t msig = u32be(hdr + 20);
    if (mlen == 0 || mlen > 32ULL * 1024ULL * 1024ULL) { log_msg("Bad manifest len"); return false; }

    uint8_t *mbuf = (uint8_t *)malloc((size_t)mlen);
    if (!mbuf || pread_all(fd, mbuf, (size_t)mlen, base_off + 24ULL) != (ssize_t)mlen) {
        free(mbuf); return false;
    }
    out->data_start_off = 24ULL + mlen + msig;

    PlPart *all = NULL; size_t all_n = 0, all_cap = 0;
    DynSet dyn = {0};

    Proto p = { mbuf, 0, (size_t)mlen };
    while (p.pos < p.end) {
        uint64_t tag = proto_varint(&p);
        int fn = (int)(tag >> 3), wt = (int)(tag & 7);
        if (fn == 3 && wt == 0) out->block_size = proto_varint(&p);
        else if (fn == 13 && wt == 2) {
            size_t pl = (size_t)proto_varint(&p);
            if (all_n == all_cap) {
                all_cap = all_cap ? all_cap * 2 : 16;
                all = (PlPart *)realloc(all, all_cap * sizeof(PlPart));
            }
            parse_part_update(mbuf, p.pos, pl, &all[all_n++]);
            p.pos += pl;
        } else if (fn == 15 && wt == 2) {
            size_t dl = (size_t)proto_varint(&p);
            parse_dyn_meta(mbuf, p.pos, dl, &dyn);
            p.pos += dl;
        } else proto_skip(&p, wt);
    }
    free(mbuf);

    if (dyn.count == 0) {
        const char *fb[] = { "system", "vendor", "product", "system_ext", "odm", "system_dlkm", "vendor_dlkm", "odm_dlkm" };
        for (size_t i = 0; i < 8; i++) dyn_add(&dyn, (const uint8_t *)fb[i], strlen(fb[i]));
    }

    for (size_t i = 0; i < all_n; i++) {
        if (!dyn_has(&dyn, all[i].name) || all[i].size == 0) {
            for (size_t j = 0; j < all[i].op_count; j++) free(all[i].ops[j].extents);
            free(all[i].ops);
            continue;
        }
        bool ok = true;
        for (size_t j = 0; j < all[i].op_count; j++) {
            int t = all[i].ops[j].type;
            if (t != OP_REPLACE && t != OP_REPLACE_BZ && t != OP_REPLACE_XZ && t != OP_ZERO) {
                log_msg("Unsupported payload op %d in %s (incremental OTA not supported)", t, all[i].name);
                ok = false; break;
            }
        }
        if (!ok) {
            for (size_t k = i; k < all_n; k++) {
                for (size_t j = 0; j < all[k].op_count; j++) free(all[k].ops[j].extents);
                free(all[k].ops);
            }
            free(all); free_manifest(out); return false;
        }
        out->parts = (PlPart *)realloc(out->parts, (out->part_count + 1) * sizeof(PlPart));
        out->parts[out->part_count++] = all[i];
        out->total_dyn_bytes += all[i].size;
        if (all[i].size > out->max_part_bytes) out->max_part_bytes = all[i].size;
    }
    free(all);
    return out->part_count > 0;
}

static bool write_extents_data(int out_fd, const PlOp *op, uint64_t bsz, const uint8_t *data, size_t len) {
    size_t pos = 0;
    for (size_t i = 0; i < op->ext_count && pos < len; i++) {
        uint64_t off = op->extents[i].start * bsz;
        uint64_t max_b = op->extents[i].count * bsz;
        size_t chunk = (len - pos < max_b) ? (len - pos) : (size_t)max_b;
        if (pwrite_all(out_fd, data + pos, chunk, off) != (ssize_t)chunk) return false;
        pos += chunk;
    }
    return true;
}

static bool extract_payload_part(int pl_fd, uint64_t base_off, const PlManifest *m, const PlPart *pt, const char *out_path) {
    unlink(out_path);
    int out_fd = open(out_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0) return false;
    if (ftruncate64(out_fd, (off64_t)pt->size) != 0) { close(out_fd); unlink(out_path); return false; }

    uint64_t last_rep = 0;
    for (size_t i = 0; i < pt->op_count; i++) {
        const PlOp *op = &pt->ops[i];
        if (op->type == OP_ZERO) continue; // ftruncate already leaves sparse zeros

        uint64_t total_out = 0;
        for (size_t j = 0; j < op->ext_count; j++) total_out += op->extents[j].count * m->block_size;
        if (op->data_len == 0) continue;

        uint8_t *cbuf = (uint8_t *)malloc((size_t)op->data_len);
        if (!cbuf || pread_all(pl_fd, cbuf, (size_t)op->data_len, base_off + m->data_start_off + op->data_off) != (ssize_t)op->data_len) {
            free(cbuf); close(out_fd); unlink(out_path); return false;
        }

        bool ok = false;
        if (op->type == OP_REPLACE) {
            ok = write_extents_data(out_fd, op, m->block_size, cbuf, (size_t)op->data_len);
        } else if (op->type == OP_REPLACE_XZ) {
            if (!ensure_lzma()) {
                log_msg("liblzma.so unavailable for REPLACE_XZ");
                free(cbuf); close(out_fd); unlink(out_path); return false;
            }
            uint8_t *dbuf = (uint8_t *)malloc((size_t)total_out);
            if (dbuf) {
                uint64_t memlim = UINT64_MAX;
                size_t ip = 0, op_pos = 0;
                int lrc = g_lzma_decode(&memlim, 0, NULL, cbuf, &ip, (size_t)op->data_len, dbuf, &op_pos, (size_t)total_out);
                if (lrc == 0) ok = write_extents_data(out_fd, op, m->block_size, dbuf, op_pos);
                free(dbuf);
            }
        } else if (op->type == OP_REPLACE_BZ) {
            // Use /system/bin/bzip2 -dc via temp file to avoid extra library bloat
            const char *tbz = TMP_DIR "/.blood_op.bz2";
            int bf = open(tbz, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (bf >= 0 && write(bf, cbuf, (size_t)op->data_len) == (ssize_t)op->data_len) {
                close(bf);
                char cmd[256];
                snprintf(cmd, sizeof(cmd), "/system/bin/bzip2 -dc '%s'", tbz);
                FILE *pf = popen(cmd, "r");
                uint8_t *dbuf = (uint8_t *)malloc((size_t)total_out);
                if (pf && dbuf) {
                    size_t got = 0, r;
                    while (got < total_out && (r = fread(dbuf + got, 1, (size_t)total_out - got, pf)) > 0) got += r;
                    ok = (pclose(pf) == 0) && write_extents_data(out_fd, op, m->block_size, dbuf, got);
                } else {
                    if (pf) pclose(pf);
                }
                free(dbuf);
            } else if (bf >= 0) close(bf);
            unlink(tbz);
        }
        free(cbuf);
        if (!ok) { log_msg("Failed decoding op %zu in %s", i, pt->name); close(out_fd); unlink(out_path); return false; }

        uint64_t t = now_ms();
        if (t - last_rep >= 200 || i + 1 == pt->op_count) {
            last_rep = t;
            char msg[128];
            snprintf(msg, sizeof(msg), "Decoding %s (%zu/%zu)...", pt->name, i + 1, pt->op_count);
            report_prog(10 + (int)((i + 1) * 40 / (pt->op_count ? pt->op_count : 1)), msg, 0, 0);
        }
    }
    fsync(out_fd);
    close(out_fd);
    return true;
}

// ---------------------------------------------------------------------------
// Backing file helpers + extent-preserving sparse copy + rollback
// ---------------------------------------------------------------------------

static bool find_userdata_file(char *out, size_t cap) {
    char ptr_path[PATH_MAX];
    snprintf(ptr_path, sizeof(ptr_path), "%s/userdata_gsi.img", DSU_DATA_DIR);
    struct stat st;
    if (stat(ptr_path, &st) == 0 && st.st_size > 0 && st.st_size < 4096) {
        char *txt = read_small_file(ptr_path);
        if (txt) {
            char *nl = strpbrk(txt, "\r\n");
            if (nl) *nl = '\0';
            if (txt[0] != '\0') {
                snprintf(out, cap, "%s/%s", DSU_DATA_DIR, txt);
                free(txt);
                if (stat(out, &st) == 0) return true;
            } else free(txt);
        }
    }
    snprintf(out, cap, "%s/userdata_gsi.img.0000", DSU_DATA_DIR);
    return stat(out, &st) == 0;
}

static uint64_t file_size_or_zero(const char *path) {
    struct stat st;
    return (stat(path, &st) == 0) ? (uint64_t)st.st_size : 0ULL;
}

static uint64_t find_os_backing_size(void) {
    DIR *d = opendir(DSU_DATA_DIR);
    if (!d) return 0ULL;
    uint64_t total = 0ULL;
    struct dirent *de;
    char full[PATH_MAX];
    while ((de = readdir(d)) != NULL) {
        if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
        if (!strncmp(de->d_name, "userdata_gsi", 12)) continue;
        snprintf(full, sizeof(full), "%s/%s", DSU_DATA_DIR, de->d_name);
        total += file_size_or_zero(full);
    }
    closedir(d);
    return total;
}

static bool buf_all_zero(const uint8_t *buf, size_t len) {
    size_t i = 0;
    while (i + 8 <= len) {
        uint64_t v;
        memcpy(&v, buf + i, 8);
        if (v != 0ULL) return false;
        i += 8;
    }
    while (i < len) { if (buf[i] != 0) return false; i++; }
    return true;
}

static bool sparse_copy_inplace(const char *src, const char *dst, uint64_t total_size) {
    int in_fd = open(src, O_RDONLY);
    int out_fd = open(dst, O_WRONLY);
    if (in_fd < 0 || out_fd < 0) { if (in_fd >= 0) close(in_fd); if (out_fd >= 0) close(out_fd); return false; }

    uint8_t *buf = (uint8_t *)malloc(CHUNK_SIZE);
    if (!buf) { close(in_fd); close(out_fd); return false; }

    uint64_t off = 0, written = 0, last_rep = 0;
    while (off < total_size) {
        // Use SEEK_DATA when supported to skip sparse holes at kernel speed!
        off64_t data_off = lseek64(in_fd, (off64_t)off, SEEK_DATA);
        if (data_off < 0) {
            if (errno == ENXIO) break; // rest of file is a hole
            data_off = (off64_t)off;
        }
        off = (uint64_t)data_off;
        if (off >= total_size) break;

        size_t want = (total_size - off < CHUNK_SIZE) ? (size_t)(total_size - off) : CHUNK_SIZE;
        ssize_t n = pread_all(in_fd, buf, want, off);
        if (n <= 0) break;
        if (!buf_all_zero(buf, (size_t)n)) {
            if (pwrite_all(out_fd, buf, (size_t)n, off) != n) { free(buf); close(in_fd); close(out_fd); return false; }
            written += (uint64_t)n;
        }
        off += (uint64_t)n;
        uint64_t t = now_ms();
        if (t - last_rep >= 200 || off >= total_size) {
            last_rep = t;
            report_prog(88 + (int)(off * 10 / (total_size ? total_size : 1)), "Restoring userdata (sparse)...", 0, 0);
        }
    }
    fsync(out_fd);
    free(buf);
    close(in_fd);
    close(out_fd);
    char s[32];
    fmt_gib(written, s, sizeof(s));
    log_msg("Restored %s non-zero userdata blocks", s);
    return true;
}

// ---------------------------------------------------------------------------
// Ashmem streaming sink
// ---------------------------------------------------------------------------

typedef struct {
    DsuBinder *b;
    uint8_t *shm_ptr;
    size_t shm_cap;
    size_t pending;
    uint64_t part_done;
    uint64_t global_done;
    uint64_t global_total;
    uint64_t last_rep;
    const char *part_name;
    int pct_base, pct_span;
} FlashSink;

static bool flush_ashmem(FlashSink *s) {
    if (s->pending == 0) return true;
    bool ok = false;
    if (!tx_submit_ashmem(s->b, (int64_t)s->pending, &ok) || !ok) {
        log_msg("submitFromAshmem(%zu) failed on %s", s->pending, s->part_name);
        return false;
    }
    s->part_done += s->pending;
    s->global_done += s->pending;
    s->pending = 0;

    uint64_t t = now_ms();
    if (t - s->last_rep >= 180 || s->global_done >= s->global_total) {
        s->last_rep = t;
        int pct = s->pct_base + (int)((s->global_done * (uint64_t)s->pct_span) / (s->global_total ? s->global_total : 1));
        char msg[128];
        snprintf(msg, sizeof(msg), "Flashing %s...", s->part_name);
        report_prog(pct, msg, 0, 0);
    }
    return true;
}

static bool sink_write(void *ctx, const uint8_t *data, size_t len) {
    FlashSink *s = (FlashSink *)ctx;
    size_t pos = 0;
    while (pos < len) {
        size_t space = s->shm_cap - s->pending;
        size_t take = (len - pos < space) ? (len - pos) : space;
        memcpy(s->shm_ptr + s->pending, data + pos, take);
        s->pending += take;
        pos += take;
        if (s->pending == s->shm_cap) {
            if (!flush_ashmem(s)) return false;
        }
    }
    return true;
}

static bool stream_raw_file(const char *path, ChunkSink sink, void *ctx) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    uint8_t *buf = (uint8_t *)malloc(CHUNK_SIZE);
    if (!buf) { close(fd); return false; }
    bool ok = true;
    for (;;) {
        ssize_t n = read(fd, buf, CHUNK_SIZE);
        if (n < 0) { if (errno == EINTR) continue; ok = false; break; }
        if (n == 0) break;
        if (!sink(ctx, buf, (size_t)n)) { ok = false; break; }
    }
    free(buf);
    close(fd);
    return ok;
}

// ---------------------------------------------------------------------------
// Commands: status, inspect, install
// ---------------------------------------------------------------------------

static int cmd_status(void) {
    DsuBinder b;
    bool binder_ok = binder_init(&b);
    bool installed = false, enabled = false, in_use = false;
    int64_t scratch = 0;
    char *slot = NULL;
    if (binder_ok) {
        (void)tx_noarg_bool(&b, TX_IS_INSTALLED, &installed);
        (void)tx_noarg_bool(&b, TX_IS_ENABLED, &enabled);
        (void)tx_noarg_bool(&b, TX_IS_IN_USE, &in_use);
        (void)tx_suggest_scratch(&b, &scratch);
        slot = tx_active_slot(&b);
        binder_close(&b);
    }
    struct stat st;
    bool has_meta_enc = (stat(META_ENC_DIR, &st) == 0 && S_ISDIR(st.st_mode));
    char ud_path[PATH_MAX];
    uint64_t ud_bytes = find_userdata_file(ud_path, sizeof(ud_path)) ? file_size_or_zero(ud_path) : 0ULL;
    char *os_raw = read_small_file(DSU_ONESHOT_FILE);
    bool one_shot = !(os_raw && os_raw[0] == '0');
    free(os_raw);

    struct statvfs sv;
    uint64_t free_b = 0, total_b = 0;
    if (statvfs("/data", &sv) == 0) {
        free_b = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
        total_b = (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
    }

    printf("installed=%s\n", installed ? "true" : "false");
    printf("enabled=%s\n", enabled ? "true" : "false");
    printf("in_use=%s\n", in_use ? "true" : "false");
    printf("one_shot=%s\n", one_shot ? "true" : "false");
    printf("sticky=%s\n", (enabled && !one_shot) ? "true" : "false");
    printf("active_slot=%s\n", slot ? slot : "");
    printf("scratch_size=%" PRId64 "\n", scratch);
    printf("userdata_bytes=%" PRIu64 "\n", ud_bytes);
    printf("data_free_bytes=%" PRIu64 "\n", free_b);
    printf("data_total_bytes=%" PRIu64 "\n", total_b);
    printf("has_meta_enc=%s\n", has_meta_enc ? "true" : "false");
    free(slot);
    return 0;
}

static int cmd_inspect(const char *path) {
    struct stat st;
    if (stat(path, &st) != 0) { fprintf(stderr, "File not found: %s\n", path); return 1; }
    uint64_t fsz = (uint64_t)st.st_size;
    if (ends_with_ci(path, ".gz")) {
        if (!check_gzip_magic(path)) { fprintf(stderr, "Invalid gzip header\n"); return 1; }
        printf("format=gz\nfile_size=%" PRIu64 "\npartitions=system\n", fsz);
        return 0;
    }
    if (ends_with_ci(path, ".img")) {
        printf("format=img\nfile_size=%" PRIu64 "\nos_bytes=%" PRIu64 "\npartitions=system\n", fsz, fsz);
        return 0;
    }
    if (ends_with_ci(path, ".zip")) {
        ZipArc z;
        if (!zip_open_arc(path, &z)) { fprintf(stderr, "Invalid ZIP/ZIP64 archive\n"); return 1; }
        ZipEnt *pl = zip_find(&z, "payload.bin");
        if (pl) {
            printf("format=ota_payload\nfile_size=%" PRIu64 "\n", fsz);
            if (pl->method == 0 && zip_resolve_data_off(&z, pl)) {
                PlManifest m;
                if (parse_payload_manifest(z.fd, pl->data_off, &m)) {
                    printf("os_bytes=%" PRIu64 "\nmax_part_bytes=%" PRIu64 "\npartitions=", m.total_dyn_bytes, m.max_part_bytes);
                    for (size_t i = 0; i < m.part_count; i++) {
                        if (i > 0) putchar(',');
                        fputs(m.parts[i].name, stdout);
                    }
                    putchar('\n');
                    free_manifest(&m);
                } else {
                    zip_close_arc(&z); return 1;
                }
            } else {
                printf("partitions=(compressed payload.bin)\n");
            }
            zip_close_arc(&z);
            return 0;
        }
        uint64_t total = 0;
        bool first = true;
        printf("format=dsu_zip\nfile_size=%" PRIu64 "\npartitions=", fsz);
        for (size_t i = 0; i < z.count; i++) {
            const char *n = z.entries[i].name;
            const char *base = strrchr(n, '/');
            base = base ? base + 1 : n;
            if (!ends_with_ci(base, ".img")) continue;
            size_t bl = strlen(base) - 4;
            if (bl == 8 && strncasecmp(base, "userdata", 8) == 0) continue;
            if (!first) putchar(',');
            first = false;
            fwrite(base, 1, bl, stdout);
            total += z.entries[i].uncomp_size;
        }
        printf("\nos_bytes=%" PRIu64 "\n", total);
        zip_close_arc(&z);
        return 0;
    }
    fprintf(stderr, "Unsupported file type\n");
    return 1;
}

typedef struct {
    char name[128];
    uint64_t size;
    ZipEnt *zip_ent;
    const char *raw_path;
    const PlPart *pl_part;
} PartTask;

static bool file_sink(void *ctx, const uint8_t *data, size_t len) {
    FILE *fp = (FILE *)ctx;
    return fwrite(data, 1, len, fp) == len;
}

static int cmd_install(const char *path, uint64_t req_ud, bool keep_ud, bool sticky) {
    g_progress_to_file = true;
    g_log_fp = fopen(LOG_FILE, "w");
    report_prog(3, "Initializing native flasher...", 0, 0);
    log_msg("Source: %s", path);

    bool is_zip = ends_with_ci(path, ".zip");
    bool is_gz = ends_with_ci(path, ".gz");
    bool is_img = ends_with_ci(path, ".img");
    if (!is_zip && !is_gz && !is_img) {
        report_prog(0, "Unsupported file type", 1, 1);
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }

    DsuBinder b;
    if (!binder_init(&b)) {
        report_prog(0, "Cannot connect to dynamic_system", 1, 1);
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }

    bool was_installed = false, was_enabled = false, in_use = false;
    (void)tx_noarg_bool(&b, TX_IS_INSTALLED, &was_installed);
    (void)tx_noarg_bool(&b, TX_IS_ENABLED, &was_enabled);
    (void)tx_noarg_bool(&b, TX_IS_IN_USE, &in_use);
    if (in_use) {
        report_prog(0, "Cannot install while booted in DSU", 1, 1);
        binder_close(&b);
        if (g_log_fp) fclose(g_log_fp);
        return 1;
    }

    char *old_os_raw = read_small_file(DSU_ONESHOT_FILE);
    bool old_one_shot = !(old_os_raw && old_os_raw[0] == '0');
    free(old_os_raw);

    ZipArc z = { .fd = -1 };
    PlManifest manifest; memset(&manifest, 0, sizeof(manifest));
    PartTask *tasks = NULL; size_t task_n = 0;
    char tmp_payload[PATH_MAX] = {0};
    char tmp_part[PATH_MAX] = {0};
    char bak_ud[PATH_MAX] = {0};
    char bak_enc[PATH_MAX] = {0};
    char orig_ud_path[PATH_MAX] = {0};
    bool install_started = false;
    bool committed = false;
    int shm_fd = -1;
    uint8_t *shm_ptr = MAP_FAILED;
    int pl_fd = -1;
    uint64_t pl_base_off = 0;
    uint64_t total_os = 0, extra_tmp = 0;
    int exit_rc = 1;

    if (is_zip) {
        if (!zip_open_arc(path, &z)) {
            report_prog(0, "Invalid ZIP/ZIP64 archive", 1, 1);
            goto cleanup;
        }
        ZipEnt *pl = zip_find(&z, "payload.bin");
        if (pl) {
            log_msg("Detected Android A/B OTA package (payload.bin)");
            if (pl->method == 0 && zip_resolve_data_off(&z, pl)) {
                pl_fd = z.fd;
                pl_base_off = pl->data_off;
                log_msg("Reading payload.bin directly inside zip (zero extra extraction)");
            } else {
                report_prog(6, "Extracting compressed payload.bin...", 0, 0);
                snprintf(tmp_payload, sizeof(tmp_payload), "%s/.blood_tmp_payload.bin", TMP_DIR);
                FILE *pf = fopen(tmp_payload, "wb");
                if (!pf || !zip_stream_entry(&z, pl, file_sink, pf)) {
                    if (pf) fclose(pf);
                    report_prog(0, "Failed extracting payload.bin", 1, 1);
                    goto cleanup;
                }
                fclose(pf);
                pl_fd = open(tmp_payload, O_RDONLY);
                pl_base_off = 0;
            }
            if (!parse_payload_manifest(pl_fd, pl_base_off, &manifest)) {
                report_prog(0, "Invalid OTA payload.bin manifest", 1, 1);
                goto cleanup;
            }
            total_os = manifest.total_dyn_bytes;
            extra_tmp = manifest.max_part_bytes;
            tasks = (PartTask *)calloc(manifest.part_count, sizeof(PartTask));
            for (size_t i = 0; i < manifest.part_count; i++) {
                strcpy(tasks[task_n].name, manifest.parts[i].name);
                tasks[task_n].size = manifest.parts[i].size;
                tasks[task_n].pl_part = &manifest.parts[i];
                task_n++;
            }
            log_msg("Found %zu dynamic OS partitions in payload.bin", task_n);
        } else {
            log_msg("Detected multi-partition DSU .zip (%zu entries)", z.count);
            tasks = (PartTask *)calloc(z.count, sizeof(PartTask));
            for (size_t i = 0; i < z.count; i++) {
                const char *n = z.entries[i].name;
                const char *base = strrchr(n, '/');
                base = base ? base + 1 : n;
                if (!ends_with_ci(base, ".img")) continue;
                size_t bl = strlen(base) - 4;
                if (bl == 8 && strncasecmp(base, "userdata", 8) == 0) continue;
                if (bl == 0 || bl >= 127 || z.entries[i].uncomp_size == 0) continue;
                memcpy(tasks[task_n].name, base, bl);
                tasks[task_n].name[bl] = '\0';
                tasks[task_n].size = z.entries[i].uncomp_size;
                tasks[task_n].zip_ent = &z.entries[i];
                total_os += z.entries[i].uncomp_size;
                task_n++;
            }
        }
    } else if (is_gz) {
        if (!check_gzip_magic(path)) {
            report_prog(0, "Not a valid gzip file", 1, 1);
            goto cleanup;
        }
        report_prog(6, "Scanning .gz uncompressed size (streaming, 0B temp)...", 0, 0);
        log_msg("Counting uncompressed .gz size in RAM (handles >=4GB safely)...");
        uint64_t exact_sz = 0;
        if (!gzip_stream(path, NULL, NULL, &exact_sz) || exact_sz == 0) {
            report_prog(0, "Failed reading gzip stream", 1, 1);
            goto cleanup;
        }
        tasks = (PartTask *)calloc(1, sizeof(PartTask));
        strcpy(tasks[0].name, "system");
        tasks[0].size = exact_sz;
        tasks[0].raw_path = path;
        task_n = 1;
        total_os = exact_sz;
        char szs[32]; fmt_gib(exact_sz, szs, sizeof(szs));
        log_msg("Exact .gz image size: %s (streaming straight to ashmem)", szs);
    } else {
        uint64_t sz = file_size_or_zero(path);
        if (sz == 0) { report_prog(0, "Image file is empty or missing", 1, 1); goto cleanup; }
        tasks = (PartTask *)calloc(1, sizeof(PartTask));
        strcpy(tasks[0].name, "system");
        tasks[0].size = sz;
        tasks[0].raw_path = path;
        task_n = 1;
        total_os = sz;
    }

    if (task_n == 0) {
        report_prog(0, "No flashable OS partitions found", 1, 1);
        goto cleanup;
    }

    uint64_t existing_ud = find_userdata_file(orig_ud_path, sizeof(orig_ud_path)) ? file_size_or_zero(orig_ud_path) : 0ULL;
    bool actually_keep = keep_ud && was_installed && existing_ud > 0ULL;
    uint64_t target_ud = actually_keep ? existing_ud : req_ud;
    if (target_ud < (1024ULL * 1024ULL * 1024ULL)) target_ud = 8ULL * 1024ULL * 1024ULL * 1024ULL;

    struct statvfs sv;
    uint64_t avail = (statvfs("/data", &sv) == 0) ? (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize : 0ULL;
    uint64_t reclaimable = was_installed ? find_os_backing_size() : 0ULL;
    uint64_t old_all = was_installed ? (reclaimable + existing_ud) : 0ULL;
    uint64_t need = total_os + target_ud + extra_tmp + (512ULL * 1024ULL * 1024ULL);
    uint64_t eff_avail = avail + (actually_keep ? reclaimable : old_all);
    if (eff_avail < need) {
        char a_s[32], n_s[32], emsg[160];
        fmt_gib(avail, a_s, sizeof(a_s));
        fmt_gib(need, n_s, sizeof(n_s));
        snprintf(emsg, sizeof(emsg), "Not enough space (avail %s, need ~%s)", a_s, n_s);
        report_prog(0, emsg, 1, 1);
        goto cleanup;
    }

    if (actually_keep) {
        report_prog(10, "Backing up userdata (rollback-safe)...", 0, 0);
        delete_tree(KEEP_DATA_BAK);
        delete_tree(KEEP_META_ENC_BAK);
        if (rename(orig_ud_path, KEEP_DATA_BAK) != 0) {
            report_prog(0, "Failed moving userdata aside", 1, 1);
            goto cleanup;
        }
        strcpy(bak_ud, KEEP_DATA_BAK);

        struct stat enc_st;
        if (stat(META_ENC_DIR, &enc_st) == 0 && S_ISDIR(enc_st.st_mode)) {
            if (rename(META_ENC_DIR, KEEP_META_ENC_BAK) != 0) {
                rename(KEEP_DATA_BAK, orig_ud_path);
                bak_ud[0] = '\0';
                report_prog(0, "Failed moving metadata encryption dir", 1, 1);
                goto cleanup;
            }
            strcpy(bak_enc, KEEP_META_ENC_BAK);
        }
        log_msg("Backed up userdata + metadata encryption (rollback armed)");
    }

    if (was_installed) {
        report_prog(12, "Removing previous DSU slot...", 0, 0);
        bool rm_ok = false;
        if (!tx_noarg_bool(&b, TX_REMOVE, &rm_ok) || !rm_ok) run_sh("gsi_tool wipe >/dev/null 2>&1");
        usleep(400000);
    }

    bool st_ok = false;
    if (!tx_start_install(&b, DSU_SLOT, &st_ok) || !st_ok) {
        report_prog(0, "startInstallation(dsu) failed", 1, 1);
        goto cleanup;
    }
    install_started = true;

    shm_fd = ASharedMemory_create("blood_dsu_buf", CHUNK_SIZE);
    if (shm_fd < 0) { report_prog(0, "ASharedMemory_create failed", 1, 1); goto cleanup; }
    shm_ptr = (uint8_t *)mmap(NULL, CHUNK_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0);
    if (shm_ptr == MAP_FAILED) { report_prog(0, "mmap ashmem failed", 1, 1); goto cleanup; }

    FlashSink fsink = {
        .b = &b, .shm_ptr = shm_ptr, .shm_cap = CHUNK_SIZE,
        .pending = 0, .part_done = 0, .global_done = 0, .global_total = total_os,
        .last_rep = 0, .part_name = "system",
        .pct_base = 15, .pct_span = actually_keep ? 70 : 80
    };

    for (size_t i = 0; i < task_n; i++) {
        PartTask *tk = &tasks[i];
        fsink.part_name = tk->name;
        fsink.part_done = 0;
        fsink.pending = 0;
        char szs[32]; fmt_gib(tk->size, szs, sizeof(szs));
        log_msg("Partition %zu/%zu: %s (%s)", i + 1, task_n, tk->name, szs);

        const char *stream_file = NULL;
        if (tk->pl_part) {
            snprintf(tmp_part, sizeof(tmp_part), "%s/.blood_part_%s.img", TMP_DIR, tk->name);
            if (!extract_payload_part(pl_fd, pl_base_off, &manifest, tk->pl_part, tmp_part)) {
                report_prog(0, "Failed decoding OTA partition", 1, 1);
                goto cleanup;
            }
            stream_file = tmp_part;
        }

        int32_t rc = -1;
        if (!tx_create_part(&b, tk->name, (int64_t)tk->size, true, &rc) || rc != 0) {
            log_msg("createPartition(%s) failed: rc=%d", tk->name, rc);
            report_prog(0, "createPartition failed", 1, 1);
            goto cleanup;
        }
        bool ash_ok = false;
        if (!tx_set_ashmem(&b, shm_fd, CHUNK_SIZE, &ash_ok) || !ash_ok) {
            report_prog(0, "setAshmem failed", 1, 1);
            goto cleanup;
        }

        bool ok = false;
        if (stream_file) ok = stream_raw_file(stream_file, sink_write, &fsink);
        else if (tk->zip_ent) ok = zip_stream_entry(&z, tk->zip_ent, sink_write, &fsink);
        else if (is_gz) {
            uint64_t cnt = 0;
            ok = gzip_stream(tk->raw_path, sink_write, &fsink, &cnt);
        } else ok = stream_raw_file(tk->raw_path, sink_write, &fsink);

        if (ok) ok = flush_ashmem(&fsink);
        if (tmp_part[0]) { unlink(tmp_part); tmp_part[0] = '\0'; }
        if (!ok) {
            report_prog(0, "Streaming partition failed", 1, 1);
            goto cleanup;
        }
        bool cp_ok = false;
        if (!tx_noarg_bool(&b, TX_CLOSE_PARTITION, &cp_ok) || !cp_ok) {
            report_prog(0, "closePartition failed", 1, 1);
            goto cleanup;
        }
    }

    report_prog(86, "Allocating userdata...", 0, 0);
    int32_t ud_rc = -1;
    if (!tx_create_part(&b, "userdata", (int64_t)target_ud, false, &ud_rc) || ud_rc != 0) {
        report_prog(0, "createPartition(userdata) failed", 1, 1);
        goto cleanup;
    }
    bool cp_ud = false;
    if (!tx_noarg_bool(&b, TX_CLOSE_PARTITION, &cp_ud) || !cp_ud) {
        report_prog(0, "closePartition(userdata) failed", 1, 1);
        goto cleanup;
    }
    bool fin_ok = false;
    if (!tx_noarg_bool(&b, TX_FINISH_INSTALLATION, &fin_ok) || !fin_ok) {
        report_prog(0, "finishInstallation failed", 1, 1);
        goto cleanup;
    }
    install_started = false;

    if (actually_keep && bak_ud[0]) {
        char new_ud[PATH_MAX];
        if (!find_userdata_file(new_ud, sizeof(new_ud))) {
            report_prog(0, "New userdata_gsi missing after install", 1, 1);
            goto cleanup;
        }
        if (!sparse_copy_inplace(bak_ud, new_ud, existing_ud)) {
            report_prog(0, "Sparse userdata restore failed", 1, 1);
            goto cleanup;
        }
        unlink(bak_ud);
        bak_ud[0] = '\0';

        if (bak_enc[0]) {
            delete_tree(META_ENC_DIR);
            mkdir(META_ENC_PARENT, 0700);
            if (rename(bak_enc, META_ENC_DIR) != 0) {
                report_prog(0, "Failed restoring metadata encryption", 1, 1);
                goto cleanup;
            }
            bak_enc[0] = '\0';
            run_sh("restorecon -RF " META_ENC_DIR " 2>/dev/null || true");
        }
    }

    bool en_ok = false;
    if (!tx_set_enable(&b, true, !sticky, &en_ok) || !en_ok) {
        report_prog(0, "setEnable failed", 1, 1);
        goto cleanup;
    }
    write_small_file(DSU_ONESHOT_FILE, sticky ? "0" : "1");
    committed = true;
    exit_rc = 0;
    log_msg("INSTALL COMPLETE (sticky=%d kept_userdata=%d)", sticky ? 1 : 0, actually_keep ? 1 : 0);
    report_prog(100, "Installation complete! Ready to reboot.", 1, 0);

cleanup:
    if (shm_ptr != MAP_FAILED) munmap(shm_ptr, CHUNK_SIZE);
    if (shm_fd >= 0) close(shm_fd);
    if (tmp_part[0]) unlink(tmp_part);
    if (tmp_payload[0]) {
        if (pl_fd >= 0 && pl_fd != z.fd) close(pl_fd);
        unlink(tmp_payload);
    }
    free_manifest(&manifest);
    free(tasks);
    if (z.fd >= 0) zip_close_arc(&z);

    // Atomic rollback on ANY failure before commit!
    if (!committed) {
        if (install_started) {
            bool ab_ok = false;
            (void)tx_noarg_bool(&b, TX_ABORT, &ab_ok);
            log_msg("Rolled back: aborted partial DSU session");
        }
        if (bak_ud[0] && orig_ud_path[0]) {
            mkdir(DSU_DATA_DIR, 0700);
            if (rename(bak_ud, orig_ud_path) == 0) {
                log_msg("Rolled back: restored original userdata_gsi");
            }
        }
        if (bak_enc[0]) {
            mkdir(META_ENC_PARENT, 0700);
            if (rename(bak_enc, META_ENC_DIR) == 0) {
                run_sh("restorecon -RF " META_ENC_DIR " 2>/dev/null || true");
                log_msg("Rolled back: restored metadata encryption dir");
            }
        }
        if (was_installed && was_enabled) {
            bool re_ok = false;
            (void)tx_set_enable(&b, true, old_one_shot, &re_ok);
        }
    }

    binder_close(&b);
    if (g_lzma_lib) { dlclose(g_lzma_lib); g_lzma_lib = NULL; g_lzma_decode = NULL; }
    if (g_log_fp) { fclose(g_log_fp); g_log_fp = NULL; }
    return exit_rc;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <status|inspect|install> ...\n", argv[0]);
        return 1;
    }
    if (strcmp(argv[1], "status") == 0) return cmd_status();
    if (strcmp(argv[1], "inspect") == 0 && argc >= 3) return cmd_inspect(argv[2]);
    if (strcmp(argv[1], "install") == 0 && argc >= 6) {
        uint64_t ud = strtoull(argv[3], NULL, 10);
        bool keep = (argv[4][0] == '1');
        bool sticky = (argv[5][0] == '1');
        if (argc >= 7 && argv[6][0] != '\0') {
            snprintf(g_run_id, sizeof(g_run_id), "%s", argv[6]);
        }
        return cmd_install(argv[2], ud, keep, sticky);
    }
    fprintf(stderr, "Invalid arguments\n");
    return 1;
}
