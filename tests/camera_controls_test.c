#include "capture/camera_controls.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define FAKE_CONTROL_MAX 12
#define FAKE_SET_MAX 32

typedef struct fake_control {
    uint32_t id;
    uint32_t type;
    int64_t minimum;
    int64_t maximum;
    uint64_t step;
    int64_t default_value;
    int32_t current;
    uint32_t flags;
    int fail_set;
    char name[32];
} fake_control_t;

typedef struct fake_set_call {
    uint32_t id;
    int32_t value;
} fake_set_call_t;

typedef struct fake_v4l2 {
    fake_control_t controls[FAKE_CONTROL_MAX];
    size_t count;
    fake_set_call_t sets[FAKE_SET_MAX];
    size_t set_count;
    unsigned long interrupt_request;
    int interrupted;
} fake_v4l2_t;

static fake_control_t *fake_find(fake_v4l2_t *fake, uint32_t id)
{
    for (size_t i = 0; i < fake->count; i++) {
        if (fake->controls[i].id == id) return &fake->controls[i];
    }
    return NULL;
}

static uint32_t dynamic_flags(fake_v4l2_t *fake, fake_control_t *control)
{
    fake_control_t *mode;
    uint32_t flags = control->flags;
    if (control->id == V4L2_CID_EXPOSURE_ABSOLUTE ||
        control->id == V4L2_CID_EXPOSURE) {
        mode = fake_find(fake, V4L2_CID_EXPOSURE_AUTO);
        if (mode && mode->current != V4L2_EXPOSURE_MANUAL) {
            flags |= V4L2_CTRL_FLAG_INACTIVE;
        }
    } else if (control->id == V4L2_CID_GAIN
#ifdef V4L2_CID_ANALOGUE_GAIN
               || control->id == V4L2_CID_ANALOGUE_GAIN
#endif
    ) {
        mode = fake_find(fake, V4L2_CID_AUTOGAIN);
        if (mode && mode->current) flags |= V4L2_CTRL_FLAG_INACTIVE;
    } else if (control->id == V4L2_CID_WHITE_BALANCE_TEMPERATURE ||
               control->id == V4L2_CID_RED_BALANCE ||
               control->id == V4L2_CID_BLUE_BALANCE) {
        mode = fake_find(fake, V4L2_CID_AUTO_WHITE_BALANCE);
        if (mode && mode->current) flags |= V4L2_CTRL_FLAG_INACTIVE;
    }
    return flags;
}

static int fake_ioctl(void *opaque, int fd, unsigned long request,
                      void *argument)
{
    fake_v4l2_t *fake = opaque;
    fake_control_t *control;
    (void)fd;
    if (fake->interrupt_request == request && !fake->interrupted) {
        fake->interrupted = 1;
        errno = EINTR;
        return -1;
    }
    if (request == VIDIOC_QUERY_EXT_CTRL) {
        struct v4l2_query_ext_ctrl *query = argument;
        control = fake_find(fake, query->id);
        if (!control) {
            errno = EINVAL;
            return -1;
        }
        query->type = control->type;
        query->minimum = control->minimum;
        query->maximum = control->maximum;
        query->step = control->step;
        query->default_value = control->default_value;
        query->flags = dynamic_flags(fake, control);
        snprintf((char *)query->name, sizeof(query->name), "%s", control->name);
        return 0;
    }
    if (request == VIDIOC_QUERYCTRL) {
        struct v4l2_queryctrl *query = argument;
        control = fake_find(fake, query->id);
        if (!control) {
            errno = EINVAL;
            return -1;
        }
        query->type = control->type;
        query->minimum = (int32_t)control->minimum;
        query->maximum = (int32_t)control->maximum;
        query->step = (int32_t)control->step;
        query->default_value = (int32_t)control->default_value;
        query->flags = dynamic_flags(fake, control);
        snprintf((char *)query->name, sizeof(query->name), "%s", control->name);
        return 0;
    }
    if (request == VIDIOC_QUERYMENU) {
        struct v4l2_querymenu *menu = argument;
        if (menu->id != V4L2_CID_EXPOSURE_AUTO || menu->index > 1) {
            errno = EINVAL;
            return -1;
        }
        snprintf((char *)menu->name, sizeof(menu->name), "%s",
                 menu->index == V4L2_EXPOSURE_AUTO ? "Auto" : "Manual");
        return 0;
    }
    if (request == VIDIOC_G_CTRL) {
        struct v4l2_control *value = argument;
        control = fake_find(fake, value->id);
        if (!control) {
            errno = EINVAL;
            return -1;
        }
        value->value = control->current;
        return 0;
    }
    if (request == VIDIOC_S_CTRL) {
        struct v4l2_control *value = argument;
        uint64_t distance;
        control = fake_find(fake, value->id);
        if (!control) {
            errno = EINVAL;
            return -1;
        }
        if (control->fail_set) {
            errno = EIO;
            return -1;
        }
        if (dynamic_flags(fake, control) & V4L2_CTRL_FLAG_INACTIVE) {
            errno = EBUSY;
            return -1;
        }
        if (value->value < control->minimum || value->value > control->maximum) {
            errno = ERANGE;
            return -1;
        }
        distance = (uint64_t)((int64_t)value->value - control->minimum);
        if (control->step > 1 && distance % control->step != 0) {
            errno = ERANGE;
            return -1;
        }
        assert(fake->set_count < FAKE_SET_MAX);
        fake->sets[fake->set_count].id = value->id;
        fake->sets[fake->set_count].value = value->value;
        fake->set_count++;
        control->current = value->value;
        return 0;
    }
    errno = ENOTTY;
    return -1;
}

