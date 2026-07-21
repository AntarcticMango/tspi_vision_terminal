#include "capture/camera_controls.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

typedef struct camera_control_definition {
    camera_control_id_t id;
    const char *key;
    uint32_t primary_cid;
    uint32_t fallback_cid;
} camera_control_definition_t;

#ifdef V4L2_CID_ANALOGUE_GAIN
#define CAMERA_CONTROL_GAIN_FALLBACK V4L2_CID_ANALOGUE_GAIN
#else
#define CAMERA_CONTROL_GAIN_FALLBACK 0
#endif

#ifdef V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE
#define CAMERA_CONTROL_AUTO_WB_FALLBACK \
    V4L2_CID_AUTO_N_PRESET_WHITE_BALANCE
#else
#define CAMERA_CONTROL_AUTO_WB_FALLBACK 0
#endif

static const camera_control_definition_t control_definitions[] = {
    {CAMERA_CONTROL_EXPOSURE_AUTO, "exposure_auto",
     V4L2_CID_EXPOSURE_AUTO, 0},
    {CAMERA_CONTROL_EXPOSURE, "exposure",
     V4L2_CID_EXPOSURE_ABSOLUTE, V4L2_CID_EXPOSURE},
    {CAMERA_CONTROL_AUTOGAIN, "autogain", V4L2_CID_AUTOGAIN, 0},
    {CAMERA_CONTROL_GAIN, "gain", V4L2_CID_GAIN,
     CAMERA_CONTROL_GAIN_FALLBACK},
    {CAMERA_CONTROL_AUTO_WHITE_BALANCE, "auto_white_balance",
     V4L2_CID_AUTO_WHITE_BALANCE, CAMERA_CONTROL_AUTO_WB_FALLBACK},
    {CAMERA_CONTROL_WHITE_BALANCE_TEMPERATURE, "white_balance_temperature",
     V4L2_CID_WHITE_BALANCE_TEMPERATURE, 0},
    {CAMERA_CONTROL_RED_BALANCE, "red_balance", V4L2_CID_RED_BALANCE, 0},
    {CAMERA_CONTROL_BLUE_BALANCE, "blue_balance", V4L2_CID_BLUE_BALANCE, 0},
};

static int controls_ioctl(camera_controls_t *controls,
                          unsigned long request, void *argument)
{
    int result;
    do {
        result = controls->ioctl_fn
                     ? controls->ioctl_fn(controls->ioctl_opaque, controls->fd,
                                          request, argument)
                     : ioctl(controls->fd, request, argument);
    } while (result < 0 && errno == EINTR);
    return result;
}

static int result_from_errno(int error)
{
    if (error == ERANGE) return CAMERA_CONTROL_ERROR_OUT_OF_RANGE;
    if (error == EACCES || error == EPERM) return CAMERA_CONTROL_ERROR_READ_ONLY;
    if (error == EBUSY) return CAMERA_CONTROL_ERROR_INACTIVE;
    if (error == EINVAL || error == ENOTTY) {
        return CAMERA_CONTROL_ERROR_UNSUPPORTED;
    }
    return CAMERA_CONTROL_ERROR_IO;
}

static void initialize_info(camera_control_info_t *info,
                            const camera_control_definition_t *definition)
{
    memset(info, 0, sizeof(*info));
    info->id = definition->id;
    snprintf(info->key, sizeof(info->key), "%s", definition->key);
}

static int query_menu_locked(camera_controls_t *controls,
                             camera_control_info_t *info)
{
    int64_t index;
    if (info->type != V4L2_CTRL_TYPE_MENU &&
        info->type != V4L2_CTRL_TYPE_INTEGER_MENU) {
        return CAMERA_CONTROL_OK;
    }
    for (index = info->minimum;
         index <= info->maximum &&
         info->menu_count < CAMERA_CONTROL_MENU_MAX;
         index++) {
        struct v4l2_querymenu menu;
        camera_control_menu_item_t *item;
        memset(&menu, 0, sizeof(menu));
        menu.id = info->v4l2_id;
        menu.index = (uint32_t)index;
        if (controls_ioctl(controls, VIDIOC_QUERYMENU, &menu) < 0) {
            if (errno == EINVAL) continue;
            return result_from_errno(errno);
        }
        item = &info->menu[info->menu_count++];
        item->value = info->type == V4L2_CTRL_TYPE_INTEGER_MENU
                          ? menu.value : index;
        if (info->type == V4L2_CTRL_TYPE_INTEGER_MENU) {
            snprintf(item->name, sizeof(item->name), "%lld",
                     (long long)menu.value);
        } else {
            snprintf(item->name, sizeof(item->name), "%.63s", menu.name);
        }
    }
    return CAMERA_CONTROL_OK;
}

