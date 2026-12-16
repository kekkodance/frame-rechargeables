/*
 * libframe_rechargeables.so - Steam Frame Controller Ni-MH battery curve remapper
 *
 * Preloaded into SteamVR's vrserver via a systemd user drop-in in $HOME.
 * Intercepts only the frozen OpenVR ABI (HmdDriverFactory ->
 * IServerTrackedDeviceProvider_004 -> IVRDriverContext -> IVRProperties_001)
 * for driver_cv.so, leaving all other processes and devices untouched.
 *
 * Reads ~/.config/frame-rechargeables/chemistry ("alkaline" or "nimh") live via
 * inotify and immediately re-publishes updated battery percentages when toggled.
 */

#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <elf.h>
#include <errno.h>
#include <link.h>
#include <math.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

/* ---- OpenVR ABI definitions (frozen v001 / v004) ---- */

typedef uint64_t PropertyContainerHandle_t;
typedef uint32_t TrackedDeviceIndex_t;
typedef uint32_t PropertyTypeTag_t;
typedef uint32_t ETrackedDeviceProperty;
typedef uint32_t ETrackedPropertyError;
typedef uint32_t EPropertyWriteType;
typedef uint32_t EVRInitError;
typedef uint64_t DriverHandle_t;

enum {
    Prop_ModelNumber_String            = 1001,
    Prop_RenderModelName_String        = 1003,
    Prop_DeviceBatteryPercentage_Float = 1012,
    Prop_ControllerType_String         = 1054,
};

enum {
    k_unFloatPropertyTag  = 1,
    k_unBoolPropertyTag   = 4,
    k_unStringPropertyTag = 5,
};

enum {
    PropertyWrite_Set = 0,
};

/* Verified against vrserver binary: PropertyRead_t = 32B, PropertyWrite_t = 40B */
typedef struct {
    ETrackedDeviceProperty prop;
    uint32_t               _pad0;
    void                  *pvBuffer;
    uint32_t               unBufferSize;
    PropertyTypeTag_t      unTag;
    uint32_t               unRequiredBufferSize;
    ETrackedPropertyError  eError;
} PropertyRead_t;

typedef struct {
    ETrackedDeviceProperty prop;
    EPropertyWriteType     writeType;
    ETrackedPropertyError  eSetError;
    uint32_t               _pad0;
    void                  *pvBuffer;
    uint32_t               unBufferSize;
    PropertyTypeTag_t      unTag;
    ETrackedPropertyError  eError;
    uint32_t               _pad1;
} PropertyWrite_t;

_Static_assert(sizeof(PropertyRead_t) == 32, "PropertyRead_t must be 32 bytes");
_Static_assert(sizeof(PropertyWrite_t) == 40, "PropertyWrite_t must be 40 bytes");

/* IVRProperties_001 vtable (4 slots) */
typedef struct IVRPropertiesVTable {
    ETrackedPropertyError (*ReadPropertyBatch)(void *self, PropertyContainerHandle_t ulContainer,
                                               PropertyRead_t *pBatch, uint32_t unCount);
    ETrackedPropertyError (*WritePropertyBatch)(void *self, PropertyContainerHandle_t ulContainer,
                                                PropertyWrite_t *pBatch, uint32_t unCount);
    const char *(*GetPropErrorNameFromEnum)(void *self, ETrackedPropertyError error);
    PropertyContainerHandle_t (*TrackedDeviceToPropertyContainer)(void *self, TrackedDeviceIndex_t nDevice);
} IVRPropertiesVTable;

typedef struct {
    IVRPropertiesVTable *vtable;
} IVRPropertiesObj;

/* IVRDriverContext vtable (2 slots) */
typedef struct IVRDriverContextVTable {
    void *(*GetGenericInterface)(void *self, const char *pchInterfaceVersion, EVRInitError *peError);
    DriverHandle_t (*GetDriverHandle)(void *self);
} IVRDriverContextVTable;

typedef struct {
    IVRDriverContextVTable *vtable;
} IVRDriverContextObj;

/* IServerTrackedDeviceProvider_004 vtable (7 slots) */
typedef struct IServerTrackedDeviceProviderVTable {
    EVRInitError (*Init)(void *self, void *pDriverContext);
    void (*Cleanup)(void *self);
    const char *const *(*GetInterfaceVersions)(void *self);
    void (*RunFrame)(void *self);
    bool (*ShouldBlockStandbyMode)(void *self);
    void (*EnterStandby)(void *self);
    void (*LeaveStandby)(void *self);
} IServerTrackedDeviceProviderVTable;

typedef struct {
    IServerTrackedDeviceProviderVTable *vtable;
} IServerTrackedDeviceProviderObj;

/* ---- Global state ---- */

typedef enum {
    CHEM_ALKALINE = 0,
    CHEM_NIMH     = 1,
} BatteryChemistry;

typedef enum {
    DEV_UNKNOWN       = 0,
    DEV_FRAME_CTRL    = 1,
    DEV_OTHER         = 2,
} DeviceKind;

typedef struct {
    PropertyContainerHandle_t container;
    DeviceKind                kind;
    bool                      has_battery;
    float                     last_raw_pct;
} TrackedContainer;

#define MAX_CONTAINERS 128

