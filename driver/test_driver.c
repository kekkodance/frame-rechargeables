#define FRAME_RECHARGEABLES_UNIT_TEST
#include "frame_rechargeables.c"

#include <assert.h>

static float g_mock_last_written = -1.0f;
static PropertyContainerHandle_t g_mock_last_container = 0;
static int g_mock_write_count = 0;
static int g_mock_cleanup_props_calls = 0;
static IVRPropertiesObj *g_driver_cached_props = NULL;

static ETrackedPropertyError mock_ReadPropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                    PropertyRead_t *pBatch, uint32_t unCount) {
    (void)self;
    (void)ulContainer;
    for (uint32_t i = 0; i < unCount; i++) {
        pBatch[i].eError = 1;
    }
    return 1;
}

static ETrackedPropertyError mock_WritePropertyBatch(void *self, PropertyContainerHandle_t ulContainer,
                                                     PropertyWrite_t *pBatch, uint32_t unCount) {
    (void)self;
    g_mock_write_count++;
    g_mock_last_container = ulContainer;
    for (uint32_t i = 0; i < unCount; i++) {
        pBatch[i].eError = 0;
        if (pBatch[i].prop == Prop_DeviceBatteryPercentage_Float &&
            pBatch[i].unBufferSize == sizeof(float) &&
            pBatch[i].pvBuffer) {
            g_mock_last_written = *(const float *)pBatch[i].pvBuffer;
        }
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
    fputs("  Alkaline \n", f);
    fclose(f);
    assert(read_chemistry_file() == CHEM_ALKALINE);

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
    batch[0].prop = Prop_ControllerType_String;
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

    /* Switch to alkaline and replay */
    g_chemistry = CHEM_ALKALINE;
    replay_all_frame_controllers();
    assert(g_mock_write_count == 2);
    assert(g_mock_last_container == 101);
    assert(fabsf(g_mock_last_written - 0.375f) < 1e-6f);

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
