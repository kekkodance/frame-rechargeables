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
#include <sys/stat.h>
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
    Prop_ModelNumber_String             = 1001,
    Prop_RenderModelName_String         = 1003,
    Prop_DeviceIsCharging_Bool          = 1011,
    Prop_DeviceBatteryPercentage_Float  = 1012,
    Prop_DeviceProvidesBatteryStatus_Bool = 1026,
    Prop_ControllerType_String          = 1054,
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

static bool g_is_vrserver = false;
static void *g_driver_cv_handle = NULL;
static void *(*g_real_dlsym)(void *, const char *) = NULL;
static void *(*g_real_dlopen)(const char *, int) = NULL;
static void *(*g_real_factory)(const char *, int *) = NULL;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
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

static WrappedProvider   g_wrapped_provider;
static WrappedContext    g_wrapped_context;
static WrappedProperties g_wrapped_props;

/* ---- Helpers ---- */

static bool ends_with(const char *str, const char *suffix) {
    if (!str || !suffix) return false;
    size_t slen = strlen(str);
    size_t suflen = strlen(suffix);
    if (suflen > slen) return false;
    return strcmp(str + slen - suflen, suffix) == 0;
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
    for (char *q = p; *q; q++) {
        *q = (char)tolower((unsigned char)*q);
    }

    if (strncmp(p, "alkaline", 8) == 0) {
        return CHEM_ALKALINE;
    }
    if (strncmp(p, "nimh", 4) == 0 || strncmp(p, "ni-mh", 5) == 0) {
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

    reads[1].prop = Prop_ModelNumber_String;
    reads[1].pvBuffer = model_num;
    reads[1].unBufferSize = sizeof(model_num) - 1;
    reads[1].unTag = k_unStringPropertyTag;

    reads[2].prop = Prop_RenderModelName_String;
    reads[2].pvBuffer = render_model;
    reads[2].unBufferSize = sizeof(render_model) - 1;
    reads[2].unTag = k_unStringPropertyTag;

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
    if (reads[0].eError == 0 || reads[1].eError == 0 || reads[2].eError == 0) {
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
    real_props = g_wrapped_props.real;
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

static void ensure_config_dir(void) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", g_config_dir);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void *config_watcher_thread(void *arg) {
    (void)arg;
    ensure_config_dir();

    int fd = inotify_init1(IN_CLOEXEC);
    int wd = -1;
    const uint32_t watch_mask =
        IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF;
    if (fd >= 0) {
        wd = inotify_add_watch(fd, g_config_dir, watch_mask);
    }

    char evbuf[1024] __attribute__((aligned(__alignof__(struct inotify_event))));
    for (;;) {
        if (fd >= 0 && wd < 0) {
            ensure_config_dir();
            wd = inotify_add_watch(fd, g_config_dir, watch_mask);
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
                if (ev->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) {
                    wd = -1;
                }
                off += (ssize_t)(sizeof(struct inotify_event) + ev->len);
            }
        } else {
            sleep(2);
        }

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
            replay_all_frame_controllers();
        }
    }
    return NULL;
}

static void start_watcher_once(void) {
    pthread_mutex_lock(&g_lock);
    if (!g_watcher_started) {
        g_watcher_started = true;
        g_chemistry = read_chemistry_file();
        fprintf(stderr, "[frame-rechargeables] Active (chemistry=%s, config=%s)\n",
                g_chemistry == CHEM_NIMH ? "nimh" : "alkaline", g_config_path);
        pthread_t tid;
        if (pthread_create(&tid, NULL, config_watcher_thread, NULL) == 0) {
            pthread_detach(tid);
        }
    }
    pthread_mutex_unlock(&g_lock);
}

/* ---- Wrapped IVRProperties_001 ---- */

static ETrackedPropertyError props_ReadPropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                     PropertyRead_t *pBatch, uint32_t unCount) {
    IVRPropertiesObj *real = ((WrappedProperties *)self)->real;
    return real->vtable->ReadPropertyBatch(real, ulContainer, pBatch, unCount);
}