static int read_current_locked(camera_controls_t *controls,
                               camera_control_info_t *info)
{
    struct v4l2_control control;
    memset(&control, 0, sizeof(control));
    control.id = info->v4l2_id;
    if (controls_ioctl(controls, VIDIOC_G_CTRL, &control) < 0) {
        info->current_valid = 0;
        return result_from_errno(errno);
    }
    info->current_value = control.value;
    info->current_valid = 1;
    return CAMERA_CONTROL_OK;
}

static int query_control_cid_locked(camera_controls_t *controls, uint32_t cid,
                                    camera_control_info_t *info)
{
    struct v4l2_query_ext_ctrl query;
    int result;
    memset(&query, 0, sizeof(query));
    query.id = cid;
    if (controls_ioctl(controls, VIDIOC_QUERY_EXT_CTRL, &query) == 0) {
        info->v4l2_id = cid;
        info->type = query.type;
        info->flags = query.flags;
        info->minimum = query.minimum;
        info->maximum = query.maximum;
        info->step = query.step ? query.step : 1;
        info->default_value = query.default_value;
        snprintf(info->name, sizeof(info->name), "%.63s", query.name);
    } else {
        struct v4l2_queryctrl legacy;
        int query_error = errno;
        if (query_error != EINVAL && query_error != ENOTTY) {
            return result_from_errno(query_error);
        }
        memset(&legacy, 0, sizeof(legacy));
        legacy.id = cid;
        if (controls_ioctl(controls, VIDIOC_QUERYCTRL, &legacy) < 0) {
            return result_from_errno(errno);
        }
        info->v4l2_id = cid;
        info->type = legacy.type;
        info->flags = legacy.flags;
        info->minimum = legacy.minimum;
        info->maximum = legacy.maximum;
        info->step = legacy.step > 0 ? (uint64_t)legacy.step : 1;
        info->default_value = legacy.default_value;
        snprintf(info->name, sizeof(info->name), "%.63s", legacy.name);
    }

    if (info->flags & V4L2_CTRL_FLAG_DISABLED) {
        return CAMERA_CONTROL_ERROR_UNSUPPORTED;
    }
    info->supported = 1;
    info->writable = !(info->flags & (V4L2_CTRL_FLAG_READ_ONLY |
                                      V4L2_CTRL_FLAG_INACTIVE |
                                      V4L2_CTRL_FLAG_GRABBED));
    result = query_menu_locked(controls, info);
    if (result < 0) return result;
    /* VOLATILE 控件也允许读取；失败时仍保留其能力描述。 */
    (void)read_current_locked(controls, info);
    return CAMERA_CONTROL_OK;
}

static int query_definition_locked(
    camera_controls_t *controls,
    const camera_control_definition_t *definition,
    camera_control_info_t *info)
{
    int result;
    initialize_info(info, definition);
    result = query_control_cid_locked(controls, definition->primary_cid, info);
    if (result == CAMERA_CONTROL_ERROR_UNSUPPORTED &&
        definition->fallback_cid) {
        initialize_info(info, definition);
        result = query_control_cid_locked(controls, definition->fallback_cid,
                                          info);
    }
    if (result == CAMERA_CONTROL_ERROR_UNSUPPORTED) {
        initialize_info(info, definition);
        return CAMERA_CONTROL_OK;
    }
    return result;
}

static int query_id_locked(camera_controls_t *controls, camera_control_id_t id,
                           camera_control_info_t *info)
{
    if (id < 0 || id >= CAMERA_CONTROL_COUNT) {
        return CAMERA_CONTROL_ERROR_INVALID;
    }
    return query_definition_locked(controls, &control_definitions[id], info);
}

