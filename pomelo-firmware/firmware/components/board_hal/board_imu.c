//! QMI8658 六轴 IMU：板子朝哪边，这一层负责说清楚。
//!
//! 芯片在共享 I2C 总线（GPIO14 SCL / GPIO15 SDA）上，地址 0x6B，和触摸、PMIC、RTC 同一条线。
//! 这一层只做三件事：上电配置、读加速度、读角速度 —— 至于「哪个方向算正」是上面的事，
//! 因为那取决于屏幕怎么装的，而屏幕的装法和芯片的丝印之间没有必然关系。
//!
//! 配置成 **±4 g / 128 Hz**、**±512 dps / 128 Hz**。加速度量程选 ±4 g 是因为这一层要判的
//! 是重力方向（最大也就 1 g），4 g 留的余量够摔一下；角速度留着是为了以后的摇一摇、翻转
//! 手势，128 Hz 对人和对手都不算慢，功耗也在几百微安这个量级。
//!
//! 读数是**连续 6 个字节**一次读完的，靠 CTRL1 的地址自增位。分三次读也行，但那样三个轴
//! 不一定来自同一个采样点 —— 判方向时这不致命，判运动时就是错的，索性一次读完。

#include "board_hal.h"
#include <math.h>
#include "nvs.h"
#include "nvs_flash.h"
#include "driver/i2c_master.h"
#include "bsp/esp32_s3_touch_amoled_2_16.h"
#include "esp_log.h"

static const char *TAG = "board_imu";

#define QMI8658_I2C_ADDR 0x6B

#define REG_WHO_AM_I 0x00
#define REG_CTRL1 0x02
#define REG_CTRL2 0x03
#define REG_CTRL3 0x04
#define REG_CTRL5 0x06
#define REG_CTRL7 0x08
#define REG_AX_L 0x35
#define REG_GX_L 0x3B
#define REG_TEMP_L 0x51

/// 自增地址 + 小端（bit7 = 0），这样一次 `read(0x35, 6)` 就是 AX/AY/AZ。
#define CTRL1_ADDR_AUTO_INC 0x40

/// 加速度：±4 g（aFS = 1）| 128 Hz（aODR = 3）。
#define CTRL2_ACCEL_4G_128HZ 0x13

/// 角速度：±512 dps（gFS = 4）| 128 Hz（gODR = 3）。
#define CTRL3_GYRO_512DPS_128HZ 0x43

/// 加速度 ±4 g 时，1 g = 8192 LSB。
#define ACCEL_LSB_PER_G 8192.0f

/// 角速度 ±512 dps 时，1 dps = 64 LSB（65536 / 1024）。
#define GYRO_LSB_PER_DPS 64.0f

static i2c_master_dev_handle_t s_imu_dev = NULL;

/* 标定偏移：这台机器的装配决定了「哪个轴朝下算正立」。猜过两次都是错的，所以改成让用户
 * 摆一次：把盒子放在想当正立的位置，说一声，这里记下当时的档位，反推出一个偏移存进 NVS。
 * 之后四档整体跟着平移，不用再改代码。 */
#define ORIENT_NVS_NAMESPACE "hivebox"
#define ORIENT_NVS_KEY "orient_zero"

static int s_zero_offset = 0;
static bool s_zero_loaded = false;

static void orient_offset_load(void);
static void orient_offset_save(void);

static bool s_imu_ready = false;

static esp_err_t imu_write_reg(uint8_t reg, uint8_t value)
{
    uint8_t buffer[2] = {reg, value};
    return i2c_master_transmit(s_imu_dev, buffer, sizeof(buffer), 1000);
}

static esp_err_t imu_read_regs(uint8_t reg, uint8_t *out, size_t length)
{
    return i2c_master_transmit_receive(s_imu_dev, &reg, 1, out, length, 1000);
}