static ETrackedPropertyError props_WritePropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                      PropertyWrite_t *pBatch, uint32_t unCount) {
    IVRPropertiesObj *real = ((WrappedProperties *)self)->real;
    if (!pBatch || unCount == 0) {
        return real->vtable->WritePropertyBatch(real, ulContainer, pBatch, unCount);
    }

    bool has_battery_write = false;

    /* Pass 1: track controller identity from string properties */
    for (uint32_t i = 0; i < unCount; i++) {
        const PropertyWrite_t *e = &pBatch[i];
        if (e->writeType == PropertyWrite_Set && e->pvBuffer) {
            if (e->unTag == k_unStringPropertyTag &&
                (e->prop == Prop_ControllerType_String ||
                 e->prop == Prop_ModelNumber_String ||
                 e->prop == Prop_RenderModelName_String)) {
                if (string_indicates_frame_controller((const char *)e->pvBuffer, e->unBufferSize)) {
                    pthread_mutex_lock(&g_lock);
                    TrackedContainer *tc = find_or_add_container_locked(ulContainer);
                    if (tc) tc->kind = DEV_FRAME_CTRL;
                    pthread_mutex_unlock(&g_lock);
                }
            } else if (e->prop == Prop_DeviceBatteryPercentage_Float &&
                       e->unTag == k_unFloatPropertyTag &&
                       e->unBufferSize == sizeof(float)) {
                has_battery_write = true;
            }
        }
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
            float raw_pct = *(const float *)e->pvBuffer;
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
    IVRPropertiesObj *real = ((WrappedProperties *)self)->real;
    return real->vtable->GetPropErrorNameFromEnum(real, error);
}

static PropertyContainerHandle_t props_TrackedDeviceToPropertyContainer(void *self, TrackedDeviceIndex_t nDevice) {
    IVRPropertiesObj *real = ((WrappedProperties *)self)->real;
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
    IVRDriverContextObj *real = ((WrappedContext *)self)->real;
    void *iface = real->vtable->GetGenericInterface(real, pchInterfaceVersion, peError);
    if (iface && pchInterfaceVersion && strcmp(pchInterfaceVersion, "IVRProperties_001") == 0) {
        pthread_mutex_lock(&g_lock);
        g_wrapped_props.vtable = &g_props_vtable;
        g_wrapped_props.real = (IVRPropertiesObj *)iface;
        pthread_mutex_unlock(&g_lock);
        start_watcher_once();
        return &g_wrapped_props;
    }
    return iface;
}

static DriverHandle_t ctx_GetDriverHandle(void *self) {
    IVRDriverContextObj *real = ((WrappedContext *)self)->real;
    return real->vtable->GetDriverHandle(real);
}

static IVRDriverContextVTable g_ctx_vtable = {
    .GetGenericInterface = ctx_GetGenericInterface,
    .GetDriverHandle     = ctx_GetDriverHandle,
};

/* ---- Wrapped IServerTrackedDeviceProvider_004 ---- */

static EVRInitError provider_Init(void *self, void *pDriverContext) {
    IServerTrackedDeviceProviderObj *real = ((WrappedProvider *)self)->real;
    g_wrapped_context.vtable = &g_ctx_vtable;
    g_wrapped_context.real = (IVRDriverContextObj *)pDriverContext;
    return real->vtable->Init(real, &g_wrapped_context);
}

static void provider_Cleanup(void *self) {
    pthread_mutex_lock(&g_lock);
    g_wrapped_props.real = NULL;
    g_container_count = 0;
    pthread_mutex_unlock(&g_lock);
    IServerTrackedDeviceProviderObj *real = ((WrappedProvider *)self)->real;
    real->vtable->Cleanup(real);
}

static const char *const *provider_GetInterfaceVersions(void *self) {
    IServerTrackedDeviceProviderObj *real = ((WrappedProvider *)self)->real;
    return real->vtable->GetInterfaceVersions(real);
}

static void provider_RunFrame(void *self) {
    IServerTrackedDeviceProviderObj *real = ((WrappedProvider *)self)->real;
    real->vtable->RunFrame(real);
}

static bool provider_ShouldBlockStandbyMode(void *self) {
    IServerTrackedDeviceProviderObj *real = ((WrappedProvider *)self)->real;
    return real->vtable->ShouldBlockStandbyMode(real);
}

static void provider_EnterStandby(void *self) {
    IServerTrackedDeviceProviderObj *real = ((WrappedProvider *)self)->real;
    real->vtable->EnterStandby(real);
}

static void provider_LeaveStandby(void *self) {
    IServerTrackedDeviceProviderObj *real = ((WrappedProvider *)self)->real;
    real->vtable->LeaveStandby(real);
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
    void *obj = real_factory(pInterfaceName, pReturnCode);
    if (obj && pInterfaceName && strcmp(pInterfaceName, "IServerTrackedDeviceProvider_004") == 0) {
        g_wrapped_provider.vtable = &g_provider_vtable;
        g_wrapped_provider.real = (IServerTrackedDeviceProviderObj *)obj;
        return &g_wrapped_provider;
    }
    return obj;
}

/* ---- Dynamic linker hooks ---- */

static void *(*get_real_dlsym(void))(void *, const char *) {
    void *(*fn)(void *, const char *) = __atomic_load_n(&g_real_dlsym, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
        if (!fn) fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
        if (!fn) fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
        if (fn) __atomic_store_n(&g_real_dlsym, fn, __ATOMIC_RELEASE);
    }
    return fn;
}

static void *(*get_real_dlopen(void))(const char *, int) {
    void *(*fn)(const char *, int) = __atomic_load_n(&g_real_dlopen, __ATOMIC_ACQUIRE);
    if (!fn) {
        void *(*real_dlsym)(void *, const char *) = get_real_dlsym();
        if (real_dlsym) {
            fn = (void *(*)(const char *, int))real_dlsym(RTLD_NEXT, "dlopen");
            if (fn) __atomic_store_n(&g_real_dlopen, fn, __ATOMIC_RELEASE);
        }
    }
    return fn;
}

__attribute__((constructor))
static void frame_rechargeables_init(void) {
    (void)get_real_dlopen();
    char exe[512];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n > 0) {
        exe[n] = '\0';
        const char *base = strrchr(exe, '/');
        base = base ? base + 1 : exe;
        if (strcmp(base, "vrserver") == 0) {
            init_config_paths();
            __atomic_store_n(&g_is_vrserver, true, __ATOMIC_RELEASE);
        }
    }
}