#ifndef FRAME_RECHARGEABLES_UNIT_TEST
static bool g_is_vrserver = false;
static void *(*g_real_dlsym)(void *, const char *) = NULL;
#endif
static void *(*g_real_factory)(const char *, int *) = NULL;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_replay_needed = false;
static BatteryChemistry g_chemistry = CHEM_NIMH;
static char g_config_dir[512];
static char g_config_path[576];
static bool g_watcher_started = false;

static TrackedContainer g_containers[MAX_CONTAINERS];
static int g_container_count = 0;

/* Wrapper objects */
typedef struct {
    IServerTrackedDeviceProviderVTable *vtable;
    IServerTrackedDeviceProviderObj    *real;
} WrappedProvider;

typedef struct {
    IVRDriverContextVTable *vtable;
    IVRDriverContextObj    *real;
} WrappedContext;

typedef struct {
    IVRPropertiesVTable *vtable;
    IVRPropertiesObj    *real;
} WrappedProperties;

static IVRPropertiesVTable                g_props_vtable;
static IVRDriverContextVTable             g_ctx_vtable;
static IServerTrackedDeviceProviderVTable g_provider_vtable;

static WrappedProvider   g_wrapped_provider = { .vtable = &g_provider_vtable, .real = NULL };
static WrappedContext    g_wrapped_context  = { .vtable = &g_ctx_vtable,      .real = NULL };
static WrappedProperties g_wrapped_props    = { .vtable = &g_props_vtable,    .real = NULL };

/* ---- Helpers ---- */

static bool path_basename_eq(const char *path, const char *name) {
    if (!path || !name) return false;
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    return strcmp(base, name) == 0;
}

static void init_config_paths(void) {
    const char *xdg = getenv("XDG_CONFIG_HOME");
    const char *home = getenv("HOME");
    if (xdg && xdg[0]) {
        snprintf(g_config_dir, sizeof(g_config_dir), "%s/frame-rechargeables", xdg);
    } else if (home && home[0]) {
        snprintf(g_config_dir, sizeof(g_config_dir), "%s/.config/frame-rechargeables", home);
    } else {
        snprintf(g_config_dir, sizeof(g_config_dir), "/tmp/frame-rechargeables");
    }
    snprintf(g_config_path, sizeof(g_config_path), "%s/chemistry", g_config_dir);
}

static BatteryChemistry read_chemistry_file(void) {
    FILE *f = fopen(g_config_path, "r");
    if (!f) {
        return CHEM_NIMH;
    }
    char buf[64];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = '\0';

    char *p = buf;
    while (*p && isspace((unsigned char)*p)) p++;
    char *end = p + strlen(p);
    while (end > p && isspace((unsigned char)end[-1])) {
        *--end = '\0';
    }
    for (char *q = p; *q; q++) {
        *q = (char)tolower((unsigned char)*q);
    }

    if (strcmp(p, "alkaline") == 0) {
        return CHEM_ALKALINE;
    }
    if (strcmp(p, "nimh") == 0 || strcmp(p, "ni-mh") == 0) {
        return CHEM_NIMH;
    }
    return CHEM_NIMH;
}

/*
 * Standard AA Ni-MH (Eneloop / LADDA LSD) light-load discharge curve.
 * Valve's driver_cv.so converts packet 0x23 voltage_mv linearly:
 *   raw_pct = clamp((mv - 1100) / 400, 0.0, 1.0), quantized to 0.01 steps.
 * We recover mv = 1100 + raw_pct * 400 and interpolate piecewise-linearly.
 */
typedef struct {
    float mv;
    float pct;
} CurvePoint;

static const CurvePoint kNimhCurve[] = {
    { 1100.0f, 0.01f },
    { 1145.0f, 0.05f },
    { 1185.0f, 0.10f },
    { 1215.0f, 0.20f },
    { 1235.0f, 0.35f },
    { 1250.0f, 0.50f },
    { 1265.0f, 0.65f },
    { 1285.0f, 0.80f },
    { 1310.0f, 0.90f },
    { 1350.0f, 1.00f },
};

static float remap_alkaline_to_nimh(float raw_pct) {
    if (isnan(raw_pct)) return raw_pct;
    if (raw_pct < 0.0f) raw_pct = 0.0f;
    if (raw_pct > 1.0f) raw_pct = 1.0f;

    float mv = 1100.0f + raw_pct * 400.0f;
    const size_t n = sizeof(kNimhCurve) / sizeof(kNimhCurve[0]);
    float out = 1.0f;

    if (mv <= kNimhCurve[0].mv) {
        out = kNimhCurve[0].pct;
    } else if (mv >= kNimhCurve[n - 1].mv) {
        out = kNimhCurve[n - 1].pct;
    } else {
        for (size_t i = 0; i + 1 < n; i++) {
            if (mv <= kNimhCurve[i + 1].mv) {
                float t = (mv - kNimhCurve[i].mv) / (kNimhCurve[i + 1].mv - kNimhCurve[i].mv);
                out = kNimhCurve[i].pct + t * (kNimhCurve[i + 1].pct - kNimhCurve[i].pct);
                break;
            }
        }
    }

    /* Match driver_cv.so's 1% quantization and [0.01, 1.0] clamp */
    out = floorf(out * 100.0f + 0.5f) * 0.01f;
    if (out < 0.01f) out = 0.01f;
    if (out > 1.00f) out = 1.00f;
    return out;
}