esp_err_t hal_imu_init(void)
{
    if (s_imu_dev != NULL) {
        return ESP_OK;
    }

    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    if (bus == NULL) {
        // 板上那条共享总线还没人建过：按 BSP 的引脚建一条，后面 RTC/触摸会复用它。
        if (bsp_i2c_init() != ESP_OK) {
            return ESP_ERR_INVALID_STATE;
        }
        bus = bsp_i2c_get_handle();
    }

    if (bus == NULL) {
        ESP_LOGW(TAG, "没有可用的 I2C 总线，IMU 跳过");
        return ESP_ERR_INVALID_STATE;
    }

    i2c_device_config_t dev_cfg = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = QMI8658_I2C_ADDR,
        .scl_speed_hz = 400000,
    };

    esp_err_t ret = i2c_master_bus_add_device(bus, &dev_cfg, &s_imu_dev);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "QMI8658 挂不上总线: %s", esp_err_to_name(ret));
        s_imu_dev = NULL;
        return ret;
    }

    uint8_t who = 0;
    ret = imu_read_regs(REG_WHO_AM_I, &who, 1);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "读 WHO_AM_I 失败: %s", esp_err_to_name(ret));
        // 读不到就说明这块板上没有它，或者不在这个地址：不当成致命错误。
        i2c_master_bus_rm_device(s_imu_dev);
        s_imu_dev = NULL;
        return ret;
    }

    if (who != 0x05) {
        ESP_LOGW(TAG, "WHO_AM_I = 0x%02X，不是 QMI8658（应为 0x05）", who);
        i2c_master_bus_rm_device(s_imu_dev);
        s_imu_dev = NULL;
        return ESP_ERR_NOT_FOUND;
    }

    imu_write_reg(REG_CTRL1, CTRL1_ADDR_AUTO_INC);
    // 低通滤波跟着 ODR 走：判方向要的是重力，不是手上的抖动。
    imu_write_reg(REG_CTRL5, 0x00);
    imu_write_reg(REG_CTRL2, CTRL2_ACCEL_4G_128HZ);
    imu_write_reg(REG_CTRL3, CTRL3_GYRO_512DPS_128HZ);
    imu_write_reg(REG_CTRL7, 0x03); // aEN | gEN
    vTaskDelay(pdMS_TO_TICKS(20));

    s_imu_ready = true;
    orient_offset_load();
    ESP_LOGI(TAG, "QMI8658 在线（WHO_AM_I=0x%02X，±4g/±512dps @128Hz）", who);
    return ESP_OK;
}