static int validate_value(const camera_control_info_t *info, int64_t value,
                          int allow_inactive)
{
    uint64_t distance;
    if (!info->supported) return CAMERA_CONTROL_ERROR_UNSUPPORTED;
    if (info->flags & V4L2_CTRL_FLAG_READ_ONLY) {
        return CAMERA_CONTROL_ERROR_READ_ONLY;
    }
    if (!allow_inactive && info->flags & V4L2_CTRL_FLAG_INACTIVE) {
        return CAMERA_CONTROL_ERROR_INACTIVE;
    }
    if (info->flags & V4L2_CTRL_FLAG_GRABBED) {
        return CAMERA_CONTROL_ERROR_INACTIVE;
    }
    if (value < info->minimum || value > info->maximum ||
        value < INT32_MIN || value > INT32_MAX) {
        return CAMERA_CONTROL_ERROR_OUT_OF_RANGE;
    }
    distance = (uint64_t)(value - info->minimum);
    if (info->step > 1 && distance % info->step != 0) {
        return CAMERA_CONTROL_ERROR_OUT_OF_RANGE;
    }
    return CAMERA_CONTROL_OK;
}

static int set_id_locked(camera_controls_t *controls, camera_control_id_t id,
                         int64_t value)
{
    camera_control_info_t info;
    struct v4l2_control control;
    int result = query_id_locked(controls, id, &info);
    if (result < 0) return result;
    result = validate_value(&info, value, 0);
    if (result < 0) return result;
    memset(&control, 0, sizeof(control));
    control.id = info.v4l2_id;
    control.value = (int32_t)value;
    if (controls_ioctl(controls, VIDIOC_S_CTRL, &control) < 0) {
        return result_from_errno(errno);
    }
    /* 驱动是最终权威；确保设置后仍可读取该控制。 */
    result = read_current_locked(controls, &info);
    return result < 0 ? result : CAMERA_CONTROL_OK;
}

static int group_definition(camera_control_group_t group,
                            camera_control_id_t *mode_id,
                            camera_control_id_t *value_id,
                            int64_t *auto_value, int64_t *manual_value)
{
    switch (group) {
    case CAMERA_CONTROL_GROUP_EXPOSURE:
        *mode_id = CAMERA_CONTROL_EXPOSURE_AUTO;
        *value_id = CAMERA_CONTROL_EXPOSURE;
        *auto_value = V4L2_EXPOSURE_AUTO;
        *manual_value = V4L2_EXPOSURE_MANUAL;
        return 0;
    case CAMERA_CONTROL_GROUP_GAIN:
        *mode_id = CAMERA_CONTROL_AUTOGAIN;
        *value_id = CAMERA_CONTROL_GAIN;
        *auto_value = 1;
        *manual_value = 0;
        return 0;
    case CAMERA_CONTROL_GROUP_WHITE_BALANCE:
        *mode_id = CAMERA_CONTROL_AUTO_WHITE_BALANCE;
        *value_id = CAMERA_CONTROL_WHITE_BALANCE_TEMPERATURE;
        *auto_value = 1;
        *manual_value = 0;
        return 0;
    default:
        return -1;
    }
}

