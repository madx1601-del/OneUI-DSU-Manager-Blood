#include <android/configuration.h>
#include <android/native_activity.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#define DSU_LOG_TAG "BloodDsuSys"

// ---------------------------------------------------------------------------
// Host activity binding for system theme (Light/Dark), system bars & haptics
// ---------------------------------------------------------------------------

static pthread_mutex_t g_act_mu = PTHREAD_MUTEX_INITIALIZER;
static ANativeActivity *g_activity = NULL;
static _Atomic int g_is_dark_mode = 1;
static _Atomic uint32_t g_theme_gen = 1u;

// System ACTION_OPEN_DOCUMENT picker result buffer (populated from PickerActivity.java via JNI)
static pthread_mutex_t g_pick_mu = PTHREAD_MUTEX_INITIALIZER;
static char g_picked_path[2048];
static bool g_picked_ready = false;

static _Atomic uint64_t g_run_seq = 1uLL;

static void JNICALL jni_nativeOnFilePicked(JNIEnv *env, jclass cls, jstring jpath) {
    (void)cls;
    pthread_mutex_lock(&g_pick_mu);
    g_picked_path[0] = '\0';
    if (jpath != NULL) {
        const char *utf = (*env)->GetStringUTFChars(env, jpath, NULL);
        if (utf != NULL) {
            snprintf(g_picked_path, sizeof(g_picked_path), "%s", utf);
            (*env)->ReleaseStringUTFChars(env, jpath, utf);
        }
    }
    g_picked_ready = true;
    pthread_mutex_unlock(&g_pick_mu);
}

static const JNINativeMethod g_picker_methods[] = {
    { "nativeOnFilePicked", "(Ljava/lang/String;)V", (void *)jni_nativeOnFilePicked },
};

JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void)reserved;
    JNIEnv *env = NULL;
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK || env == NULL) {
        return JNI_VERSION_1_6;
    }
    jclass cls = (*env)->FindClass(env, "com/oneui/dsumanager/blood/PickerActivity");
    if (cls != NULL) {
        (void)(*env)->RegisterNatives(env, cls, g_picker_methods, 1);
        (*env)->DeleteLocalRef(env, cls);
    }
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return JNI_VERSION_1_6;
}

void blood_dsu_open_picker(void) {
    pthread_mutex_lock(&g_pick_mu);
    g_picked_ready = false;
    g_picked_path[0] = '\0';
    pthread_mutex_unlock(&g_pick_mu);

    pthread_mutex_lock(&g_act_mu);
    ANativeActivity *act = g_activity;
    if (act == NULL || act->clazz == NULL) {
        pthread_mutex_unlock(&g_act_mu);
        return;
    }
    bool attached = false;
    JNIEnv *env = NULL;
    if (act->env != NULL) env = act->env;
    else if (act->vm != NULL) {
        void *raw = NULL;
        jint rc = (*act->vm)->GetEnv(act->vm, &raw, JNI_VERSION_1_6);
        if (rc == JNI_OK) env = (JNIEnv *)raw;
        else if (rc == JNI_EDETACHED && (*act->vm)->AttachCurrentThread(act->vm, &env, NULL) == JNI_OK) {
            attached = true;
        }
    }
    if (env != NULL) {
        jclass cls = (*env)->GetObjectClass(env, act->clazz);
        if (cls != NULL) {
            jmethodID m = (*env)->GetStaticMethodID(env, cls, "openSystemPicker", "()V");
            if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            if (m != NULL) {
                (*env)->CallStaticVoidMethod(env, cls, m);
                if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
            }
            (*env)->DeleteLocalRef(env, cls);
        }
        if (attached && act->vm != NULL) {
            (*act->vm)->DetachCurrentThread(act->vm);
        }
    }
    pthread_mutex_unlock(&g_act_mu);
}

