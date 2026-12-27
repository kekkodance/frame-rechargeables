#define FRAME_RECHARGEABLES_UNIT_TEST
#include "frame_rechargeables.c"

#include <assert.h>

static float g_mock_last_written = -1.0f;
static PropertyContainerHandle_t g_mock_last_container = 0;
static int g_mock_write_count = 0;
static int g_mock_cleanup_props_calls = 0;
static IVRPropertiesObj *g_driver_cached_props = NULL;

static const char *g_mock_read_ctrl_type = NULL;
static bool g_mock_read_fail_untouched = false;
static bool g_mock_bump_chem_gen_on_write = false;
static bool g_mock_reject_write = false;
static bool g_mock_reject_identity = false;

/* Valve's OpenVR ABI, independent of the driver's local declaration. */
enum { OPENVR_CONTROLLER_TYPE = 7000 };

static ETrackedPropertyError mock_ReadPropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                    PropertyRead_t *pBatch, uint32_t unCount) {
    (void)self;
    (void)ulContainer;
    if (g_mock_read_fail_untouched) {
        return 9;
    }
    for (uint32_t i = 0; i < unCount; i++) {
        if (g_mock_read_ctrl_type && pBatch[i].prop == OPENVR_CONTROLLER_TYPE && pBatch[i].pvBuffer) {
            snprintf((char *)pBatch[i].pvBuffer, pBatch[i].unBufferSize, "%s", g_mock_read_ctrl_type);
            pBatch[i].eError = 0;
        } else {
            pBatch[i].eError = 1;
        }
    }
    return 0;
}

static ETrackedPropertyError mock_WritePropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                     PropertyWrite_t *pBatch, uint32_t unCount) {
    (void)self;
    if (g_mock_reject_write) return 9;
    g_mock_write_count++;
    g_mock_last_container = ulContainer;
    for (uint32_t i = 0; i < unCount; i++) {
        pBatch[i].eError = 0;
        if (g_mock_reject_identity && pBatch[i].prop == OPENVR_CONTROLLER_TYPE) {
            pBatch[i].eError = 9;
            continue;
        }
        if (pBatch[i].prop == Prop_DeviceBatteryPercentage_Float &&
            pBatch[i].unBufferSize == sizeof(float) &&
            pBatch[i].pvBuffer) {
            g_mock_last_written = *(const float *)pBatch[i].pvBuffer;
        }
    }
    if (g_mock_bump_chem_gen_on_write) {
        g_mock_bump_chem_gen_on_write = false;
        __atomic_add_fetch(&g_chem_gen, 1, __ATOMIC_RELEASE);
    }
    return 0;
}

static const char *mock_GetPropErrorNameFromEnum(void *self, ETrackedPropertyError error) {
    (void)self;
    (void)error;
    return "OK";
}

static PropertyContainerHandle_t mock_TrackedDeviceToPropertyContainer(void *self, TrackedDeviceIndex_t nDevice) {
    (void)self;
    return (PropertyContainerHandle_t)(nDevice + 100);
}

static IVRPropertiesVTable g_mock_props_vt = {
    .ReadPropertyBatch = mock_ReadPropertyBatch,
    .WritePropertyBatch = mock_WritePropertyBatch,
    .GetPropErrorNameFromEnum = mock_GetPropErrorNameFromEnum,
    .TrackedDeviceToPropertyContainer = mock_TrackedDeviceToPropertyContainer,
};

static IVRPropertiesObj g_mock_props = { .vtable = &g_mock_props_vt };

static void *mock_GetGenericInterface(void *self, const char *pchInterfaceVersion, EVRInitError *peError) {
    (void)self;
    if (peError) *peError = 0;
    if (pchInterfaceVersion && strcmp(pchInterfaceVersion, "IVRProperties_001") == 0) {
        return &g_mock_props;
    }
    return NULL;
}

static DriverHandle_t mock_GetDriverHandle(void *self) {
    (void)self;
    return 42;
}

static IVRDriverContextVTable g_mock_ctx_vt = {
    .GetGenericInterface = mock_GetGenericInterface,
    .GetDriverHandle = mock_GetDriverHandle,
};

static IVRDriverContextObj g_mock_ctx = { .vtable = &g_mock_ctx_vt };

static EVRInitError mock_Init(void *self, void *pDriverContext) {
    (void)self;
    IVRDriverContextObj *ctx = (IVRDriverContextObj *)pDriverContext;
    EVRInitError err = 0;
    g_driver_cached_props = (IVRPropertiesObj *)ctx->vtable->GetGenericInterface(ctx, "IVRProperties_001", &err);
    assert(g_driver_cached_props != NULL);
    assert(ctx->vtable->GetDriverHandle(ctx) == 42);
    return 0;
}

