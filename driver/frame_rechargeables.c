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
    Prop_ControllerType_String         = 7000,
};

enum {
    k_unFloatPropertyTag  = 1,
    k_unBoolPropertyTag   = 4,
    k_unStringPropertyTag = 5,
};

enum {
    PropertyWrite_Set = 0,
    PropertyWrite_Erase = 1,
    PropertyWrite_SetError = 2,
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
__attribute__((visibility("hidden"), used))
void *(*g_real_dlsym)(void *, const char *) = NULL;
#endif
static void *(*g_real_factory)(const char *, int *) = NULL;

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
/* Keep the accepted sample and any replay in the same order as OpenVR writes. */
static pthread_mutex_t g_write_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_replay_needed = false;
static BatteryChemistry g_chemistry = CHEM_NIMH;
static uint64_t g_chem_gen = 0;
static char g_config_dir[512];
static char g_config_path[576];
static bool g_watcher_started = false;

static TrackedContainer g_containers[MAX_CONTAINERS];
static int g_container_count = 0;
static int g_evict_cursor = 0;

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
    FILE *f = fopen(g_config_path, "re");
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
    TrackedContainer *tc = &g_containers[g_evict_cursor];
    g_evict_cursor = (g_evict_cursor + 1) % MAX_CONTAINERS;
    memset(tc, 0, sizeof(*tc));
    tc->container = c;
    tc->kind = DEV_UNKNOWN;
    return tc;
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

static void publish_battery(IVRPropertiesObj *props, PropertyContainerHandle_t container, float value) {
    PropertyWrite_t write = {
        .prop = Prop_DeviceBatteryPercentage_Float,
        .writeType = PropertyWrite_Set,
        .pvBuffer = &value,
        .unBufferSize = sizeof(value),
        .unTag = k_unFloatPropertyTag,
    };
    props->vtable->WritePropertyBatch(props, container, &write, 1);
}

static void replay_all_frame_controllers(void) {
    typedef struct {
        PropertyContainerHandle_t container;
        float value;
    } PendingWrite;

    PendingWrite pending[MAX_CONTAINERS];
    int pending_count = 0;
    IVRPropertiesObj *real_props = NULL;

    pthread_mutex_lock(&g_write_lock);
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

    for (int i = 0; i < pending_count; i++) {
        publish_battery(real_props, pending[i].container, pending[i].value);
    }
    pthread_mutex_unlock(&g_write_lock);
}

static void sync_chemistry_from_disk(void) {
    BatteryChemistry next = read_chemistry_file();
    bool changed = false;
    pthread_mutex_lock(&g_lock);
    if (next != g_chemistry) {
        g_chemistry = next;
        __atomic_add_fetch(&g_chem_gen, 1, __ATOMIC_RELEASE);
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
        IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM | IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF;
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

static bool is_battery_sample(const PropertyWrite_t *e) {
    return e->prop == Prop_DeviceBatteryPercentage_Float && e->writeType == PropertyWrite_Set &&
           e->unTag == k_unFloatPropertyTag && e->unBufferSize == sizeof(float) && e->pvBuffer;
}

static bool is_controller_identity(ETrackedDeviceProperty prop) {
    return prop == Prop_ControllerType_String || prop == Prop_ModelNumber_String ||
           prop == Prop_RenderModelName_String;
}

static DeviceKind batch_identity(const PropertyWrite_t *batch, uint32_t count, bool accepted_only) {
    DeviceKind controller_type = DEV_UNKNOWN;
    bool model_matches = false;
    for (uint32_t i = 0; i < count; i++) {
        const PropertyWrite_t *e = &batch[i];
        if ((accepted_only && e->eError != 0) || !is_controller_identity(e->prop) ||
            e->writeType != PropertyWrite_Set || e->unTag != k_unStringPropertyTag ||
            !e->pvBuffer || e->unBufferSize == 0 || !((const char *)e->pvBuffer)[0]) {
            continue;
        }
        bool matches = string_indicates_frame_controller(e->pvBuffer, e->unBufferSize);
        if (e->prop == Prop_ControllerType_String) {
            controller_type = matches ? DEV_FRAME_CTRL : DEV_OTHER;
        } else if (matches) {
            model_matches = true;
        }
    }
    return model_matches ? DEV_FRAME_CTRL : controller_type;
}

/* g_write_lock covers the call and the resulting cache update. */
static ETrackedPropertyError write_battery_batch(IVRPropertiesObj *real, PropertyContainerHandle_t container,
                                                  PropertyWrite_t *batch, uint32_t count) {
    pthread_mutex_lock(&g_lock);
    TrackedContainer *tc = find_or_add_container_locked(container);
    DeviceKind previous_kind = tc->kind;
    BatteryChemistry chem = g_chemistry;
    uint64_t chem_gen = __atomic_load_n(&g_chem_gen, __ATOMIC_ACQUIRE);
    pthread_mutex_unlock(&g_lock);

    DeviceKind kind = batch_identity(batch, count, false);
    DeviceKind stored_kind = previous_kind;
    if (kind == DEV_UNKNOWN) {
        if (stored_kind == DEV_UNKNOWN) {
            stored_kind = query_container_kind(real, container);
        }
        kind = stored_kind;
    }

    PropertyWrite_t stack_batch[16];
    float stack_floats[16];
    PropertyWrite_t *out = stack_batch;
    float *converted = stack_floats;
    if (count > 16) {
        out = malloc(count * sizeof(*out));
        converted = malloc(count * sizeof(*converted));
        if (!out || !converted) {
            free(out);
            free(converted);
            pthread_mutex_lock(&g_lock);
            tc->has_battery = false;
            tc->kind = DEV_UNKNOWN;
            pthread_mutex_unlock(&g_lock);
            return real->vtable->WritePropertyBatch(real, container, batch, count);
        }
    }
    memcpy(out, batch, count * sizeof(*out));
    for (uint32_t i = 0; i < count; i++) {
        /* A failed batch may leave entry results untouched. */
        out[i].eError = 1;
        if (kind == DEV_FRAME_CTRL && chem == CHEM_NIMH && is_battery_sample(&batch[i])) {
            float raw;
            memcpy(&raw, batch[i].pvBuffer, sizeof(raw));
            converted[i] = remap_alkaline_to_nimh(raw);
            out[i].pvBuffer = &converted[i];
        }
    }
    ETrackedPropertyError result = real->vtable->WritePropertyBatch(real, container, out, count);

    DeviceKind accepted_kind = batch_identity(out, count, true);
    if (accepted_kind == DEV_UNKNOWN) {
        accepted_kind = stored_kind;
        for (uint32_t i = 0; i < count; i++) {
            if (out[i].eError == 0 && is_controller_identity(out[i].prop)) {
                accepted_kind = query_container_kind(real, container);
                break;
            }
        }
    }

    pthread_mutex_lock(&g_lock);
    tc->kind = accepted_kind;
    if (accepted_kind != DEV_FRAME_CTRL || previous_kind == DEV_OTHER) {
        tc->has_battery = false;
    }
    bool accepted_sample = false;
    float accepted_raw = 0.0f;
    for (uint32_t i = 0; i < count; i++) {
        batch[i].eError = out[i].eError;
        if (out[i].eError != 0 || batch[i].prop != Prop_DeviceBatteryPercentage_Float) continue;
        if (batch[i].writeType == PropertyWrite_Erase || batch[i].writeType == PropertyWrite_SetError) {
            tc->has_battery = false;
            accepted_sample = false;
        } else if (is_battery_sample(&batch[i])) {
            memcpy(&accepted_raw, batch[i].pvBuffer, sizeof(accepted_raw));
            if (accepted_kind == DEV_FRAME_CTRL) {
                tc->last_raw_pct = accepted_raw;
                tc->has_battery = true;
            }
            accepted_sample = true;
        }
    }
    pthread_mutex_unlock(&g_lock);

    if (accepted_sample) {
        if (accepted_kind == DEV_FRAME_CTRL && (kind != accepted_kind ||
            __atomic_load_n(&g_chem_gen, __ATOMIC_ACQUIRE) != chem_gen)) {
            __atomic_store_n(&g_replay_needed, true, __ATOMIC_RELEASE);
        } else if (kind == DEV_FRAME_CTRL && accepted_kind != DEV_FRAME_CTRL && chem == CHEM_NIMH) {
            /* The same-batch identity failed, but the battery property was accepted. */
            publish_battery(real, container, accepted_raw);
        }
    }
    if (out != stack_batch) {
        free(out);
        free(converted);
    }
    return result;
}

static ETrackedPropertyError props_WritePropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                      PropertyWrite_t *pBatch, uint32_t unCount) {
    pthread_mutex_lock(&g_write_lock);
    IVRPropertiesObj *real = __atomic_load_n(&((WrappedProperties *)self)->real, __ATOMIC_ACQUIRE);
    ETrackedPropertyError result = 1;
    if (real) {
        bool relevant = false;
        for (uint32_t i = 0; pBatch && i < unCount; i++) {
            if (pBatch[i].prop == Prop_DeviceBatteryPercentage_Float || is_controller_identity(pBatch[i].prop)) {
                relevant = true;
                break;
            }
        }
        result = relevant ? write_battery_batch(real, ulContainer, pBatch, unCount)
                          : real->vtable->WritePropertyBatch(real, ulContainer, pBatch, unCount);
    }
    pthread_mutex_unlock(&g_write_lock);
    return result;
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

    pthread_mutex_lock(&g_write_lock);
    pthread_mutex_lock(&g_lock);
    __atomic_store_n(&g_wrapped_props.real, NULL, __ATOMIC_RELEASE);
    __atomic_store_n(&g_wrapped_context.real, NULL, __ATOMIC_RELEASE);
    g_container_count = 0;
    g_evict_cursor = 0;
    pthread_mutex_unlock(&g_lock);
    pthread_mutex_unlock(&g_write_lock);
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

__attribute__((visibility("hidden"), used, noinline))
void *(*get_real_dlsym(void))(void *, const char *) {
    void *(*fn)(void *, const char *) = __atomic_load_n(&g_real_dlsym, __ATOMIC_ACQUIRE);
    if (!fn) {
        bool missed = false;
        fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.34");
        if (!fn) {
            missed = true;
            fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.17");
        }
        if (!fn) {
            missed = true;
            fn = (void *(*)(void *, const char *))dlvsym(RTLD_NEXT, "dlsym", "GLIBC_2.2.5");
        }
        if (fn) {
            if (missed) {
                (void)dlerror();
            }
            __atomic_store_n(&g_real_dlsym, fn, __ATOMIC_RELEASE);
        }
    }
    return fn;
}

__attribute__((visibility("hidden"), used, noinline))
void *dlsym_non_next(void *handle, const char *symbol) {
    void *(*real_dlsym)(void *, const char *) = get_real_dlsym();
    if (!real_dlsym) return NULL;
    void *sym = real_dlsym(handle, symbol);
    if (__atomic_load_n(&g_is_vrserver, __ATOMIC_ACQUIRE) &&
        sym && symbol && strcmp(symbol, "HmdDriverFactory") == 0) {
        Dl_info info;
        if (dladdr(sym, &info) && info.dli_fname && path_basename_eq(info.dli_fname, "driver_cv.so")) {
            __atomic_store_n(&g_real_factory, (void *(*)(const char *, int *))sym, __ATOMIC_RELEASE);
            return (void *)wrapped_HmdDriverFactory;
        }
    }
    return sym;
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

/*
 * Tail-call trampoline for dlsym(RTLD_DEFAULT / RTLD_NEXT, symbol).
 * By preserving the original return address register (x30 on aarch64, [rsp] on
 * x86_64) and branching directly to glibc's real dlsym, glibc resolves both
 * RTLD_DEFAULT (NULL) and RTLD_NEXT (-1) in the caller's exact link-map scope
 * (RTLD_LOCAL, RTLD_GLOBAL, DT_NEEDED, multi-hop LD_PRELOAD, dlmopen, IFUNCs,
 * and dlerror()) natively. Exported under both legacy (GLIBC_2.17 / GLIBC_2.2.5)
 * and current (GLIBC_2.34) symbol versions so vrserver and upstream dlvsym
 * interposers both resolve cleanly.
 */
#if defined(__aarch64__)
__asm__(
    ".pushsection .text.dlsym,\"ax\",@progbits\n"
    ".align 2\n"
    ".globl dlsym_v217\n"
    ".globl dlsym_v234\n"
    ".type dlsym_trampoline, %function\n"
    ".type dlsym_v217, %function\n"
    ".type dlsym_v234, %function\n"
    "dlsym_trampoline:\n"
    "dlsym_v217:\n"
    "dlsym_v234:\n"
    "    hint #34\n"
    "    cbz  x0, .Ldlsym_passthrough\n"
    "    cmn  x0, #1\n"
    "    b.eq .Ldlsym_passthrough\n"
    "    b    dlsym_non_next\n"
    ".Ldlsym_passthrough:\n"
    "    adrp x16, g_real_dlsym\n"
    "    add  x16, x16, :lo12:g_real_dlsym\n"
    "    ldar x16, [x16]\n"
    "    cbz  x16, .Ldlsym_passthrough_cold\n"
    "    br   x16\n"
    ".Ldlsym_passthrough_cold:\n"
    "    stp  x29, x30, [sp, #-32]!\n"
    "    mov  x29, sp\n"
    "    stp  x0, x1, [sp, #16]\n"
    "    bl   get_real_dlsym\n"
    "    mov  x16, x0\n"
    "    ldp  x0, x1, [sp, #16]\n"
    "    ldp  x29, x30, [sp], #32\n"
    "    cbz  x16, .Ldlsym_passthrough_null\n"
    "    br   x16\n"
    ".Ldlsym_passthrough_null:\n"
    "    mov  x0, #0\n"
    "    ret\n"
    ".size dlsym_trampoline, .-dlsym_trampoline\n"
    ".size dlsym_v217, .-dlsym_v217\n"
    ".size dlsym_v234, .-dlsym_v234\n"
    ".symver dlsym_v217, dlsym@GLIBC_2.17\n"
    ".symver dlsym_v234, dlsym@@GLIBC_2.34\n"
    ".popsection\n"
);
#elif defined(__x86_64__)
__asm__(
    ".pushsection .text.dlsym,\"ax\",@progbits\n"
    ".align 16\n"
    ".globl dlsym_v225\n"
    ".globl dlsym_v234\n"
    ".type dlsym_trampoline, @function\n"
    ".type dlsym_v225, @function\n"
    ".type dlsym_v234, @function\n"
    "dlsym_trampoline:\n"
    "dlsym_v225:\n"
    "dlsym_v234:\n"
    "    endbr64\n"
    "    testq %rdi, %rdi\n"
    "    jz   .Ldlsym_passthrough\n"
    "    cmpq $-1, %rdi\n"
    "    je   .Ldlsym_passthrough\n"
    "    jmp  dlsym_non_next\n"
    ".Ldlsym_passthrough:\n"
    "    movq g_real_dlsym(%rip), %rax\n"
    "    testq %rax, %rax\n"
    "    jz   .Ldlsym_passthrough_cold\n"
    "    jmp  *%rax\n"
    ".Ldlsym_passthrough_cold:\n"
    "    pushq %rdi\n"
    "    pushq %rsi\n"
    "    subq $8, %rsp\n"
    "    call get_real_dlsym\n"
    "    addq $8, %rsp\n"
    "    popq %rsi\n"
    "    popq %rdi\n"
    "    testq %rax, %rax\n"
    "    jz   .Ldlsym_passthrough_null\n"
    "    jmp  *%rax\n"
    ".Ldlsym_passthrough_null:\n"
    "    xorl %eax, %eax\n"
    "    ret\n"
    ".size dlsym_trampoline, .-dlsym_trampoline\n"
    ".size dlsym_v225, .-dlsym_v225\n"
    ".size dlsym_v234, .-dlsym_v234\n"
    ".symver dlsym_v225, dlsym@GLIBC_2.2.5\n"
    ".symver dlsym_v234, dlsym@@GLIBC_2.34\n"
    ".popsection\n"
);
#else
#error "Unsupported architecture for RTLD_NEXT tail-call trampoline"
#endif

#endif /* FRAME_RECHARGEABLES_UNIT_TEST */