// Returns -1 if no result ready, 0 if cancelled, >0 byte length of picked path written to out
int64_t blood_dsu_poll_picked(uint8_t *out, size_t cap) {
    if (out == NULL || cap == 0) return -1;
    pthread_mutex_lock(&g_pick_mu);
    if (!g_picked_ready) {
        pthread_mutex_unlock(&g_pick_mu);
        return -1;
    }
    g_picked_ready = false;
    size_t len = strlen(g_picked_path);
    if (len + 1 > cap) len = cap - 1;
    if (len > 0) memcpy(out, g_picked_path, len);
    out[len] = '\0';
    g_picked_path[0] = '\0';
    pthread_mutex_unlock(&g_pick_mu);
    return (int64_t)len;
}

uint64_t blood_dsu_next_run_id(void) {
    uint64_t seq = atomic_fetch_add(&g_run_seq, 1uLL);
    uint64_t ms = (uint64_t)time(NULL) * 1000uLL;
    return ms + (seq % 1000uLL);
}

void blood_dsu_reset_progress(void) {
    (void)unlink("/data/local/tmp/.blood_dsu_prog");
    (void)unlink("/data/local/tmp/.blood_dsu_prog.tmp");
    (void)unlink("/data/local/tmp/.blood_dsu_log");
}

static int read_night_mode(AConfiguration *config) {
    if (config == NULL) return 1;
    int32_t night = AConfiguration_getUiModeNight(config);
    if (night == ACONFIGURATION_UI_MODE_NIGHT_NO) return 0;
    return 1;
}

void blood_dsu_bind_activity(ANativeActivity *activity, AConfiguration *config) {
    pthread_mutex_lock(&g_act_mu);
    g_activity = activity;
    pthread_mutex_unlock(&g_act_mu);
    int dark = read_night_mode(config);
    atomic_store(&g_is_dark_mode, dark);
    atomic_fetch_add(&g_theme_gen, 1u);
}

void blood_dsu_update_night_mode(AConfiguration *config) {
    int dark = read_night_mode(config);
    int prev = atomic_exchange(&g_is_dark_mode, dark);
    if (prev != dark) {
        atomic_fetch_add(&g_theme_gen, 1u);
    }
}

void blood_dsu_unbind_activity(ANativeActivity *activity) {
    pthread_mutex_lock(&g_act_mu);
    if (g_activity == activity) {
        g_activity = NULL;
    }
    pthread_mutex_unlock(&g_act_mu);
}

uint32_t blood_dsu_is_dark_mode(void) {
    return (uint32_t)atomic_load(&g_is_dark_mode);
}

static JNIEnv *dsu_get_env(ANativeActivity *act, bool *attached) {
    *attached = false;
    if (act == NULL || act->vm == NULL) return NULL;
    if (act->env != NULL) return act->env;
    void *raw = NULL;
    jint rc = (*act->vm)->GetEnv(act->vm, &raw, JNI_VERSION_1_6);
    if (rc == JNI_OK) return (JNIEnv *)raw;
    if (rc != JNI_EDETACHED) return NULL;
    JNIEnv *env = NULL;
    if ((*act->vm)->AttachCurrentThread(act->vm, &env, NULL) != JNI_OK || env == NULL) return NULL;
    *attached = true;
    return env;
}

static void dsu_clear_exc(JNIEnv *env) {
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionClear(env);
    }
}