static void add_control(fake_v4l2_t *fake, uint32_t id, uint32_t type,
                        int64_t minimum, int64_t maximum, uint64_t step,
                        int64_t default_value, int32_t current,
                        const char *name)
{
    fake_control_t *control;
    assert(fake->count < FAKE_CONTROL_MAX);
    control = &fake->controls[fake->count++];
    memset(control, 0, sizeof(*control));
    control->id = id;
    control->type = type;
    control->minimum = minimum;
    control->maximum = maximum;
    control->step = step;
    control->default_value = default_value;
    control->current = current;
    snprintf(control->name, sizeof(control->name), "%s", name);
}

static void prepare_driver(fake_v4l2_t *fake)
{
    memset(fake, 0, sizeof(*fake));
    add_control(fake, V4L2_CID_EXPOSURE_AUTO, V4L2_CTRL_TYPE_MENU,
                V4L2_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL, 1,
                V4L2_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO, "Exposure Mode");
    add_control(fake, V4L2_CID_EXPOSURE_ABSOLUTE, V4L2_CTRL_TYPE_INTEGER,
                10, 1000, 10, 100, 100, "Exposure");
    add_control(fake, V4L2_CID_AUTOGAIN, V4L2_CTRL_TYPE_BOOLEAN,
                0, 1, 1, 1, 1, "Auto Gain");
    add_control(fake, V4L2_CID_GAIN, V4L2_CTRL_TYPE_INTEGER,
                0, 255, 1, 32, 32, "Gain");
    add_control(fake, V4L2_CID_AUTO_WHITE_BALANCE, V4L2_CTRL_TYPE_BOOLEAN,
                0, 1, 1, 1, 1, "Auto White Balance");
    add_control(fake, V4L2_CID_WHITE_BALANCE_TEMPERATURE,
                V4L2_CTRL_TYPE_INTEGER, 2800, 6500, 100, 4500, 4500,
                "White Balance Temperature");
    add_control(fake, V4L2_CID_RED_BALANCE, V4L2_CTRL_TYPE_INTEGER,
                0, 255, 1, 128, 128, "Red Balance");
    add_control(fake, V4L2_CID_BLUE_BALANCE, V4L2_CTRL_TYPE_INTEGER,
                0, 255, 1, 128, 128, "Blue Balance");
}

static void assert_set(const fake_v4l2_t *fake, size_t index,
                       uint32_t id, int32_t value)
{
    assert(index < fake->set_count);
    assert(fake->sets[index].id == id);
    assert(fake->sets[index].value == value);
}