__attribute__((visibility("default")))
void *dlopen(const char *filename, int flags) {
    void *(*real_dlopen)(const char *, int) = get_real_dlopen();
    if (!real_dlopen) return NULL;
    void *h = real_dlopen(filename, flags);
    if (__atomic_load_n(&g_is_vrserver, __ATOMIC_ACQUIRE) &&
        h && filename && ends_with(filename, "driver_cv.so")) {
        __atomic_store_n(&g_driver_cv_handle, h, __ATOMIC_RELEASE);
    }
    return h;
}

static void *resolve_rtld_next_from_caller(void *caller, const char *symbol,
                                           void *(*real_dlsym)(void *, const char *)) {
    Dl_info caller_info;
    struct link_map *caller_lm = NULL;
    if (dladdr1(caller, &caller_info, (void **)&caller_lm, RTLD_DL_LINKMAP) &&
        caller_lm && caller_lm->l_prev != NULL) {
        Dl_info self_info;
        struct link_map *self_lm = NULL;
        (void)dladdr1((void *)&resolve_rtld_next_from_caller, &self_info, (void **)&self_lm, RTLD_DL_LINKMAP);
        if (caller_lm != self_lm) {
            void *(*real_dlopen)(const char *, int) = get_real_dlopen();
            if (real_dlopen) {
                for (struct link_map *cur = caller_lm->l_next; cur != NULL; cur = cur->l_next) {
                    if (!cur->l_name || !cur->l_name[0]) continue;
                    void *h = real_dlopen(cur->l_name, RTLD_LAZY | RTLD_NOLOAD);
                    if (!h) continue;
                    void *sym = real_dlsym(h, symbol);
                    dlclose(h);
                    if (sym) return sym;
                }
                return NULL;
            }
        }
    }
    return real_dlsym(RTLD_NEXT, symbol);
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
        void *cv_handle = __atomic_load_n(&g_driver_cv_handle, __ATOMIC_ACQUIRE);
        bool is_cv = (handle != NULL && handle == cv_handle);
        if (!is_cv) {
            Dl_info info;
            if (dladdr(sym, &info) && info.dli_fname && ends_with(info.dli_fname, "driver_cv.so")) {
                is_cv = true;
            }
        }
        if (is_cv) {
            __atomic_store_n(&g_real_factory, (void *(*)(const char *, int *))sym, __ATOMIC_RELEASE);
            return (void *)wrapped_HmdDriverFactory;
        }
    }
    return sym;
}