// Match Oneuix Haptics.kt: try Samsung SEP semGetVibrationIndex first, then Android fallback.
// kind: 0 = Switch ON (27), 1 = Switch OFF (27), 2 = Tick (41), 3 = Click (1)
void blood_dsu_haptic(uint32_t kind) {
    pthread_mutex_lock(&g_act_mu);
    ANativeActivity *act = g_activity;
    if (act == NULL || act->clazz == NULL) {
        pthread_mutex_unlock(&g_act_mu);
        return;
    }
    bool attached = false;
    JNIEnv *env = dsu_get_env(act, &attached);
    if (env == NULL) {
        pthread_mutex_unlock(&g_act_mu);
        return;
    }

    jclass act_cls = (*env)->GetObjectClass(env, act->clazz);
    jmethodID get_win = (*env)->GetMethodID(env, act_cls, "getWindow", "()Landroid/view/Window;");
    jobject win = get_win ? (*env)->CallObjectMethod(env, act->clazz, get_win) : NULL;
    dsu_clear_exc(env);
    if (win != NULL) {
        jclass win_cls = (*env)->GetObjectClass(env, win);
        jmethodID get_decor = (*env)->GetMethodID(env, win_cls, "getDecorView", "()Landroid/view/View;");
        jobject decor = get_decor ? (*env)->CallObjectMethod(env, win, get_decor) : NULL;
        dsu_clear_exc(env);
        if (decor != NULL) {
            jclass view_cls = (*env)->GetObjectClass(env, decor);
            jmethodID has_focus = (*env)->GetMethodID(env, view_cls, "hasWindowFocus", "()Z");
            jboolean focused = has_focus ? (*env)->CallBooleanMethod(env, decor, has_focus) : JNI_TRUE;
            dsu_clear_exc(env);
            if (focused) {
                jint constant = -1;
                jint sam_idx = (kind <= 1u) ? 27 : (kind == 2u ? 41 : 1);
                jclass hfc_cls = (*env)->FindClass(env, "android/view/HapticFeedbackConstants");
                if (hfc_cls != NULL) {
                    jmethodID sem_fn = (*env)->GetStaticMethodID(env, hfc_cls, "hidden_semGetVibrationIndex", "(I)I");
                    dsu_clear_exc(env);
                    if (sem_fn == NULL) {
                        sem_fn = (*env)->GetStaticMethodID(env, hfc_cls, "semGetVibrationIndex", "(I)I");
                        dsu_clear_exc(env);
                    }
                    if (sem_fn != NULL) {
                        jint res = (*env)->CallStaticIntMethod(env, hfc_cls, sem_fn, sam_idx);
                        dsu_clear_exc(env);
                        if (res >= 0) constant = res;
                    }
                    (*env)->DeleteLocalRef(env, hfc_cls);
                }
                if (constant < 0) {
                    // Android standard fallback constants
                    if (kind == 0u) constant = 21;      // TOGGLE_ON (API 34+)
                    else if (kind == 1u) constant = 22; // TOGGLE_OFF (API 34+)
                    else if (kind == 2u) constant = 4;  // CLOCK_TICK
                    else constant = 1;                  // VIRTUAL_KEY
                }
                jmethodID perf = (*env)->GetMethodID(env, view_cls, "performHapticFeedback", "(I)Z");
                if (perf != NULL) {
                    (void)(*env)->CallBooleanMethod(env, decor, perf, constant);
                    dsu_clear_exc(env);
                }
            }
            (*env)->DeleteLocalRef(env, view_cls);
            (*env)->DeleteLocalRef(env, decor);
        }
        (*env)->DeleteLocalRef(env, win_cls);
        (*env)->DeleteLocalRef(env, win);
    }
    (*env)->DeleteLocalRef(env, act_cls);
    if (attached && act->vm != NULL) {
        (*act->vm)->DetachCurrentThread(act->vm);
    }
    pthread_mutex_unlock(&g_act_mu);
}