static void test_snapshot_and_updates(void)
{
    fake_v4l2_t fake;
    camera_controls_t controls = CAMERA_CONTROLS_INITIALIZER;
    camera_controls_snapshot_t snapshot;
    camera_control_update_t update;
    const camera_control_info_t *info;

    prepare_driver(&fake);
    assert(camera_controls_init_fd_with_ioctl(
               &controls, 42, 0, "mock-sensor", fake_ioctl, &fake) == 0);
    assert(camera_controls_snapshot(&controls, &snapshot) == 0);
    assert(strcmp(snapshot.device_name, "mock-sensor") == 0);
    assert(snapshot.control_count == CAMERA_CONTROL_COUNT);
    info = camera_controls_find(&snapshot, CAMERA_CONTROL_EXPOSURE_AUTO);
    assert(info && info->supported && info->menu_count == 2);
    assert(info->current_value == V4L2_EXPOSURE_AUTO);
    info = camera_controls_find(&snapshot, CAMERA_CONTROL_EXPOSURE);
    assert(info && info->supported && !info->writable);
    assert(info->minimum == 10 && info->maximum == 1000 && info->step == 10);
    assert(camera_controls_find(&snapshot, CAMERA_CONTROL_RED_BALANCE)->supported);

    fake.set_count = 0;
    update = (camera_control_update_t){
        .group = CAMERA_CONTROL_GROUP_EXPOSURE,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
        .has_value = 1,
        .value = 200,
    };
    assert(camera_controls_update(&controls, &update) == 0);
    assert(fake.set_count == 2);
    assert_set(&fake, 0, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL);
    assert_set(&fake, 1, V4L2_CID_EXPOSURE_ABSOLUTE, 200);

    fake.set_count = 0;
    update.value = 205;
    assert(camera_controls_update(&controls, &update) ==
           CAMERA_CONTROL_ERROR_OUT_OF_RANGE);
    assert(fake.set_count == 0);

    fake.set_count = 0;
    update.mode = CAMERA_CONTROL_MODE_AUTO;
    update.has_value = 0;
    assert(camera_controls_update(&controls, &update) == 0);
    assert(fake.set_count == 1);
    assert_set(&fake, 0, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO);

    fake.set_count = 0;
    update = (camera_control_update_t){
        .group = CAMERA_CONTROL_GROUP_GAIN,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
        .has_value = 1,
        .value = 64,
    };
    assert(camera_controls_update(&controls, &update) == 0);
    assert(fake.set_count == 2);
    assert_set(&fake, 0, V4L2_CID_AUTOGAIN, 0);
    assert_set(&fake, 1, V4L2_CID_GAIN, 64);

    fake.set_count = 0;
    update = (camera_control_update_t){
        .group = CAMERA_CONTROL_GROUP_WHITE_BALANCE,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
        .has_value = 1,
        .value = 5000,
    };
    assert(camera_controls_update(&controls, &update) == 0);
    assert(fake.set_count == 2);
    assert_set(&fake, 0, V4L2_CID_AUTO_WHITE_BALANCE, 0);
    assert_set(&fake, 1, V4L2_CID_WHITE_BALANCE_TEMPERATURE, 5000);

    fake.set_count = 0;
    update = (camera_control_update_t){
        .group = CAMERA_CONTROL_GROUP_WHITE_BALANCE,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
        .has_red_blue = 1,
        .red_balance = 140,
        .blue_balance = 150,
    };
    assert(camera_controls_update(&controls, &update) == 0);
    assert(fake.set_count == 2);
    assert_set(&fake, 0, V4L2_CID_RED_BALANCE, 140);
    assert_set(&fake, 1, V4L2_CID_BLUE_BALANCE, 150);

    camera_controls_deinit(&controls);
}

static void test_restore_mode_and_profile(void)
{
    fake_v4l2_t fake;
    camera_controls_t controls = CAMERA_CONTROLS_INITIALIZER;
    camera_control_update_t update;
    camera_control_profile_t profile;
    fake_control_t *exposure;

    prepare_driver(&fake);
    assert(camera_controls_init_fd_with_ioctl(
               &controls, 43, 0, "mock-profile", fake_ioctl, &fake) == 0);
    exposure = fake_find(&fake, V4L2_CID_EXPOSURE_ABSOLUTE);
    assert(exposure != NULL);
    exposure->fail_set = 1;
    update = (camera_control_update_t){
        .group = CAMERA_CONTROL_GROUP_EXPOSURE,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
        .has_value = 1,
        .value = 200,
    };
    assert(camera_controls_update(&controls, &update) == CAMERA_CONTROL_ERROR_IO);
    assert(fake.set_count == 2);
    assert_set(&fake, 0, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL);
    assert_set(&fake, 1, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_AUTO);
    exposure->fail_set = 0;

    memset(&profile, 0, sizeof(profile));
    profile.mask = CAMERA_CONTROL_PROFILE_EXPOSURE_MODE |
                   CAMERA_CONTROL_PROFILE_EXPOSURE_VALUE |
                   CAMERA_CONTROL_PROFILE_GAIN_MODE |
                   CAMERA_CONTROL_PROFILE_GAIN_VALUE |
                   CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE |
                   CAMERA_CONTROL_PROFILE_RED_BALANCE |
                   CAMERA_CONTROL_PROFILE_BLUE_BALANCE;
    profile.exposure_mode = CAMERA_CONTROL_MODE_MANUAL;
    profile.exposure = 300;
    profile.gain_mode = CAMERA_CONTROL_MODE_MANUAL;
    profile.gain = 80;
    profile.white_balance_mode = CAMERA_CONTROL_MODE_MANUAL;
    profile.red_balance = 130;
    profile.blue_balance = 135;
    fake.set_count = 0;
    assert(camera_controls_apply_profile(&controls, &profile) == 0);
    assert(fake.set_count == 7);
    assert_set(&fake, 0, V4L2_CID_EXPOSURE_AUTO, V4L2_EXPOSURE_MANUAL);
    assert_set(&fake, 1, V4L2_CID_EXPOSURE_ABSOLUTE, 300);
    assert_set(&fake, 2, V4L2_CID_AUTOGAIN, 0);
    assert_set(&fake, 3, V4L2_CID_GAIN, 80);
    assert_set(&fake, 4, V4L2_CID_AUTO_WHITE_BALANCE, 0);
    assert_set(&fake, 5, V4L2_CID_RED_BALANCE, 130);
    assert_set(&fake, 6, V4L2_CID_BLUE_BALANCE, 135);
    camera_controls_deinit(&controls);
}

