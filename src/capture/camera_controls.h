#ifndef CAMERA_CONTROLS_H
#define CAMERA_CONTROLS_H

#include <linux/videodev2.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define CAMERA_CONTROLS_DEVICE_NAME_MAX 256
#define CAMERA_CONTROL_KEY_MAX 32
#define CAMERA_CONTROL_NAME_MAX 64
#define CAMERA_CONTROL_MENU_MAX 16
#define CAMERA_CONTROL_MENU_NAME_MAX 64

/*
 * camera_controls 独立拥有 sensor/control node，不依赖采集队列或具体码流。
 * 默认可打开与采集相同的 /dev/videoX，也可以指向 /dev/v4l-subdevX。
 */

typedef enum camera_control_id {
    CAMERA_CONTROL_EXPOSURE_AUTO = 0,
    CAMERA_CONTROL_EXPOSURE,
    CAMERA_CONTROL_AUTOGAIN,
    CAMERA_CONTROL_GAIN,
    CAMERA_CONTROL_AUTO_WHITE_BALANCE,
    CAMERA_CONTROL_WHITE_BALANCE_TEMPERATURE,
    CAMERA_CONTROL_RED_BALANCE,
    CAMERA_CONTROL_BLUE_BALANCE,
    CAMERA_CONTROL_COUNT
} camera_control_id_t;

typedef enum camera_control_group {
    CAMERA_CONTROL_GROUP_EXPOSURE = 0,
    CAMERA_CONTROL_GROUP_GAIN,
    CAMERA_CONTROL_GROUP_WHITE_BALANCE
} camera_control_group_t;

typedef enum camera_control_mode {
    CAMERA_CONTROL_MODE_AUTO = 0,
    CAMERA_CONTROL_MODE_MANUAL = 1
} camera_control_mode_t;

typedef enum camera_control_result {
    CAMERA_CONTROL_OK = 0,
    CAMERA_CONTROL_ERROR_INVALID = -1,
    CAMERA_CONTROL_ERROR_UNSUPPORTED = -2,
    CAMERA_CONTROL_ERROR_READ_ONLY = -3,
    CAMERA_CONTROL_ERROR_OUT_OF_RANGE = -4,
    CAMERA_CONTROL_ERROR_INACTIVE = -5,
    CAMERA_CONTROL_ERROR_IO = -6
} camera_control_result_t;

typedef struct camera_control_menu_item {
    int64_t value;
    char name[CAMERA_CONTROL_MENU_NAME_MAX];
} camera_control_menu_item_t;

typedef struct camera_control_info {
    camera_control_id_t id;
    uint32_t v4l2_id;
    uint32_t type;
    uint32_t flags;
    int supported;
    int writable;
    int current_valid;
    int64_t minimum;
    int64_t maximum;
    uint64_t step;
    int64_t default_value;
    int64_t current_value;
    size_t menu_count;
    camera_control_menu_item_t menu[CAMERA_CONTROL_MENU_MAX];
    char key[CAMERA_CONTROL_KEY_MAX];
    char name[CAMERA_CONTROL_NAME_MAX];
} camera_control_info_t;

typedef struct camera_controls_snapshot {
    char device_name[CAMERA_CONTROLS_DEVICE_NAME_MAX];
    size_t control_count;
    camera_control_info_t controls[CAMERA_CONTROL_COUNT];
} camera_controls_snapshot_t;

typedef struct camera_control_update {
    camera_control_group_t group;
    camera_control_mode_t mode;
    int has_value;
    int64_t value;
    int has_red_blue;
    int64_t red_balance;
    int64_t blue_balance;
} camera_control_update_t;

#define CAMERA_CONTROL_PROFILE_EXPOSURE_MODE (1U << 0)
#define CAMERA_CONTROL_PROFILE_EXPOSURE_VALUE (1U << 1)
#define CAMERA_CONTROL_PROFILE_GAIN_MODE (1U << 2)
#define CAMERA_CONTROL_PROFILE_GAIN_VALUE (1U << 3)
#define CAMERA_CONTROL_PROFILE_WHITE_BALANCE_MODE (1U << 4)
#define CAMERA_CONTROL_PROFILE_WHITE_BALANCE_VALUE (1U << 5)
#define CAMERA_CONTROL_PROFILE_RED_BALANCE (1U << 6)
#define CAMERA_CONTROL_PROFILE_BLUE_BALANCE (1U << 7)

typedef struct camera_control_profile {
    uint32_t mask;
    camera_control_mode_t exposure_mode;
    int64_t exposure;
    camera_control_mode_t gain_mode;
    int64_t gain;
    camera_control_mode_t white_balance_mode;
    int64_t white_balance_temperature;
    int64_t red_balance;
    int64_t blue_balance;
} camera_control_profile_t;

typedef int (*camera_controls_ioctl_fn)(void *opaque, int fd,
                                        unsigned long request,
                                        void *argument);

typedef struct camera_controls {
    int fd;
    int owns_fd;
    int initialized;
    pthread_mutex_t mutex;
    camera_controls_ioctl_fn ioctl_fn;
    void *ioctl_opaque;
    char device_name[CAMERA_CONTROLS_DEVICE_NAME_MAX];
} camera_controls_t;

#define CAMERA_CONTROLS_INITIALIZER \
    { .fd = -1, .owns_fd = 0, .initialized = 0 }

/* 打开并独立拥有一个 V4L2 video/subdev 控制节点。 */
int camera_controls_init(camera_controls_t *controls, const char *device_name);

/*
 * 使用调用者提供的 fd，主要用于集成特殊驱动和无硬件测试。
 * take_ownership 非零时由 camera_controls_deinit 关闭 fd。
 */
int camera_controls_init_fd(camera_controls_t *controls, int fd,
                            int take_ownership, const char *device_name);

/* 带 ioctl 注入的 fd 初始化入口，供无硬件测试或特殊代理驱动使用。 */
int camera_controls_init_fd_with_ioctl(
    camera_controls_t *controls, int fd, int take_ownership,
    const char *device_name, camera_controls_ioctl_fn ioctl_fn,
    void *ioctl_opaque);

void camera_controls_deinit(camera_controls_t *controls);

/* 查询白名单控制项的驱动能力、范围、菜单和当前值。 */
int camera_controls_snapshot(camera_controls_t *controls,
                             camera_controls_snapshot_t *snapshot);

/* 设置曝光、增益或白平衡组；手动模式会先关闭相应自动控制。 */
int camera_controls_update(camera_controls_t *controls,
                           const camera_control_update_t *update);

/* 按掩码应用启动配置；未在 mask 中出现的控制保持驱动默认值。 */
int camera_controls_apply_profile(camera_controls_t *controls,
                                  const camera_control_profile_t *profile);

const camera_control_info_t *camera_controls_find(
    const camera_controls_snapshot_t *snapshot, camera_control_id_t id);
const char *camera_control_result_string(int result);

#endif