// Update Android status/navigation bar icon brightness to match Light vs Dark theme.
void blood_dsu_set_system_bars(uint32_t is_dark) {
    pthread_mutex_lock(&g_act_mu);
    ANativeActivity *act = g_activity;
    if (act == NULL || act->clazz == NULL) {
        pthread_mutex_unlock(&g_act_mu);
        return;
    }
    bool attached = false;
    JNIEnv *env = dsu_get_env(act, &attached);
    if (env == NULL) {
        pthread_mutex_unlock(&g_act_mu);
        return;
    }

    jclass act_cls = (*env)->GetObjectClass(env, act->clazz);
    jmethodID get_win = (*env)->GetMethodID(env, act_cls, "getWindow", "()Landroid/view/Window;");
    jobject win = get_win ? (*env)->CallObjectMethod(env, act->clazz, get_win) : NULL;
    dsu_clear_exc(env);
    if (win != NULL) {
        jclass win_cls = (*env)->GetObjectClass(env, win);
        jint bg_color = is_dark ? (jint)0xFF000000u : (jint)0xFFF1F1F3u;
        jmethodID set_sb = (*env)->GetMethodID(env, win_cls, "setStatusBarColor", "(I)V");
        jmethodID set_nb = (*env)->GetMethodID(env, win_cls, "setNavigationBarColor", "(I)V");
        if (set_sb != NULL) {
            (*env)->CallVoidMethod(env, win, set_sb, bg_color);
            dsu_clear_exc(env);
        }
        if (set_nb != NULL) {
            (*env)->CallVoidMethod(env, win, set_nb, bg_color);
            dsu_clear_exc(env);
        }

        // API 30+: WindowInsetsController.setSystemBarsAppearance
        jmethodID get_ic = (*env)->GetMethodID(env, win_cls, "getInsetsController", "()Landroid/view/WindowInsetsController;");
        dsu_clear_exc(env);
        bool did_ic = false;
        if (get_ic != NULL) {
            jobject ic = (*env)->CallObjectMethod(env, win, get_ic);
            dsu_clear_exc(env);
            if (ic != NULL) {
                jclass ic_cls = (*env)->GetObjectClass(env, ic);
                jmethodID set_app = (*env)->GetMethodID(env, ic_cls, "setSystemBarsAppearance", "(II)V");
                if (set_app != NULL) {
                    // APPEARANCE_LIGHT_STATUS_BARS = 8, APPEARANCE_LIGHT_NAVIGATION_BARS = 16
                    jint mask = 8 | 16;
                    jint val = is_dark ? 0 : mask;
                    (*env)->CallVoidMethod(env, ic, set_app, val, mask);
                    dsu_clear_exc(env);
                    did_ic = true;
                }
                (*env)->DeleteLocalRef(env, ic_cls);
                (*env)->DeleteLocalRef(env, ic);
            }
        }
        if (!did_ic) {
            jmethodID get_decor = (*env)->GetMethodID(env, win_cls, "getDecorView", "()Landroid/view/View;");
            jobject decor = get_decor ? (*env)->CallObjectMethod(env, win, get_decor) : NULL;
            dsu_clear_exc(env);
            if (decor != NULL) {
                jclass view_cls = (*env)->GetObjectClass(env, decor);
                jmethodID get_vis = (*env)->GetMethodID(env, view_cls, "getSystemUiVisibility", "()I");
                jmethodID set_vis = (*env)->GetMethodID(env, view_cls, "setSystemUiVisibility", "(I)V");
                if (get_vis != NULL && set_vis != NULL) {
                    jint vis = (*env)->CallIntMethod(env, decor, get_vis);
                    jint mask = 0x2000 | 0x0010; // LIGHT_STATUS_BAR | LIGHT_NAVIGATION_BAR
                    vis = is_dark ? (vis & ~mask) : (vis | mask);
                    (*env)->CallVoidMethod(env, decor, set_vis, vis);
                    dsu_clear_exc(env);
                }
                (*env)->DeleteLocalRef(env, view_cls);
                (*env)->DeleteLocalRef(env, decor);
            }
        }
        (*env)->DeleteLocalRef(env, win_cls);
        (*env)->DeleteLocalRef(env, win);
    }
    (*env)->DeleteLocalRef(env, act_cls);
    if (attached && act->vm != NULL) {
        (*act->vm)->DetachCurrentThread(act->vm);
    }
    pthread_mutex_unlock(&g_act_mu);
}