static int update_locked(camera_controls_t *controls,
                         const camera_control_update_t *update)
{
    camera_control_id_t mode_id;
    camera_control_id_t value_id;
    camera_control_info_t mode_info;
    camera_control_info_t red_info;
    camera_control_info_t blue_info;
    int64_t auto_value;
    int64_t manual_value;
    int64_t target_mode;
    int64_t previous_mode = 0;
    int mode_changed = 0;
    int red_blue_update = 0;
    int result;

    if (!update || (update->mode != CAMERA_CONTROL_MODE_AUTO &&
                    update->mode != CAMERA_CONTROL_MODE_MANUAL) ||
        group_definition(update->group, &mode_id, &value_id,
                         &auto_value, &manual_value) < 0) {
        return CAMERA_CONTROL_ERROR_INVALID;
    }
    if ((update->has_red_blue &&
         (update->group != CAMERA_CONTROL_GROUP_WHITE_BALANCE ||
          update->has_value)) ||
        (update->mode == CAMERA_CONTROL_MODE_AUTO &&
         (update->has_value || update->has_red_blue))) {
        return CAMERA_CONTROL_ERROR_INVALID;
    }

    /* 在切换模式前先验证静态范围，避免非法值导致自动模式被部分修改。 */
    if (update->mode == CAMERA_CONTROL_MODE_MANUAL && update->has_red_blue) {
        result = query_id_locked(controls, CAMERA_CONTROL_RED_BALANCE,
                                 &red_info);
        if (result < 0) return result;
        result = query_id_locked(controls, CAMERA_CONTROL_BLUE_BALANCE,
                                 &blue_info);
        if (result < 0) return result;
        result = validate_value(&red_info, update->red_balance, 1);
        if (result < 0) return result;
        result = validate_value(&blue_info, update->blue_balance, 1);
        if (result < 0) return result;
        red_blue_update = 1;
    } else if (update->mode == CAMERA_CONTROL_MODE_MANUAL &&
               update->has_value) {
        camera_control_info_t value_info;
        result = query_id_locked(controls, value_id, &value_info);
        if (result < 0) return result;
        result = validate_value(&value_info, update->value, 1);
        if (result < 0) return result;
    }

    result = query_id_locked(controls, mode_id, &mode_info);
    if (result < 0) return result;
    target_mode = update->mode == CAMERA_CONTROL_MODE_AUTO
                      ? auto_value : manual_value;
    if (mode_info.supported) {
        if (mode_info.current_valid) previous_mode = mode_info.current_value;
        /* 已处于目标模式时不重复写只读/固定 mode，仍允许调节手动值。 */
        if (!mode_info.current_valid || previous_mode != target_mode) {
            result = set_id_locked(controls, mode_id, target_mode);
            if (result < 0) return result;
            mode_changed = mode_info.current_valid;
        }
    } else {
        camera_control_info_t value_info;
        if (update->mode == CAMERA_CONTROL_MODE_AUTO) {
            return CAMERA_CONTROL_ERROR_UNSUPPORTED;
        }
        /* manual-only sensor 没有 mode selector，但至少必须有一类数值控件。 */
        if (!red_blue_update) {
            result = query_id_locked(controls, value_id, &value_info);
            if (result < 0) return result;
            if (!value_info.supported &&
                update->group == CAMERA_CONTROL_GROUP_WHITE_BALANCE) {
                result = query_id_locked(controls, CAMERA_CONTROL_RED_BALANCE,
                                         &red_info);
                if (result < 0) return result;
                result = query_id_locked(controls, CAMERA_CONTROL_BLUE_BALANCE,
                                         &blue_info);
                if (result < 0) return result;
                if (!red_info.supported || !blue_info.supported) {
                    return CAMERA_CONTROL_ERROR_UNSUPPORTED;
                }
            } else if (!value_info.supported) {
                return CAMERA_CONTROL_ERROR_UNSUPPORTED;
            }
        }
    }

    if (update->mode == CAMERA_CONTROL_MODE_MANUAL && red_blue_update) {
        result = set_id_locked(controls, CAMERA_CONTROL_RED_BALANCE,
                               update->red_balance);
        if (result == CAMERA_CONTROL_OK) {
            result = set_id_locked(controls, CAMERA_CONTROL_BLUE_BALANCE,
                                   update->blue_balance);
            if (result < 0 && red_info.current_valid) {
                (void)set_id_locked(controls, CAMERA_CONTROL_RED_BALANCE,
                                    red_info.current_value);
            }
        }
        if (result < 0 && mode_changed) {
            (void)set_id_locked(controls, mode_id, previous_mode);
        }
        return result;
    }

    if (update->mode == CAMERA_CONTROL_MODE_MANUAL && update->has_value) {
        result = set_id_locked(controls, value_id, update->value);
        if (result < 0 && mode_changed) {
            /* 尽力恢复切换前的自动/手动状态，原错误仍返回给调用者。 */
            (void)set_id_locked(controls, mode_id, previous_mode);
        }
        return result;
    }
    return CAMERA_CONTROL_OK;
}

int camera_controls_init_fd_with_ioctl(
    camera_controls_t *controls, int fd, int take_ownership,
    const char *device_name, camera_controls_ioctl_fn ioctl_fn,
    void *ioctl_opaque)
{
    if (!controls || fd < 0) return CAMERA_CONTROL_ERROR_INVALID;
    memset(controls, 0, sizeof(*controls));
    controls->fd = -1;
    if (pthread_mutex_init(&controls->mutex, NULL) != 0) {
        return CAMERA_CONTROL_ERROR_IO;
    }
    controls->fd = fd;
    controls->owns_fd = take_ownership ? 1 : 0;
    controls->initialized = 1;
    controls->ioctl_fn = ioctl_fn;
    controls->ioctl_opaque = ioctl_opaque;
    snprintf(controls->device_name, sizeof(controls->device_name), "%s",
             device_name && device_name[0] ? device_name : "external-fd");
    return CAMERA_CONTROL_OK;
}