static bool string_indicates_frame_controller(const char *s, size_t len) {
    if (!s || len == 0) return false;
    char tmp[256];
    size_t max_copy = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
    size_t copy = strnlen(s, max_copy);
    memcpy(tmp, s, copy);
    tmp[copy] = '\0';
    return strstr(tmp, "frame_controller") != NULL ||
           strstr(tmp, "Steam_Frame_Controller") != NULL ||
           strstr(tmp, "Roy_") != NULL;
}

/* Must be called with g_lock held */
static TrackedContainer *find_or_add_container_locked(PropertyContainerHandle_t c) {
    for (int i = 0; i < g_container_count; i++) {
        if (g_containers[i].container == c) {
            return &g_containers[i];
        }
    }
    if (g_container_count < MAX_CONTAINERS) {
        TrackedContainer *tc = &g_containers[g_container_count++];
        memset(tc, 0, sizeof(*tc));
        tc->container = c;
        tc->kind = DEV_UNKNOWN;
        return tc;
    }
    for (int i = 0; i < g_container_count; i++) {
        if (g_containers[i].kind != DEV_FRAME_CTRL) {
            TrackedContainer *tc = &g_containers[i];
            memset(tc, 0, sizeof(*tc));
            tc->container = c;
            tc->kind = DEV_UNKNOWN;
            return tc;
        }
    }
    return NULL;
}

static DeviceKind query_container_kind(IVRPropertiesObj *real_props, PropertyContainerHandle_t c) {
    char ctrl_type[128] = {0};
    char model_num[128] = {0};
    char render_model[128] = {0};
    PropertyRead_t reads[3];
    memset(reads, 0, sizeof(reads));

    reads[0].prop = Prop_ControllerType_String;
    reads[0].pvBuffer = ctrl_type;
    reads[0].unBufferSize = sizeof(ctrl_type) - 1;
    reads[0].unTag = k_unStringPropertyTag;
    reads[0].eError = 1;

    reads[1].prop = Prop_ModelNumber_String;
    reads[1].pvBuffer = model_num;
    reads[1].unBufferSize = sizeof(model_num) - 1;
    reads[1].unTag = k_unStringPropertyTag;
    reads[1].eError = 1;

    reads[2].prop = Prop_RenderModelName_String;
    reads[2].pvBuffer = render_model;
    reads[2].unBufferSize = sizeof(render_model) - 1;
    reads[2].unTag = k_unStringPropertyTag;
    reads[2].eError = 1;

    real_props->vtable->ReadPropertyBatch(real_props, c, reads, 3);

    if (reads[0].eError == 0 && string_indicates_frame_controller(ctrl_type, sizeof(ctrl_type) - 1)) {
        return DEV_FRAME_CTRL;
    }
    if (reads[1].eError == 0 && string_indicates_frame_controller(model_num, sizeof(model_num) - 1)) {
        return DEV_FRAME_CTRL;
    }
    if (reads[2].eError == 0 && string_indicates_frame_controller(render_model, sizeof(render_model) - 1)) {
        return DEV_FRAME_CTRL;
    }
    if ((reads[0].eError == 0 && ctrl_type[0] != '\0') ||
        (reads[1].eError == 0 && model_num[0] != '\0') ||
        (reads[2].eError == 0 && render_model[0] != '\0')) {
        return DEV_OTHER;
    }
    return DEV_UNKNOWN;
}

static void replay_all_frame_controllers(void) {
    typedef struct {
        PropertyContainerHandle_t container;
        float value;
    } PendingWrite;

    PendingWrite pending[MAX_CONTAINERS];
    int pending_count = 0;
    IVRPropertiesObj *real_props = NULL;

    pthread_mutex_lock(&g_lock);
    real_props = __atomic_load_n(&g_wrapped_props.real, __ATOMIC_ACQUIRE);
    BatteryChemistry chem = g_chemistry;
    if (real_props) {
        for (int i = 0; i < g_container_count; i++) {
            if (g_containers[i].kind == DEV_FRAME_CTRL && g_containers[i].has_battery) {
                pending[pending_count].container = g_containers[i].container;
                pending[pending_count].value = (chem == CHEM_NIMH)
                    ? remap_alkaline_to_nimh(g_containers[i].last_raw_pct)
                    : g_containers[i].last_raw_pct;
                pending_count++;
            }
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (!real_props) {
        return;
    }

    for (int i = 0; i < pending_count; i++) {
        float v = pending[i].value;
        PropertyWrite_t w;
        memset(&w, 0, sizeof(w));
        w.prop = Prop_DeviceBatteryPercentage_Float;
        w.writeType = PropertyWrite_Set;
        w.pvBuffer = &v;
        w.unBufferSize = sizeof(float);
        w.unTag = k_unFloatPropertyTag;
        real_props->vtable->WritePropertyBatch(real_props, pending[i].container, &w, 1);
    }
}

static void sync_chemistry_from_disk(void) {
    BatteryChemistry next = read_chemistry_file();
    bool changed = false;
    pthread_mutex_lock(&g_lock);
    if (next != g_chemistry) {
        g_chemistry = next;
        changed = true;
    }
    pthread_mutex_unlock(&g_lock);

    if (changed) {
        fprintf(stderr, "[frame-rechargeables] Battery chemistry switched to: %s\n",
                next == CHEM_NIMH ? "nimh" : "alkaline");
        __atomic_store_n(&g_replay_needed, true, __ATOMIC_RELEASE);
    }
}

static void *config_watcher_thread(void *arg) {
    (void)arg;

    int fd = inotify_init1(IN_CLOEXEC);
    int wd = -1;
    const uint32_t watch_mask =
        IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF;
    if (fd >= 0) {
        wd = inotify_add_watch(fd, g_config_dir, watch_mask);
        if (wd >= 0) {
            sync_chemistry_from_disk();
        }
    }

    char evbuf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        if (fd >= 0 && wd < 0) {
            /* Do not recreate g_config_dir if it was removed (e.g. during uninstall). */
            wd = inotify_add_watch(fd, g_config_dir, watch_mask);
            if (wd >= 0) {
                sync_chemistry_from_disk();
            }
        }
        if (fd >= 0 && wd >= 0) {
            ssize_t len = read(fd, evbuf, sizeof(evbuf));
            if (len <= 0) {
                if (errno == EINTR) continue;
                sleep(2);
                continue;
            }
            for (ssize_t off = 0; off + (ssize_t)sizeof(struct inotify_event) <= len; ) {
                const struct inotify_event *ev = (const struct inotify_event *)(evbuf + off);
                if (ev->wd == wd && (ev->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF))) {
                    if (!(ev->mask & IN_IGNORED)) {
                        inotify_rm_watch(fd, wd);
                    }
                    wd = -1;
                }
                off += (ssize_t)(sizeof(struct inotify_event) + ev->len);
            }
        } else {
            sleep(2);
        }

        sync_chemistry_from_disk();
    }
    return NULL;
}