static void mock_Cleanup(void *self) {
    (void)self;
    /* Verify IVRProperties_001 is still usable during driver_cv.so Cleanup() */
    if (g_driver_cached_props) {
        PropertyRead_t r;
        memset(&r, 0, sizeof(r));
        r.prop = Prop_ModelNumber_String;
        (void)g_driver_cached_props->vtable->ReadPropertyBatch(g_driver_cached_props, 100, &r, 1);
        g_mock_cleanup_props_calls++;
    }
}

static const char *const *mock_GetInterfaceVersions(void *self) { (void)self; return NULL; }
static void mock_RunFrame(void *self) { (void)self; }
static bool mock_ShouldBlockStandbyMode(void *self) { (void)self; return false; }
static void mock_EnterStandby(void *self) { (void)self; }
static void mock_LeaveStandby(void *self) { (void)self; }

static IServerTrackedDeviceProviderVTable g_mock_provider_vt = {
    .Init = mock_Init,
    .Cleanup = mock_Cleanup,
    .GetInterfaceVersions = mock_GetInterfaceVersions,
    .RunFrame = mock_RunFrame,
    .ShouldBlockStandbyMode = mock_ShouldBlockStandbyMode,
    .EnterStandby = mock_EnterStandby,
    .LeaveStandby = mock_LeaveStandby,
};

static IServerTrackedDeviceProviderObj g_mock_provider = { .vtable = &g_mock_provider_vt };

static void *mock_HmdDriverFactory(const char *pInterfaceName, int *pReturnCode) {
    if (pReturnCode) *pReturnCode = 0;
    if (pInterfaceName && strcmp(pInterfaceName, "IServerTrackedDeviceProvider_004") == 0) {
        return &g_mock_provider;
    }
    return NULL;
}

static void test_nimh_curve(void) {
    assert(fabsf(remap_alkaline_to_nimh(0.0f) - 0.01f) < 1e-6f);
    assert(fabsf(remap_alkaline_to_nimh(-0.5f) - 0.01f) < 1e-6f);
    assert(fabsf(remap_alkaline_to_nimh(0.375f) - 0.50f) < 1e-6f); /* 1250 mV -> 50% */
    assert(fabsf(remap_alkaline_to_nimh(0.625f) - 1.00f) < 1e-6f); /* 1350 mV -> 100% */
    assert(fabsf(remap_alkaline_to_nimh(1.0f) - 1.00f) < 1e-6f);
    assert(fabsf(remap_alkaline_to_nimh(1.5f) - 1.00f) < 1e-6f);
    assert(isnan(remap_alkaline_to_nimh(NAN)));

    float prev = 0.0f;
    for (int i = 0; i <= 100; i++) {
        float cur = remap_alkaline_to_nimh((float)i * 0.01f);
        assert(cur >= prev - 1e-6f);
        assert(cur >= 0.01f && cur <= 1.00f);
        prev = cur;
    }
}

static void test_helpers(void) {
    assert(RTLD_DEFAULT == NULL);
    assert(RTLD_NEXT == (void *)-1);
    assert(path_basename_eq("/opt/steamvr/drivers/cv/bin/linuxarm64/driver_cv.so", "driver_cv.so"));
    assert(path_basename_eq("driver_cv.so", "driver_cv.so"));
    assert(!path_basename_eq("/tmp/other_driver_cv.so", "driver_cv.so"));
    assert(!path_basename_eq(NULL, "driver_cv.so"));

    assert(string_indicates_frame_controller("frame_controller", 16));
    assert(string_indicates_frame_controller("Steam_Frame_Controller_L", 24));
    assert(string_indicates_frame_controller("Roy_Left", 8));
    assert(!string_indicates_frame_controller("knuckles", 8));

    init_config_paths();
    assert(g_config_dir[0] != '\0');
    assert(g_config_path[0] != '\0');
}

static void test_read_chemistry(void) {
    char tmp_path[] = "/tmp/frame_rechargeables_chem_XXXXXX";
    int fd = mkstemp(tmp_path);
    assert(fd >= 0);
    close(fd);

    snprintf(g_config_path, sizeof(g_config_path), "%s", tmp_path);

    FILE *f = fopen(tmp_path, "w");
    assert(f != NULL);
    fputs("  Alkaline \r\n", f);
    fclose(f);
    assert(read_chemistry_file() == CHEM_ALKALINE);

    f = fopen(tmp_path, "w");
    assert(f != NULL);
    fputs("alkaline_extra\n", f);
    fclose(f);
    assert(read_chemistry_file() == CHEM_NIMH);

    f = fopen(tmp_path, "w");
    assert(f != NULL);
    fputs("ni-mh\n", f);
    fclose(f);
    assert(read_chemistry_file() == CHEM_NIMH);

    unlink(tmp_path);
    assert(read_chemistry_file() == CHEM_NIMH);
}