// ---------------------------------------------------------------------------
// Shell / filesystem helpers (sync fallback + detached spawn)
// ---------------------------------------------------------------------------

uint64_t blood_dsu_exec(const uint8_t *cmd, size_t cmd_len, uint8_t *out, size_t cap) {
    if (cmd == NULL || out == NULL || cap == 0) return 0;
    char *c = (char *)malloc(cmd_len + 1);
    if (c == NULL) return 0;
    memcpy(c, cmd, cmd_len);
    c[cmd_len] = '\0';

    FILE *fp = popen(c, "r");
    free(c);
    if (fp == NULL) return 0;

    size_t total = 0;
    while (total + 1 < cap) {
        size_t want = cap - 1 - total;
        size_t n = fread(out + total, 1, want, fp);
        if (n == 0) break;
        total += n;
    }
    out[total] = '\0';
    (void)pclose(fp);
    return (uint64_t)total;
}

// ---------------------------------------------------------------------------
// Non-blocking pthread async worker queue for su -c root operations
// (keeps UI & 4-dot spinner running smoothly at 120Hz during root calls!)
// ---------------------------------------------------------------------------

#define ASYNC_QUEUE_CAP 8
#define ASYNC_BUF_CAP 32768

typedef struct {
    uint32_t op;
    char *cmd;
} AsyncJob;

typedef struct {
    uint32_t op;
    uint32_t len;
    uint8_t data[ASYNC_BUF_CAP];
} AsyncResult;

static pthread_mutex_t g_q_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_q_cv = PTHREAD_COND_INITIALIZER;
static bool g_worker_started = false;
static bool g_worker_busy = false;
static AsyncJob g_jobs[ASYNC_QUEUE_CAP];
static int g_job_head = 0, g_job_tail = 0, g_job_count = 0;
static AsyncResult g_res[ASYNC_QUEUE_CAP];
static int g_res_head = 0, g_res_tail = 0, g_res_count = 0;

static void *dsu_worker_main(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_q_mu);
        while (g_job_count == 0) {
            g_worker_busy = false;
            pthread_cond_wait(&g_q_cv, &g_q_mu);
        }
        g_worker_busy = true;
        AsyncJob job = g_jobs[g_job_head];
        g_jobs[g_job_head].cmd = NULL;
        g_job_head = (g_job_head + 1) % ASYNC_QUEUE_CAP;
        g_job_count--;
        pthread_mutex_unlock(&g_q_mu);

        uint8_t local[ASYNC_BUF_CAP];
        size_t total = 0;
        if (job.cmd != NULL) {
            FILE *fp = popen(job.cmd, "r");
            free(job.cmd);
            if (fp != NULL) {
                while (total + 1 < ASYNC_BUF_CAP) {
                    size_t n = fread(local + total, 1, ASYNC_BUF_CAP - 1 - total, fp);
                    if (n == 0) break;
                    total += n;
                }
                (void)pclose(fp);
            }
        }
        local[total] = '\0';

        pthread_mutex_lock(&g_q_mu);
        if (g_res_count < ASYNC_QUEUE_CAP) {
            AsyncResult *r = &g_res[g_res_tail];
            r->op = job.op;
            r->len = (uint32_t)total;
            if (total > 0) memcpy(r->data, local, total);
            r->data[total] = '\0';
            g_res_tail = (g_res_tail + 1) % ASYNC_QUEUE_CAP;
            g_res_count++;
        }
        if (g_job_count == 0) g_worker_busy = false;
        pthread_mutex_unlock(&g_q_mu);
    }
    return NULL;
}

static void ensure_worker_locked(void) {
    if (g_worker_started) return;
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &attr, dsu_worker_main, NULL) == 0) {
        g_worker_started = true;
    }
    pthread_attr_destroy(&attr);
}