static void start_watcher_once(void) {
    pthread_mutex_lock(&g_lock);
    if (!g_watcher_started) {
        g_chemistry = read_chemistry_file();
        pthread_t tid;
        int rc = pthread_create(&tid, NULL, config_watcher_thread, NULL);
        if (rc == 0) {
            g_watcher_started = true;
            pthread_detach(tid);
            fprintf(stderr, "[frame-rechargeables] Active (chemistry=%s, config=%s)\n",
                    g_chemistry == CHEM_NIMH ? "nimh" : "alkaline", g_config_path);
        } else {
            fprintf(stderr, "[frame-rechargeables] Failed to start config watcher thread (err=%d)\n", rc);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---- Wrapped IVRProperties_001 ---- */

static ETrackedPropertyError props_ReadPropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                     PropertyRead_t *pBatch, uint32_t unCount) {
    IVRPropertiesObj *real = __atomic_load_n(&((WrappedProperties *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return 1;
    return real->vtable->ReadPropertyBatch(real, ulContainer, pBatch, unCount);
}

static ETrackedPropertyError props_WritePropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                      PropertyWrite_t *pBatch, uint32_t unCount) {
    IVRPropertiesObj *real = __atomic_load_n(&((WrappedProperties *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return 1;
    if (!pBatch || unCount == 0) {
        return real->vtable->WritePropertyBatch(real, ulContainer, pBatch, unCount);
    }

    bool has_battery_write = false;
    bool saw_frame = false;
    bool saw_other_ctrl_type = false;

    /* Pass 1: track controller identity from string properties */
    for (uint32_t i = 0; i < unCount; i++) {
        const PropertyWrite_t *e = &pBatch[i];
        if (e->writeType == PropertyWrite_Set && e->pvBuffer) {
            if (e->unTag == k_unStringPropertyTag &&
                (e->prop == Prop_ControllerType_String ||
                 e->prop == Prop_ModelNumber_String ||
                 e->prop == Prop_RenderModelName_String)) {
                if (string_indicates_frame_controller((const char *)e->pvBuffer, e->unBufferSize)) {
                    saw_frame = true;
                } else if (e->prop == Prop_ControllerType_String &&
                           e->unBufferSize > 0 && ((const char *)e->pvBuffer)[0] != '\0') {
                    saw_other_ctrl_type = true;
                }
            } else if (e->prop == Prop_DeviceBatteryPercentage_Float &&
                       e->unTag == k_unFloatPropertyTag &&
                       e->unBufferSize == sizeof(float)) {
                has_battery_write = true;
            }
        }
    }

    if (saw_frame) {
        pthread_mutex_lock(&g_lock);
        TrackedContainer *tc = find_or_add_container_locked(ulContainer);
        if (tc) tc->kind = DEV_FRAME_CTRL;
        pthread_mutex_unlock(&g_lock);
    } else if (saw_other_ctrl_type) {
        pthread_mutex_lock(&g_lock);
        TrackedContainer *tc = find_or_add_container_locked(ulContainer);
        if (tc) {
            tc->kind = DEV_OTHER;
            tc->has_battery = false;
        }
        pthread_mutex_unlock(&g_lock);
    }

    if (!has_battery_write) {
        return real->vtable->WritePropertyBatch(real, ulContainer, pBatch, unCount);
    }

    /* Classify container if not yet known */
    DeviceKind kind = DEV_UNKNOWN;
    pthread_mutex_lock(&g_lock);
    TrackedContainer *tc = find_or_add_container_locked(ulContainer);
    if (tc) kind = tc->kind;
    pthread_mutex_unlock(&g_lock);

    if (kind == DEV_UNKNOWN) {
        kind = query_container_kind(real, ulContainer);
        if (kind != DEV_UNKNOWN) {
            pthread_mutex_lock(&g_lock);
            tc = find_or_add_container_locked(ulContainer);
            if (tc) tc->kind = kind;
            pthread_mutex_unlock(&g_lock);
        }
    }

    if (kind != DEV_FRAME_CTRL) {
        return real->vtable->WritePropertyBatch(real, ulContainer, pBatch, unCount);
    }

    /* Copy batch so we never mutate caller's float buffers */
    PropertyWrite_t stack_batch[16];
    float stack_floats[16];
    PropertyWrite_t *batch_copy = stack_batch;
    float *float_copy = stack_floats;
    bool heap_alloc = false;

    if (unCount > 16) {
        batch_copy = (PropertyWrite_t *)malloc(unCount * sizeof(PropertyWrite_t));
        float_copy = (float *)malloc(unCount * sizeof(float));
        if (!batch_copy || !float_copy) {
            free(batch_copy);
            free(float_copy);
            return real->vtable->WritePropertyBatch(real, ulContainer, pBatch, unCount);
        }
        heap_alloc = true;
    }

    memcpy(batch_copy, pBatch, unCount * sizeof(PropertyWrite_t));

    pthread_mutex_lock(&g_lock);
    BatteryChemistry chem = g_chemistry;
    tc = find_or_add_container_locked(ulContainer);
    for (uint32_t i = 0; i < unCount; i++) {
        PropertyWrite_t *e = &batch_copy[i];
        if (e->prop == Prop_DeviceBatteryPercentage_Float &&
            e->writeType == PropertyWrite_Set &&
            e->unTag == k_unFloatPropertyTag &&
            e->unBufferSize == sizeof(float) &&
            e->pvBuffer) {
            float raw_pct;
            memcpy(&raw_pct, e->pvBuffer, sizeof(float));
            if (tc) {
                tc->has_battery = true;
                tc->last_raw_pct = raw_pct;
            }
            if (chem == CHEM_NIMH) {
                float_copy[i] = remap_alkaline_to_nimh(raw_pct);
                e->pvBuffer = &float_copy[i];
            }
        }
    }
    pthread_mutex_unlock(&g_lock);

    ETrackedPropertyError res = real->vtable->WritePropertyBatch(real, ulContainer, batch_copy, unCount);

    for (uint32_t i = 0; i < unCount; i++) {
        pBatch[i].eError = batch_copy[i].eError;
    }

    if (heap_alloc) {
        free(batch_copy);
        free(float_copy);
    }
    return res;
}

static const char *props_GetPropErrorNameFromEnum(void *self, ETrackedPropertyError error) {
    IVRPropertiesObj *real = __atomic_load_n(&((WrappedProperties *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return "";
    return real->vtable->GetPropErrorNameFromEnum(real, error);
}

static PropertyContainerHandle_t props_TrackedDeviceToPropertyContainer(void *self, TrackedDeviceIndex_t nDevice) {
    IVRPropertiesObj *real = __atomic_load_n(&((WrappedProperties *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return 0;
    return real->vtable->TrackedDeviceToPropertyContainer(real, nDevice);
}

static IVRPropertiesVTable g_props_vtable = {
    .ReadPropertyBatch                = props_ReadPropertyBatch,
    .WritePropertyBatch               = props_WritePropertyBatch,
    .GetPropErrorNameFromEnum         = props_GetPropErrorNameFromEnum,
    .TrackedDeviceToPropertyContainer = props_TrackedDeviceToPropertyContainer,
};

/* ---- Wrapped IVRDriverContext ---- */

static void *ctx_GetGenericInterface(void *self, const char *pchInterfaceVersion, EVRInitError *peError) {
    IVRDriverContextObj *real = __atomic_load_n(&((WrappedContext *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return NULL;
    void *iface = real->vtable->GetGenericInterface(real, pchInterfaceVersion, peError);
    if (iface && pchInterfaceVersion && strcmp(pchInterfaceVersion, "IVRProperties_001") == 0) {
        pthread_mutex_lock(&g_lock);
        __atomic_store_n(&g_wrapped_props.real, (IVRPropertiesObj *)iface, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&g_lock);
        start_watcher_once();
        return &g_wrapped_props;
    }
    return iface;
}

static DriverHandle_t ctx_GetDriverHandle(void *self) {
    IVRDriverContextObj *real = __atomic_load_n(&((WrappedContext *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return 0;
    return real->vtable->GetDriverHandle(real);
}

static IVRDriverContextVTable g_ctx_vtable = {
    .GetGenericInterface = ctx_GetGenericInterface,
    .GetDriverHandle     = ctx_GetDriverHandle,
};

/* ---- Wrapped IServerTrackedDeviceProvider_004 ---- */

static EVRInitError provider_Init(void *self, void *pDriverContext) {
    IServerTrackedDeviceProviderObj *real = __atomic_load_n(&((WrappedProvider *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return 1;
    __atomic_store_n(&g_replay_needed, false, __ATOMIC_RELEASE);
    pthread_mutex_lock(&g_lock);
    __atomic_store_n(&g_wrapped_context.real, (IVRDriverContextObj *)pDriverContext, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&g_lock);
    return real->vtable->Init(real, &g_wrapped_context);
}

static void provider_Cleanup(void *self) {
    __atomic_store_n(&g_replay_needed, false, __ATOMIC_RELEASE);

    IServerTrackedDeviceProviderObj *real = __atomic_load_n(&((WrappedProvider *)self)->real, __ATOMIC_ACQUIRE);
    if (real) {
        real->vtable->Cleanup(real);
    }

    pthread_mutex_lock(&g_lock);
    __atomic_store_n(&g_wrapped_props.real, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wrapped_context.real, NULL, __ATOMIC_RELEASE);
    g_container_count = 0;
    pthread_mutex_unlock(&g_lock);
}

static const char *const *provider_GetInterfaceVersions(void *self) {
    IServerTrackedDeviceProviderObj *real = __atomic_load_n(&((WrappedProvider *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return NULL;
    return real->vtable->GetInterfaceVersions(real);
}

static void provider_RunFrame(void *self) {
    IServerTrackedDeviceProviderObj *real = __atomic_load_n(&((WrappedProvider *)self)->real, __ATOMIC_ACQUIRE);
    if (real) {
        real->vtable->RunFrame(real);
    }
    if (__atomic_exchange_n(&g_replay_needed, false, __ATOMIC_ACQ_REL)) {
        replay_all_frame_controllers();
    }
}

static bool provider_ShouldBlockStandbyMode(void *self) {
    IServerTrackedDeviceProviderObj *real = __atomic_load_n(&((WrappedProvider *)self)->real, __ATOMIC_ACQUIRE);
    if (!real) return false;
    return real->vtable->ShouldBlockStandbyMode(real);
}

static void provider_EnterStandby(void *self) {
    IServerTrackedDeviceProviderObj *real = __atomic_load_n(&((WrappedProvider *)self)->real, __ATOMIC_ACQUIRE);
    if (real) {
        real->vtable->EnterStandby(real);
    }
}

static void provider_LeaveStandby(void *self) {
    IServerTrackedDeviceProviderObj *real = __atomic_load_n(&((WrappedProvider *)self)->real, __ATOMIC_ACQUIRE);
    if (real) {
        real->vtable->LeaveStandby(real);
    }
}

static IServerTrackedDeviceProviderVTable g_provider_vtable = {
    .Init                   = provider_Init,
    .Cleanup                = provider_Cleanup,
    .GetInterfaceVersions   = provider_GetInterfaceVersions,
    .RunFrame               = provider_RunFrame,
    .ShouldBlockStandbyMode = provider_ShouldBlockStandbyMode,
    .EnterStandby           = provider_EnterStandby,
    .LeaveStandby           = provider_LeaveStandby,
};

/* ---- Wrapped HmdDriverFactory ---- */

static void *wrapped_HmdDriverFactory(const char *pInterfaceName, int *pReturnCode) {
    void *(*real_factory)(const char *, int *) = __atomic_load_n(&g_real_factory, __ATOMIC_ACQUIRE);
    if (!real_factory) return NULL;
    void *obj = real_factory(pInterfaceName, pReturnCode);
    if (obj && pInterfaceName && strcmp(pInterfaceName, "IServerTrackedDeviceProvider_004") == 0) {
        __atomic_store_n(&g_wrapped_provider.real, (IServerTrackedDeviceProviderObj *)obj, __ATOMIC_RELEASE);
        return &g_wrapped_provider;
    }
    return obj;
}

#ifndef FRAME_RECHARGEABLES_UNIT_TEST

/* ---- Dynamic linker hooks ---- */

static void *(*get_real_dlsym(void))(void *, const char *) {
    void *(*fn)(void *, const char *) = __atomic_load_n(&g_real_dlsym, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
        if (!fn) fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
        if (!fn) fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
        if (fn) {
            (void)dlerror();
            __atomic_store_n(&g_real_dlsym, fn, __ATOMIC_RELEASE);
        }
    }
    return fn;
}

#define MAX_STARTUP_OBJS 512
#define RTLD_BATCH_CAP   32
#define RTLD_BATCH_ARENA 4096

typedef struct {
    uintptr_t base;
    uintptr_t text_start;
    uintptr_t text_end;
} StartupObj;

static StartupObj     g_startup_objs[MAX_STARTUP_OBJS];
static size_t         g_startup_count = 0;
static int            g_self_startup_idx = -1;
static bool           g_has_preload_before_self = false;
static pthread_once_t g_startup_once = PTHREAD_ONCE_INIT;

static bool addr_in_phdr(const struct dl_phdr_info *info, uintptr_t addr) {
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD) continue;
        uintptr_t start = (uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr;
        uintptr_t end = start + (uintptr_t)ph->p_memsz;
        if (addr >= start && addr < end) {
            return true;
        }
    }
    return false;
}

static int record_startup_objs_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    (void)data;
    if (g_startup_count >= MAX_STARTUP_OBJS) {
        return 1;
    }
    uintptr_t lo = UINTPTR_MAX;
    uintptr_t hi = 0;
    for (ElfW(Half) i = 0; i < info->dlpi_phnum; i++) {
        const ElfW(Phdr) *ph = &info->dlpi_phdr[i];
        if (ph->p_type != PT_LOAD) continue;
        uintptr_t s = (uintptr_t)info->dlpi_addr + (uintptr_t)ph->p_vaddr;
        uintptr_t e = s + (uintptr_t)ph->p_memsz;
        if (s < lo) lo = s;
        if (e > hi) hi = e;
    }
    if (lo < hi) {
        if (g_self_startup_idx < 0) {
            if (addr_in_phdr(info, (uintptr_t)&g_wrapped_provider)) {
                g_self_startup_idx = (int)g_startup_count;
            } else if (info->dlpi_name && info->dlpi_name[0] &&
                       strncmp(info->dlpi_name, "linux-vdso", 10) != 0) {
                g_has_preload_before_self = true;
            }
        }
        g_startup_objs[g_startup_count].base = (uintptr_t)info->dlpi_addr;
        g_startup_objs[g_startup_count].text_start = lo;
        g_startup_objs[g_startup_count].text_end = hi;
        g_startup_count++;
    }
    return 0;
}

static void record_startup_objs_once(void) {
    g_startup_count = 0;
    g_self_startup_idx = -1;
    g_has_preload_before_self = false;
    dl_iterate_phdr(record_startup_objs_cb, NULL);
}

static void ensure_startup_objs_recorded(void) {
    pthread_once(&g_startup_once, record_startup_objs_once);
}

static int find_startup_index(uintptr_t addr) {
    for (size_t i = 0; i < g_startup_count; i++) {
        if (addr >= g_startup_objs[i].text_start && addr < g_startup_objs[i].text_end) {
            return (int)i;
        }
    }
    return -1;
}

static bool is_startup_base(uintptr_t base) {
    for (size_t i = 0; i < g_startup_count; i++) {
        if (g_startup_objs[i].base == base) {
            return true;
        }
    }
    return false;
}

static void strip_self_from_ld_preload(void) {
    const char *ldp = getenv("LD_PRELOAD");
    if (!ldp || !ldp[0]) return;

    Dl_info self_info;
    const char *self_path = NULL;
    size_t self_path_len = 0;
    if (dladdr(&g_wrapped_provider, &self_info) && self_info.dli_fname && self_info.dli_fname[0]) {
        self_path = self_info.dli_fname;
        self_path_len = strlen(self_path);
    }

    static const char kSelfBase[] = "libframe_rechargeables.so";
    const size_t kSelfBaseLen = sizeof(kSelfBase) - 1;

    char out[4096];
    size_t out_len = 0;
    bool removed = false;
    const char *p = ldp;

    while (*p) {
        while (*p == ':' || *p == ' ' || *p == '\t') p++;
        if (!*p) break;
        const char *tok = p;
        while (*p && *p != ':' && *p != ' ' && *p != '\t') p++;
        size_t len = (size_t)(p - tok);

        const char *base = tok;
        size_t base_len = len;
        for (size_t j = 0; j < len; j++) {
            if (tok[j] == '/') {
                base = tok + j + 1;
                base_len = len - j - 1;
            }
        }

        bool is_self = (base_len == kSelfBaseLen && memcmp(base, kSelfBase, kSelfBaseLen) == 0);
        if (!is_self && self_path && len == self_path_len && memcmp(tok, self_path, len) == 0) {
            is_self = true;
        }
        if (is_self) {
            removed = true;
            continue;
        }

        size_t need = len + (out_len > 0 ? 1 : 0);
        if (out_len + need >= sizeof(out)) {
            return;
        }
        if (out_len > 0) {
            out[out_len++] = ':';
        }
        memcpy(out + out_len, tok, len);
        out_len += len;
    }

    if (!removed) return;
    if (out_len == 0) {
        unsetenv("LD_PRELOAD");
    } else {
        out[out_len] = '\0';
        setenv("LD_PRELOAD", out, 1);
    }
}

__attribute__((constructor))
static void frame_rechargeables_init(void) {
    (void)get_real_dlsym();
    ensure_startup_objs_recorded();
    char exe[512];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        if (path_basename_eq(exe, "vrserver")) {
            init_config_paths();
            strip_self_from_ld_preload();
            __atomic_store_n(&g_is_vrserver, true, __ATOMIC_RELEASE);
        }
    }
}

typedef struct {
    uintptr_t  caller_addr;
    uintptr_t  self_addr;
    bool       found_caller;
    bool       skip_self;
    bool       startup_only;
    bool       has_more;
    size_t     skip;
    size_t     seen;
    uintptr_t *bases;
    uint16_t  *name_off;
    char      *arena;
    size_t     arena_used;
    size_t     arena_cap;
    size_t     count;
    size_t     cap;
} RtldNextWalk;

static int collect_after_caller_cb(struct dl_phdr_info *info, size_t size, void *data) {
    (void)size;
    RtldNextWalk *w = (RtldNextWalk *)data;

    if (!w->found_caller) {
        if (addr_in_phdr(info, w->caller_addr)) {
            w->found_caller = true;
        }
        return 0;
    }

    if (!info->dlpi_name || !info->dlpi_name[0]) {
        return 0;
    }
    if (w->skip_self && addr_in_phdr(info, w->self_addr)) {
        return 0;
    }
    if (w->startup_only && !is_startup_base((uintptr_t)info->dlpi_addr)) {
        return 0;
    }

    if (w->seen < w->skip) {
        w->seen++;
        return 0;
    }

    size_t nlen = strlen(info->dlpi_name);
    if (nlen + 1 > w->arena_cap) {
        w->seen++;
        return 0;
    }
    if (w->count >= w->cap || nlen + 1 > w->arena_cap - w->arena_used) {
        w->has_more = true;
        return 1;
    }

    w->bases[w->count] = (uintptr_t)info->dlpi_addr;
    w->name_off[w->count] = (uint16_t)w->arena_used;
    memcpy(w->arena + w->arena_used, info->dlpi_name, nlen + 1);
    w->arena_used += nlen + 1;
    w->count++;
    w->seen++;
    return 0;
}

__attribute__((noinline))
static void *resolve_after_caller_slow(void *caller, const char *symbol,
                                       void *(*real_dlsym)(void *, const char *),
                                       bool startup_only) {
    /* Paginated stack batch (~4.5 KiB total, zero heap, unbounded DSO count). */
    uintptr_t bases[RTLD_BATCH_CAP];
    uint16_t  name_off[RTLD_BATCH_CAP];
    char      arena[RTLD_BATCH_ARENA];
    size_t    skip = 0;

    for (;;) {
        RtldNextWalk walk;
        memset(&walk, 0, sizeof(walk));
        walk.caller_addr = (uintptr_t)caller;
        walk.self_addr = (uintptr_t)&g_wrapped_provider;
        walk.skip_self = (strcmp(symbol, "dlsym") == 0);
        walk.startup_only = startup_only;
        walk.skip = skip;
        walk.bases = bases;
        walk.name_off = name_off;
        walk.arena = arena;
        walk.arena_cap = sizeof(arena);
        walk.cap = RTLD_BATCH_CAP;

        dl_iterate_phdr(collect_after_caller_cb, &walk);

        for (size_t i = 0; i < walk.count; i++) {
            void *h = dlopen(arena + name_off[i], RTLD_LAZY | RTLD_NOLOAD);
            if (!h) continue;
            void *sym = real_dlsym(h, symbol);
            if (sym) {
                Dl_info sym_info;
                if (dladdr(sym, &sym_info) && (uintptr_t)sym_info.dli_fbase == bases[i]) {
                    dlclose(h);
                    (void)dlerror();
                    return sym;
                }
            }
            dlclose(h);
        }

        if (!walk.has_more || walk.count == 0) {
            return NULL;
        }
        skip = walk.seen;
    }
}

static void *resolve_rtld_next_from_caller(void *caller, const char *symbol,
                                           void *(*real_dlsym)(void *, const char *)) {
    /* Fast path: libframe_rechargeables.so sits first in LD_PRELOAD, so
     * real_dlsym(RTLD_NEXT, symbol) searches glibc's genuine global scope.
     * - If another library was preloaded before ours and caller sits before us,
     *   walk startup objects strictly after caller so intervening hooks run.
     * - For dlopen()'d callers (not in g_startup_objs), if global-scope lookup
     *   returns NULL, probe caller's own RTLD_LOCAL DT_NEEDED tree.
     * - For startup/LD_PRELOAD callers, if sym landed in caller or an earlier
     *   startup object, search only startup objects strictly after caller. */
    ensure_startup_objs_recorded();

    int caller_idx = find_startup_index((uintptr_t)caller);
    if (caller_idx >= 0 && g_has_preload_before_self &&
        g_self_startup_idx >= 0 && caller_idx < g_self_startup_idx) {
        void *s = resolve_after_caller_slow(caller, symbol, real_dlsym, true);
        if (s) return s;
        void *global_sym = real_dlsym(RTLD_NEXT, symbol);
        if (global_sym && find_startup_index((uintptr_t)global_sym) < 0) {
            return global_sym;
        }
        return NULL;
    }

    void *sym = real_dlsym(RTLD_NEXT, symbol);
    if (!sym) {
        if (caller_idx < 0) {
            Dl_info caller_info;
            if (dladdr(caller, &caller_info) && caller_info.dli_fname && caller_info.dli_fname[0]) {
                void *h = dlopen(caller_info.dli_fname, RTLD_LAZY | RTLD_NOLOAD);
                if (h) {
                    void *local_sym = real_dlsym(h, symbol);
                    if (local_sym) {
                        Dl_info sym_info;
                        if (dladdr(local_sym, &sym_info) &&
                            sym_info.dli_fbase != caller_info.dli_fbase) {
                            dlclose(h);
                            (void)dlerror();
                            return local_sym;
                        }
                    }
                    dlclose(h);
                }
            }
        }
        return NULL;
    }

    if (caller_idx >= 0) {
        int sym_idx = find_startup_index((uintptr_t)sym);
        if (sym_idx >= 0 && sym_idx <= caller_idx) {
            return resolve_after_caller_slow(caller, symbol, real_dlsym, true);
        }
        return sym;
    }

    Dl_info caller_info;
    Dl_info sym_info;
    if (dladdr(caller, &caller_info) &&
        dladdr(sym, &sym_info) &&
        caller_info.dli_fbase == sym_info.dli_fbase) {
        return resolve_after_caller_slow(caller, symbol, real_dlsym, false);
    }
    return sym;
}

__attribute__((visibility("default")))
void *dlsym(void *handle, const char *symbol) {
    void *(*real_dlsym)(void *, const char *) = get_real_dlsym();
    if (!real_dlsym) return NULL;
    if (handle == RTLD_NEXT) {
        void *caller = __builtin_extract_return_addr(__builtin_return_address(0));
        return resolve_rtld_next_from_caller(caller, symbol, real_dlsym);
    }
    void *sym = real_dlsym(handle, symbol);
    if (__atomic_load_n(&g_is_vrserver, __ATOMIC_ACQUIRE) &&
        sym && strcmp(symbol, "HmdDriverFactory") == 0) {
        Dl_info info;
        if (dladdr(sym, &info) && info.dli_fname && path_basename_eq(info.dli_fname, "driver_cv.so")) {
            __atomic_store_n(&g_real_factory, (void *(*)(const char *, int *))sym, __ATOMIC_RELEASE);
            return (void *)wrapped_HmdDriverFactory;
        }
    }
    return sym;
}

#endif /* FRAME_RECHARGEABLES_UNIT_TEST */