esp_err_t hal_imu_read_accel(float *x_g, float *y_g, float *z_g)
{
    if (!s_imu_ready || s_imu_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t raw[6];
    esp_err_t ret = imu_read_regs(REG_AX_L, raw, sizeof(raw));
    if (ret != ESP_OK) {
        return ret;
    }

    // 小端：低字节在前。
    int16_t ax = (int16_t)((raw[1] << 8) | raw[0]);
    int16_t ay = (int16_t)((raw[3] << 8) | raw[2]);
    int16_t az = (int16_t)((raw[5] << 8) | raw[4]);

    if (x_g) {
        *x_g = (float)ax / ACCEL_LSB_PER_G;
    }
    if (y_g) {
        *y_g = (float)ay / ACCEL_LSB_PER_G;
    }
    if (z_g) {
        *z_g = (float)az / ACCEL_LSB_PER_G;
    }

    return ESP_OK;
}

esp_err_t hal_imu_read_gyro(float *x_dps, float *y_dps, float *z_dps)
{
    if (!s_imu_ready || s_imu_dev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t raw[6];
    esp_err_t ret = imu_read_regs(REG_GX_L, raw, sizeof(raw));
    if (ret != ESP_OK) {
        return ret;
    }

    int16_t gx = (int16_t)((raw[1] << 8) | raw[0]);
    int16_t gy = (int16_t)((raw[3] << 8) | raw[2]);
    int16_t gz = (int16_t)((raw[5] << 8) | raw[4]);

    if (x_dps) {
        *x_dps = (float)gx / GYRO_LSB_PER_DPS;
    }
    if (y_dps) {
        *y_dps = (float)gy / GYRO_LSB_PER_DPS;
    }
    if (z_dps) {
        *z_dps = (float)gz / GYRO_LSB_PER_DPS;
    }

    return ESP_OK;
}

bool hal_imu_present(void)
{
    return s_imu_ready;
}

// =============================================================================
// 自动转向
// =============================================================================
//
// 一块板子上，芯片的 x/y/z 和屏幕的上/下/左/右之间没有印在丝印上的对应关系：那是**装配**
// 决定的事，换一批板子甚至换一个外壳就可能变。所以这张表是标定出来的，唯一要量的是
// 「盒子正常立着时，重力压在哪个轴上、朝哪边」，其余三档按顺时针 90° 递进。具体见
// `quarter_from_accel` 上面那张表。
//
// 触摸做反变换用的是同一个档位，所以标定只改这一处，两边一起对。

/// 一档对应 90°，0 是出厂方向。
///
/// 这张表是**标定**出来的，不是推出来的：装配决定了芯片的 x/y/z 和屏幕的上/下/左/右怎么对应，
/// 换一批板子、换一个外壳都可能变。所以每次只标一个数 —— 「盒子正常立着时，重力压在哪个轴上、
/// 朝哪边」—— 其余三档就是这一档的顺时针 90° 递进。
///
///    重力方向      档位
///    +y           0     ← 实测：这台机器正常立着时重力压在 +y 上
///    +x           1
///    -y           2
///    -x           3
///
/// 这张表改过两次：先是按 -x = 正立推的（结果整圈向左 90°），又把整圈挪了一档（变成向下
/// 180°）。两次都错在「哪一面算正立」上 —— 这是装配决定的，代码里推不出来，只能对着屏幕看。
/// 现在这一版是照着实测症状定的：正常立着时重力是 +y，那一档不给任何旋转。
///
/// 现场要再调的话有两条路：`rotate up` 把当前姿势直接标定成立（存 NVS，优先于这张表）；
/// 或者整圈再挪一档，改的只有下面两行的数字。
static int quarter_from_accel(float x, float y, float z)
{
    const float ax = fabsf(x);
    const float ay = fabsf(y);
    const float az = fabsf(z);

    // 平放在桌上：重力压在 z 上。这时「哪边是上」取决于人是站着还是趴着看，没有答案，
    // 就保持现状 —— 盒子平放时不自己转，是这个功能该有的样子。
    if (az > ax && az > ay) {
        return -1;
    }

    // 斜着 45° 的时候两个轴一样大，读数会在两档之间来回跳：靠调用方那边的「连续三次」滞回
    // 消化掉，这里只负责给一个干净的四选一。
    if (ax < 0.5f && ay < 0.5f) {
        return -1;
    }

    if (ax >= ay) {
        return (x < 0.0f) ? 3 : 1;
    }

    return (y > 0.0f) ? 0 : 2;
}

/// 把标定偏移算进去的档位；-1 表示「现在是平放的，没意见」。
static int current_quarter(float x, float y, float z)
{
    const int raw = quarter_from_accel(x, y, z);
    if (raw < 0) {
        return -1;
    }

    return (raw + s_zero_offset) & 3;
}

/// 手动 `rotate` 之后关掉自动转向：人是想锁一个方向，不是想跟传感器抢。
static volatile bool s_autorotate = true;

static void autorotate_task(void *arg)
{
    (void)arg;

    int current = hal_display_get_rotation();
    int candidate = current;
    int hits = 0;
    bool settled = false;

    ESP_LOGW(TAG, "自动转向任务在跑，起始档位 %d", current);

    while (1) {
        float x = 0.0f, y = 0.0f, z = 0.0f;

        if (s_autorotate && hal_imu_read_accel(&x, &y, &z) == ESP_OK) {
            const int quarter = current_quarter(x, y, z);

            /* 每一次判定都留一行。屏幕没转的时候，日志里有没有这一行，直接区分了「没判出来」
             * 和「判出来了但面板没照做」—— 不写这一行，两种原因在设备上长得一模一样。 */
            if (quarter >= 0 && quarter != current) {
                ESP_LOGW(TAG, "判定 a=(%+.2f,%+.2f,%+.2f) -> 档位 %d（当前 %d）", x, y, z, quarter, current);
            }

            if (quarter >= 0) {
                if (!settled) {
                    // 开机后第一个有效采样直接生效：没必要先画 600 ms 的横屏再转正。
                    if (hal_display_set_rotation(quarter) == ESP_OK) {
                        current = quarter;
                    }
                    settled = true;
                } else if (quarter != current) {
                    if (quarter == candidate) {
                        hits++;
                    } else {
                        candidate = quarter;
                        hits = 1;
                    }

                    // 连续三次（600 ms）都是同一档才动：手上的一次抖动、放下的那一下冲击，
                    // 都不该让整个界面翻过来。
                    if (hits >= 3) {
                        if (hal_display_set_rotation(quarter) == ESP_OK) {
                            current = quarter;
                        }
                        hits = 0;
                    }
                } else {
                    candidate = current;
                    hits = 0;
                }
            }
        }

        vTaskDelay(pdMS_TO_TICKS(200));
    }
}

void hal_imu_start_autorotate(void)
{
    if (!s_imu_ready) {
        ESP_LOGW(TAG, "IMU 不在线，自动转向不启动");
        return;
    }

    // 3 KB 栈：这个任务只做四次浮点读和一次寄存器写。
    if (xTaskCreate(autorotate_task, "imu_orient", 2560, NULL, 2, NULL) != pdPASS) {
        ESP_LOGW(TAG, "自动转向任务创建失败");
        return;
    }

    ESP_LOGI(TAG, "自动转向已启动（200 ms 采样，600 ms 滞回）");
}


void hal_imu_set_autorotate(bool enabled)
{
    s_autorotate = enabled;
    ESP_LOGW(TAG, "自动转向: %s", enabled ? "开" : "关");
}

static void orient_offset_load(void)
{
    if (s_zero_loaded) {
        return;
    }
    s_zero_loaded = true;

    nvs_handle_t handle;
    if (nvs_open(ORIENT_NVS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    uint8_t stored = 0;
    if (nvs_get_u8(handle, ORIENT_NVS_KEY, &stored) == ESP_OK && stored < 4) {
        s_zero_offset = stored;
        ESP_LOGI(TAG, "标定偏移 %d（上次保存的）", s_zero_offset);
    }

    nvs_close(handle);
}

static void orient_offset_save(void)
{
    nvs_handle_t handle;
    if (nvs_open(ORIENT_NVS_NAMESPACE, NVS_READWRITE, &handle) != ESP_OK) {
        ESP_LOGW(TAG, "NVS 打不开，标定只在这次开机有效");
        return;
    }

    if (nvs_set_u8(handle, ORIENT_NVS_KEY, (uint8_t)s_zero_offset) == ESP_OK && nvs_commit(handle) == ESP_OK) {
        ESP_LOGI(TAG, "标定偏移 %d 已保存", s_zero_offset);
    } else {
        ESP_LOGW(TAG, "标定偏移保存失败");
    }

    nvs_close(handle);
}

esp_err_t hal_imu_orient_up(void)
{
    float x = 0.0f, y = 0.0f, z = 0.0f;
    if (hal_imu_read_accel(&x, &y, &z) != ESP_OK) {
        return ESP_ERR_INVALID_STATE;
    }

    const int raw = quarter_from_accel(x, y, z);
    if (raw < 0) {
        // 平放着：重力压在屏幕法线上，「哪边朝上」是人的事，机器学不到东西。
        return ESP_ERR_INVALID_STATE;
    }

    s_zero_offset = (0 - raw) & 3;
    orient_offset_save();

    ESP_LOGW(TAG, "标定：a=(%+.2f,%+.2f,%+.2f) 原始档位 %d -> 从现在起这一档是正立", x, y, z, raw);

    // 这一下不光记下来，还要立刻生效，并把自动转向接着开起来。
    s_autorotate = true;
    hal_display_set_rotation(0);

    return ESP_OK;
}