static void test_fixed_manual_mode(void)
{
    fake_v4l2_t fake;
    camera_controls_t controls = CAMERA_CONTROLS_INITIALIZER;
    camera_control_update_t update = {
        .group = CAMERA_CONTROL_GROUP_EXPOSURE,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
        .has_value = 1,
        .value = 250,
    };
    fake_control_t *mode;

    prepare_driver(&fake);
    mode = fake_find(&fake, V4L2_CID_EXPOSURE_AUTO);
    assert(mode != NULL);
    mode->current = V4L2_EXPOSURE_MANUAL;
    mode->flags = V4L2_CTRL_FLAG_READ_ONLY;
    assert(camera_controls_init_fd_with_ioctl(
               &controls, 48, 0, "mock-fixed-manual", fake_ioctl, &fake) == 0);
    assert(camera_controls_update(&controls, &update) == 0);
    assert(fake.set_count == 1);
    assert_set(&fake, 0, V4L2_CID_EXPOSURE_ABSOLUTE, 250);
    camera_controls_deinit(&controls);
}

static void test_legacy_fallback_and_eintr(void)
{
    fake_v4l2_t fake;
    camera_controls_t controls = CAMERA_CONTROLS_INITIALIZER;
    camera_controls_snapshot_t snapshot;
    fake_control_t *absolute;

    prepare_driver(&fake);
    absolute = fake_find(&fake, V4L2_CID_EXPOSURE_ABSOLUTE);
    assert(absolute != NULL);
    *absolute = fake.controls[fake.count - 1];
    fake.count--;
    add_control(&fake, V4L2_CID_EXPOSURE, V4L2_CTRL_TYPE_INTEGER,
                1, 100, 1, 20, 20, "Legacy Exposure");
    fake.interrupt_request = VIDIOC_QUERY_EXT_CTRL;
    assert(camera_controls_init_fd_with_ioctl(
               &controls, 44, 0, "mock-legacy", fake_ioctl, &fake) == 0);
    assert(camera_controls_snapshot(&controls, &snapshot) == 0);
    assert(fake.interrupted == 1);
    assert(camera_controls_find(&snapshot, CAMERA_CONTROL_EXPOSURE)->v4l2_id ==
           V4L2_CID_EXPOSURE);
    camera_controls_deinit(&controls);
}

#ifdef V4L2_CID_ANALOGUE_GAIN
static void test_sensor_analogue_gain_fallback(void)
{
    fake_v4l2_t fake;
    camera_controls_t controls = CAMERA_CONTROLS_INITIALIZER;
    camera_controls_snapshot_t snapshot;
    camera_control_update_t update;
    fake_control_t *gain;
    fake_control_t *autogain;

    prepare_driver(&fake);
    gain = fake_find(&fake, V4L2_CID_GAIN);
    assert(gain != NULL);
    *gain = fake.controls[fake.count - 1];
    fake.count--;
    autogain = fake_find(&fake, V4L2_CID_AUTOGAIN);
    assert(autogain != NULL);
    *autogain = fake.controls[fake.count - 1];
    fake.count--;
    add_control(&fake, V4L2_CID_ANALOGUE_GAIN, V4L2_CTRL_TYPE_INTEGER,
                0, 240, 1, 16, 16, "Analogue Gain");
    assert(camera_controls_init_fd_with_ioctl(
               &controls, 45, 0, "mock-raw-sensor", fake_ioctl, &fake) == 0);
    assert(camera_controls_snapshot(&controls, &snapshot) == 0);
    assert(camera_controls_find(&snapshot, CAMERA_CONTROL_GAIN)->v4l2_id ==
           V4L2_CID_ANALOGUE_GAIN);
    update = (camera_control_update_t){
        .group = CAMERA_CONTROL_GROUP_GAIN,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
        .has_value = 1,
        .value = 48,
    };
    assert(camera_controls_update(&controls, &update) == 0);
    assert(fake.set_count == 1);
    assert_set(&fake, 0, V4L2_CID_ANALOGUE_GAIN, 48);
    camera_controls_deinit(&controls);
}
#endif