static void test_openvr_lifecycle(void) {
    /* Prevent spawning detached inotify thread in unit test */
    g_watcher_started = true;
    g_chemistry = CHEM_NIMH;
    g_container_count = 0;

    __atomic_store_n(&g_real_factory, mock_HmdDriverFactory, __ATOMIC_RELEASE);
    int rc = 0;
    IServerTrackedDeviceProviderObj *prov =
        (IServerTrackedDeviceProviderObj *)wrapped_HmdDriverFactory("IServerTrackedDeviceProvider_004", &rc);
    assert(prov != NULL);
    assert(prov->vtable->Init(prov, &g_mock_ctx) == 0);
    assert(g_driver_cached_props != NULL);

    /* Identify container 101 as Steam Frame controller and write 37.5% raw (1250 mV) */
    const char ctrl_type[] = "frame_controller";
    float raw_pct = 0.375f;
    PropertyWrite_t batch[2];
    memset(batch, 0, sizeof(batch));
    batch[0].prop = OPENVR_CONTROLLER_TYPE;
    batch[0].writeType = PropertyWrite_Set;
    batch[0].pvBuffer = (void *)ctrl_type;
    batch[0].unBufferSize = (uint32_t)sizeof(ctrl_type);
    batch[0].unTag = k_unStringPropertyTag;
    batch[1].prop = Prop_DeviceBatteryPercentage_Float;
    batch[1].writeType = PropertyWrite_Set;
    batch[1].pvBuffer = &raw_pct;
    batch[1].unBufferSize = sizeof(float);
    batch[1].unTag = k_unFloatPropertyTag;

    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 101, batch, 2) == 0);
    assert(fabsf(g_mock_last_written - 0.50f) < 1e-6f);
    assert(fabsf(raw_pct - 0.375f) < 1e-6f); /* caller buffer must not be mutated */

    /* Switch to alkaline and drain replay on the driver RunFrame thread */
    g_chemistry = CHEM_ALKALINE;
    __atomic_store_n(&g_replay_needed, true, __ATOMIC_RELEASE);
    prov->vtable->RunFrame(prov);
    assert(g_mock_write_count == 2);
    assert(g_mock_last_container == 101);
    assert(fabsf(g_mock_last_written - 0.375f) < 1e-6f);
    /* Subsequent RunFrame with no chemistry change must not replay again */
    prov->vtable->RunFrame(prov);
    assert(g_mock_write_count == 2);

    /* A rejected write leaves the last accepted sample available for replay. */
    float rejected = 0.625f;
    PropertyWrite_t rejected_batch = batch[1];
    rejected_batch.pvBuffer = &rejected;
    g_mock_reject_write = true;
    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 101, &rejected_batch, 1) == 9);
    g_mock_reject_write = false;
    __atomic_store_n(&g_replay_needed, true, __ATOMIC_RELEASE);
    prov->vtable->RunFrame(prov);
    assert(fabsf(g_mock_last_written - 0.375f) < 1e-6f);

    /* A successful erase must not be undone by the next chemistry toggle. */
    PropertyWrite_t erase = { .prop = Prop_DeviceBatteryPercentage_Float, .writeType = 1 };
    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 101, &erase, 1) == 0);
    int writes_after_erase = g_mock_write_count;
    __atomic_store_n(&g_replay_needed, true, __ATOMIC_RELEASE);
    prov->vtable->RunFrame(prov);
    assert(g_mock_write_count == writes_after_erase);

    /* Query unknown container via ReadPropertyBatch and verify heap batch path (unCount > 16) */
    g_chemistry = CHEM_NIMH;
    g_mock_read_ctrl_type = "Steam_Frame_Controller";
    PropertyWrite_t big_batch[20];
    float raw_big = 0.625f; /* 1350 mV -> 100% */
    memset(big_batch, 0, sizeof(big_batch));
    big_batch[19].prop = Prop_DeviceBatteryPercentage_Float;
    big_batch[19].writeType = PropertyWrite_Set;
    big_batch[19].pvBuffer = &raw_big;
    big_batch[19].unBufferSize = sizeof(float);
    big_batch[19].unTag = k_unFloatPropertyTag;
    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 202, big_batch, 20) == 0);
    assert(fabsf(g_mock_last_written - 1.00f) < 1e-6f);
    assert(fabsf(raw_big - 0.625f) < 1e-6f);

    /* Non-frame controller must pass through unmodified */
    g_mock_read_ctrl_type = "knuckles";
    float raw_other = 0.375f;
    PropertyWrite_t other_batch;
    memset(&other_batch, 0, sizeof(other_batch));
    other_batch.prop = Prop_DeviceBatteryPercentage_Float;
    other_batch.writeType = PropertyWrite_Set;
    other_batch.pvBuffer = &raw_other;
    other_batch.unBufferSize = sizeof(float);
    other_batch.unTag = k_unFloatPropertyTag;
    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 303, &other_batch, 1) == 0);
    assert(fabsf(g_mock_last_written - 0.375f) < 1e-6f);
    g_mock_read_ctrl_type = NULL;

    /* A rejected identity must not remap a non-Frame container's accepted sample. */
    g_mock_reject_identity = true;
    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 303, batch, 2) == 0);
    assert(batch[0].eError == 9 && batch[1].eError == 0);
    assert(fabsf(g_mock_last_written - 0.375f) < 1e-6f);
    g_mock_reject_identity = false;

    /* Batch-level ReadPropertyBatch failure leaving entries untouched must yield DEV_UNKNOWN, not DEV_OTHER */
    g_mock_read_fail_untouched = true;
    assert(query_container_kind(&g_mock_props, 404) == DEV_UNKNOWN);
    g_mock_read_fail_untouched = false;

    /* Reusing container 101 for a non-Frame device must clear DEV_FRAME_CTRL and cached battery
     * even while vrserver's pre-write property store still reports "frame_controller". */
    g_chemistry = CHEM_NIMH;
    g_mock_read_ctrl_type = "frame_controller";
    const char other_ctrl[] = "knuckles";
    float raw_reused = 0.375f;
    PropertyWrite_t reuse_batch[2];
    memset(reuse_batch, 0, sizeof(reuse_batch));
    reuse_batch[0].prop = OPENVR_CONTROLLER_TYPE;
    reuse_batch[0].writeType = PropertyWrite_Set;
    reuse_batch[0].pvBuffer = (void *)other_ctrl;
    reuse_batch[0].unBufferSize = (uint32_t)sizeof(other_ctrl);
    reuse_batch[0].unTag = k_unStringPropertyTag;
    reuse_batch[1].prop = Prop_DeviceBatteryPercentage_Float;
    reuse_batch[1].writeType = PropertyWrite_Set;
    reuse_batch[1].pvBuffer = &raw_reused;
    reuse_batch[1].unBufferSize = sizeof(float);
    reuse_batch[1].unTag = k_unFloatPropertyTag;
    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 101, reuse_batch, 2) == 0);
    assert(fabsf(g_mock_last_written - 0.375f) < 1e-6f);
    g_mock_read_ctrl_type = NULL;

    /* Restore container 101 as Frame controller and verify mid-write chemistry race schedules replay */
    __atomic_store_n(&g_replay_needed, false, __ATOMIC_RELEASE);
    g_mock_bump_chem_gen_on_write = true;
    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 101, batch, 2) == 0);
    assert(fabsf(g_mock_last_written - 0.50f) < 1e-6f);
    assert(__atomic_load_n(&g_replay_needed, __ATOMIC_ACQUIRE) == true);
    __atomic_store_n(&g_replay_needed, false, __ATOMIC_RELEASE);

    /* Fill container table past MAX_CONTAINERS and verify DEV_FRAME_CTRL entries survive */
    pthread_mutex_lock(&g_lock);
    for (int i = 0; i < MAX_CONTAINERS + 10; i++) {
        TrackedContainer *tc = find_or_add_container_locked((PropertyContainerHandle_t)(1000 + i));
        assert(tc != NULL);
        tc->kind = DEV_OTHER;
    }
    TrackedContainer *kept = find_or_add_container_locked(101);
    assert(kept != NULL && kept->kind == DEV_FRAME_CTRL);
    pthread_mutex_unlock(&g_lock);

    /* Cleanup must keep IVRProperties_001 alive during driver Cleanup(), then clear safely */
    g_mock_cleanup_props_calls = 0;
    prov->vtable->Cleanup(prov);
    assert(g_mock_cleanup_props_calls == 1);

    /* Post-cleanup calls must fail gracefully without NULL dereference */
    assert(g_driver_cached_props->vtable->WritePropertyBatch(g_driver_cached_props, 101, batch, 2) != 0);
    assert(g_driver_cached_props->vtable->TrackedDeviceToPropertyContainer(g_driver_cached_props, 0) == 0);
}

int main(void) {
    test_nimh_curve();
    test_helpers();
    test_read_chemistry();
    test_openvr_lifecycle();
    printf("driver unit tests passed\n");
    return 0;
}