uint32_t blood_dsu_async_submit(uint32_t op, const uint8_t *cmd, size_t cmd_len) {
    if (cmd == NULL || cmd_len == 0) return 0u;
    char *copy = (char *)malloc(cmd_len + 1);
    if (copy == NULL) return 0u;
    memcpy(copy, cmd, cmd_len);
    copy[cmd_len] = '\0';

    pthread_mutex_lock(&g_q_mu);
    ensure_worker_locked();
    if (!g_worker_started || g_job_count >= ASYNC_QUEUE_CAP) {
        pthread_mutex_unlock(&g_q_mu);
        free(copy);
        return 0u;
    }
    g_jobs[g_job_tail].op = op;
    g_jobs[g_job_tail].cmd = copy;
    g_job_tail = (g_job_tail + 1) % ASYNC_QUEUE_CAP;
    g_job_count++;
    g_worker_busy = true;
    pthread_cond_signal(&g_q_cv);
    pthread_mutex_unlock(&g_q_mu);
    return 1u;
}

// Returns -1 when no completed result is waiting; otherwise byte count written to out.
int64_t blood_dsu_async_poll(uint32_t *op_out, size_t op_len, uint8_t *out, size_t cap) {
    if (op_out == NULL || op_len == 0 || out == NULL || cap == 0) return -1;
    pthread_mutex_lock(&g_q_mu);
    if (g_res_count == 0) {
        pthread_mutex_unlock(&g_q_mu);
        return -1;
    }
    AsyncResult *r = &g_res[g_res_head];
    op_out[0] = r->op;
    size_t n = r->len;
    if (n + 1 > cap) n = cap - 1;
    if (n > 0) memcpy(out, r->data, n);
    out[n] = '\0';
    g_res_head = (g_res_head + 1) % ASYNC_QUEUE_CAP;
    g_res_count--;
    pthread_mutex_unlock(&g_q_mu);
    return (int64_t)n;
}

uint32_t blood_dsu_async_busy(void) {
    pthread_mutex_lock(&g_q_mu);
    uint32_t busy = (g_worker_busy || g_job_count > 0 || g_res_count > 0) ? 1u : 0u;
    pthread_mutex_unlock(&g_q_mu);
    return busy;
}

uint32_t blood_dsu_spawn_bg(const uint8_t *cmd, size_t cmd_len) {
    if (cmd == NULL || cmd_len == 0) return 0;
    char *c = (char *)malloc(cmd_len + 1);
    if (c == NULL) return 0;
    memcpy(c, cmd, cmd_len);
    c[cmd_len] = '\0';

    pid_t pid = fork();
    if (pid < 0) {
        free(c);
        return 0;
    }
    if (pid == 0) {
        pid_t p2 = fork();
        if (p2 < 0) _exit(127);
        if (p2 == 0) {
            (void)setsid();
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > 2) close(devnull);
            }
            execl("/system/bin/sh", "sh", "-c", c, (char *)NULL);
            _exit(127);
        }
        _exit(0);
    }
    int status = 0;
    (void)waitpid(pid, &status, 0);
    free(c);
    return 1;
}

uint64_t blood_dsu_data_free(void) {
    struct statvfs sv;
    if (statvfs("/data", &sv) != 0) return 0;
    return (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
}

uint64_t blood_dsu_data_total(void) {
    struct statvfs sv;
    if (statvfs("/data", &sv) != 0) return 0;
    return (uint64_t)sv.f_blocks * (uint64_t)sv.f_frsize;
}

uint64_t blood_dsu_read_file(const uint8_t *path, size_t path_len, uint8_t *out, size_t cap) {
    if (path == NULL || out == NULL || cap == 0) return 0;
    char *p = (char *)malloc(path_len + 1);
    if (p == NULL) return 0;
    memcpy(p, path, path_len);
    p[path_len] = '\0';

    FILE *fp = fopen(p, "rb");
    free(p);
    if (fp == NULL) return 0;
    size_t n = fread(out, 1, cap - 1, fp);
    fclose(fp);
    out[n] = '\0';
    return (uint64_t)n;
}