static void test_manual_only_and_value_only_profile(void)
{
    fake_v4l2_t fake;
    camera_controls_t controls = CAMERA_CONTROLS_INITIALIZER;
    camera_control_update_t update = {
        .group = CAMERA_CONTROL_GROUP_EXPOSURE,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
    };
    camera_control_profile_t profile;

    memset(&fake, 0, sizeof(fake));
    assert(camera_controls_init_fd_with_ioctl(
               &controls, 46, 0, "mock-empty", fake_ioctl, &fake) == 0);
    assert(camera_controls_update(&controls, &update) ==
           CAMERA_CONTROL_ERROR_UNSUPPORTED);
    camera_controls_deinit(&controls);

    memset(&fake, 0, sizeof(fake));
    add_control(&fake, V4L2_CID_EXPOSURE, V4L2_CTRL_TYPE_INTEGER,
                1, 100, 1, 20, 20, "Manual Exposure");
    assert(camera_controls_init_fd_with_ioctl(
               &controls, 47, 0, "mock-manual-only", fake_ioctl, &fake) == 0);
    assert(camera_controls_update(&controls, &update) == 0);
    memset(&profile, 0, sizeof(profile));
    profile.mask = CAMERA_CONTROL_PROFILE_EXPOSURE_VALUE;
    profile.exposure = 30;
    assert(camera_controls_apply_profile(&controls, &profile) == 0);
    assert(fake.set_count == 1);
    assert_set(&fake, 0, V4L2_CID_EXPOSURE, 30);
    camera_controls_deinit(&controls);
}

#ifdef V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE
static void test_white_balance_preset_fallback(void)
{
    fake_v4l2_t fake;
    camera_controls_t controls = CAMERA_CONTROLS_INITIALIZER;
    camera_controls_snapshot_t snapshot;
    camera_control_update_t update;
    fake_control_t *auto_wb;

    prepare_driver(&fake);
    auto_wb = fake_find(&fake, V4L2_CID_AUTO_WHITE_BALANCE);
    assert(auto_wb != NULL);
    *auto_wb = fake.controls[fake.count - 1];
    fake.count--;
    add_control(&fake, V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE,
                V4L2_CTRL_TYPE_MENU, V4L2_WHITE_BALANCE_MANUAL,
                V4L2_WHITE_BALANCE_AUTO, 1, V4L2_WHITE_BALANCE_AUTO,
                V4L2_WHITE_BALANCE_AUTO, "White Balance Preset");
    assert(camera_controls_init_fd_with_ioctl(
               &controls, 49, 0, "mock-wb-preset", fake_ioctl, &fake) == 0);
    assert(camera_controls_snapshot(&controls, &snapshot) == 0);
    assert(camera_controls_find(
               &snapshot, CAMERA_CONTROL_AUTO_WHITE_BALANCE)->v4l2_id ==
           V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE);
    update = (camera_control_update_t){
        .group = CAMERA_CONTROL_GROUP_WHITE_BALANCE,
        .mode = CAMERA_CONTROL_MODE_MANUAL,
    };
    assert(camera_controls_update(&controls, &update) == 0);
    assert_set(&fake, 0, V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE,
               V4L2_WHITE_BALANCE_MANUAL);
    update.mode = CAMERA_CONTROL_MODE_AUTO;
    assert(camera_controls_update(&controls, &update) == 0);
    assert_set(&fake, 1, V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE,
               V4L2_WHITE_BALANCE_AUTO);
    camera_controls_deinit(&controls);
}
#endif

int main(void)
{
    test_snapshot_and_updates();
    test_restore_mode_and_profile();
    test_fixed_manual_mode();
    test_legacy_fallback_and_eintr();
#ifdef V4L2_CID_ANALOGUE_GAIN
    test_sensor_analogue_gain_fallback();
#endif
    test_manual_only_and_value_only_profile();
#ifdef V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE
    test_white_balance_preset_fallback();
#endif
    puts("camera_controls_test: PASS");
    return 0;
}