int camera_controls_init_fd(camera_controls_t *controls, int fd,
                            int take_ownership, const char *device_name)
{
    return camera_controls_init_fd_with_ioctl(
        controls, fd, take_ownership, device_name, NULL, NULL);
}

int camera_controls_init(camera_controls_t *controls, const char *device_name)
{
    int fd;
    int result;
    if (!controls || !device_name || !device_name[0]) {
        return CAMERA_CONTROL_ERROR_INVALID;
    }
    fd = open(device_name, O_RDWR | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return CAMERA_CONTROL_ERROR_IO;
    result = camera_controls_init_fd(controls, fd, 1, device_name);
    if (result < 0) close(fd);
    return result;
}

void camera_controls_deinit(camera_controls_t *controls)
{
    if (!controls || !controls->initialized) return;
    pthread_mutex_lock(&controls->mutex);
    if (controls->owns_fd && controls->fd >= 0) close(controls->fd);
    controls->fd = -1;
    controls->initialized = 0;
    pthread_mutex_unlock(&controls->mutex);
    pthread_mutex_destroy(&controls->mutex);
    controls->owns_fd = 0;
}

int camera_controls_snapshot(camera_controls_t *controls,
                             camera_controls_snapshot_t *snapshot)
{
    size_t i;
    int result = CAMERA_CONTROL_OK;
    if (!controls || !controls->initialized || !snapshot) {
        return CAMERA_CONTROL_ERROR_INVALID;
    }
    memset(snapshot, 0, sizeof(*snapshot));
    pthread_mutex_lock(&controls->mutex);
    snprintf(snapshot->device_name, sizeof(snapshot->device_name), "%s",
             controls->device_name);
    snapshot->control_count = CAMERA_CONTROL_COUNT;
    for (i = 0; i < CAMERA_CONTROL_COUNT; i++) {
        result = query_definition_locked(controls, &control_definitions[i],
                                         &snapshot->controls[i]);
        if (result < 0) break;
    }
    pthread_mutex_unlock(&controls->mutex);
    return result;
}

int camera_controls_update(camera_controls_t *controls,
                           const camera_control_update_t *update)
{
    int result;
    if (!controls || !controls->initialized) {
        return CAMERA_CONTROL_ERROR_INVALID;
    }
    pthread_mutex_lock(&controls->mutex);
    result = update_locked(controls, update);
    pthread_mutex_unlock(&controls->mutex);
    return result;
}

int camera_controls_apply_profile(camera_controls_t *controls,
                                  const camera_control_profile_t *profile)
{
    camera_control_update_t update;
    int result = CAMERA_CONTROL_OK;
    if (!controls || !controls->initialized || !profile) {
        return CAMERA_CONTROL_ERROR_INVALID;
    }
    if (((profile->mask & CAMERA_CONTROL_PROFILE_EXPOSURE_MODE) &&
         profile->exposure_mode != CAMERA_CONTROL_MODE_AUTO &&
         profile->exposure_mode != CAMERA_CONTROL_MODE_MANUAL) ||
        ((profile->mask & CAMERA_CONTROL_PROFILE_GAIN_MODE) &&
         profile->gain_mode != CAMERA_CONTROL_MODE_AUTO &&
         profile->gain_mode != CAMERA_CONTROL_MODE_MANUAL) ||
        ((profile->mask & CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE) &&
         profile->white_balance_mode != CAMERA_CONTROL_MODE_AUTO &&
         profile->white_balance_mode != CAMERA_CONTROL_MODE_MANUAL) ||
        ((profile->mask & CAMERA_CONTROL_PROFILE_EXPOSURE_VALUE) &&
         (profile->mask & CAMERA_CONTROL_PROFILE_EXPOSURE_MODE) &&
         profile->exposure_mode == CAMERA_CONTROL_MODE_AUTO) ||
        ((profile->mask & CAMERA_CONTROL_PROFILE_GAIN_VALUE) &&
         (profile->mask & CAMERA_CONTROL_PROFILE_GAIN_MODE) &&
         profile->gain_mode == CAMERA_CONTROL_MODE_AUTO) ||
        ((profile->mask & (CAMERA_CONTROL_PROFILE_WHITE_BALANCE_VALUE |
                           CAMERA_CONTROL_PROFILE_RED_BALANCE |
                           CAMERA_CONTROL_PROFILE_BLUE_BALANCE)) &&
         (profile->mask & CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE) &&
         profile->white_balance_mode == CAMERA_CONTROL_MODE_AUTO) ||
        !!(profile->mask & CAMERA_CONTROL_PROFILE_RED_BALANCE) !=
            !!(profile->mask & CAMERA_CONTROL_PROFILE_BLUE_BALANCE) ||
        ((profile->mask & CAMERA_CONTROL_PROFILE_WHITE_BALANCE_VALUE) &&
         (profile->mask & CAMERA_CONTROL_PROFILE_RED_BALANCE))) {
        return CAMERA_CONTROL_ERROR_INVALID;
    }
    pthread_mutex_lock(&controls->mutex);
    if (profile->mask & (CAMERA_CONTROL_PROFILE_EXPOSURE_MODE |
                         CAMERA_CONTROL_PROFILE_EXPOSURE_VALUE)) {
        memset(&update, 0, sizeof(update));
        update.group = CAMERA_CONTROL_GROUP_EXPOSURE;
        update.mode = profile->mask & CAMERA_CONTROL_PROFILE_EXPOSURE_MODE
                          ? profile->exposure_mode
                          : CAMERA_CONTROL_MODE_MANUAL;
        update.has_value = !!(profile->mask & CAMERA_CONTROL_PROFILE_EXPOSURE_VALUE);
        update.value = profile->exposure;
        result = update_locked(controls, &update);
    }
    if (result == CAMERA_CONTROL_OK &&
        profile->mask & (CAMERA_CONTROL_PROFILE_GAIN_MODE |
                         CAMERA_CONTROL_PROFILE_GAIN_VALUE)) {
        memset(&update, 0, sizeof(update));
        update.group = CAMERA_CONTROL_GROUP_GAIN;
        update.mode = profile->mask & CAMERA_CONTROL_PROFILE_GAIN_MODE
                          ? profile->gain_mode
                          : CAMERA_CONTROL_MODE_MANUAL;
        update.has_value = !!(profile->mask & CAMERA_CONTROL_PROFILE_GAIN_VALUE);
        update.value = profile->gain;
        result = update_locked(controls, &update);
    }
    if (result == CAMERA_CONTROL_OK &&
        profile->mask & (CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE |
                         CAMERA_CONTROL_PROFILE_WHITE_BALANCE_VALUE |
                         CAMERA_CONTROL_PROFILE_RED_BALANCE |
                         CAMERA_CONTROL_PROFILE_BLUE_BALANCE)) {
        memset(&update, 0, sizeof(update));
        update.group = CAMERA_CONTROL_GROUP_WHITE_BALANCE;
        update.mode = profile->mask & CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE
                          ? profile->white_balance_mode
                          : CAMERA_CONTROL_MODE_MANUAL;
        update.has_value = !!(profile->mask &
                              CAMERA_CONTROL_PROFILE_WHITE_BALANCE_VALUE);
        update.value = profile->white_balance_temperature;
        update.has_red_blue = !!(profile->mask &
                                  CAMERA_CONTROL_PROFILE_RED_BALANCE);
        update.red_balance = profile->red_balance;
        update.blue_balance = profile->blue_balance;
        result = update_locked(controls, &update);
    }
    pthread_mutex_unlock(&controls->mutex);
    return result;
}

const camera_control_info_t *camera_controls_find(
    const camera_controls_snapshot_t *snapshot, camera_control_id_t id)
{
    if (!snapshot || id < 0 || id >= CAMERA_CONTROL_COUNT ||
        (size_t)id >= snapshot->control_count) {
        return NULL;
    }
    return &snapshot->controls[id];
}

const char *camera_control_result_string(int result)
{
    switch (result) {
    case CAMERA_CONTROL_OK: return "ok";
    case CAMERA_CONTROL_ERROR_INVALID: return "invalid_argument";
    case CAMERA_CONTROL_ERROR_UNSUPPORTED: return "unsupported";
    case CAMERA_CONTROL_ERROR_READ_ONLY: return "read_only";
    case CAMERA_CONTROL_ERROR_OUT_OF_RANGE: return "out_of_range";
    case CAMERA_CONTROL_ERROR_INACTIVE: return "inactive_or_busy";
    case CAMERA_CONTROL_ERROR_IO: return "io_error";
    default: return "unknown_error";
    }
}
