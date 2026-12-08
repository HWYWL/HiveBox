#include "board_hal_internal.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include <sys/stat.h>

static const char *TAG = "board_hal";

// ESP-IDF VFS does not support symlinks, so newlib omits lstat.
// Rust std::fs::DirEntry::metadata() calls lstat on Unix targets.
int lstat(const char *path, struct stat *st)
{
    return stat(path, st);
}

esp_err_t board_hal_init(void)
{
    // 0. Install the log ring before anything else says anything, so the boot sequence is in it
    hal_log_init();

    // 0.2. The serial echo. Before the display on purpose: a board whose panel failed to
    // come up is exactly the board where one line back over the cable is worth the most.
    hal_serial_init();

    // 0.5. Initialize unified hardware event queue
    hal_event_init();

    // 1. Initialize PMIC power management first to ensure power hold and display rail
    ESP_LOGI(TAG, "Initializing AXP2101 Power Management IC...");
    esp_err_t ret = hal_power_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "hal_power_init warning: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "AXP2101 PMIC successfully configured.");
    }

    // 1.5. Initialize PCF85063A hardware RTC and restore system clock
    ESP_LOGI(TAG, "Initializing PCF85063A Real-Time Clock...");
    ret = hal_rtc_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "hal_rtc_init warning: %s", esp_err_to_name(ret));
    }

    // 1.6. The IMU (QMI8658) on the same I2C bus: configured once, read by whoever needs a
    // direction. Not fatal when it is missing — a board without it still draws.
    ret = hal_imu_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "hal_imu_init: %s", esp_err_to_name(ret));
    }

    // 2. Initialize display (QSPI + DMA ping-pong buffers)
    ret = board_display_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "board_display_init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    // 3. Initialize touch controller
    ret = board_touch_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "board_touch_init warning: %s", esp_err_to_name(ret));
    }

    // 3.5. The button above has a direction to keep: the panel follows the box. Started after the
    // touch controller because both halves move together — the image here, the coordinates there.
    hal_imu_start_autorotate();

    // 4. Initialize physical button GPIOs
    ret = board_button_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "board_button_init warning: %s", esp_err_to_name(ret));
    }

    return ESP_OK;
}

esp_err_t board_hal_confirm_boot(void)
{
    // One call, and the answer read rather than assumed: an image flashed over USB is already valid
    // in its slot's OTA data, and this then finds it valid and changes nothing — ESP_OK either way.
    // The failure worth saying out loud is an image that is *not* confirmable at all, which is what a
    // board with no app partitions reports.
    esp_err_t ret = esp_ota_mark_app_valid_cancel_rollback();
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Boot confirmed: the running image will not be rolled back.");
    } else {
        ESP_LOGW(TAG, "Boot confirmation refused (%s): an update that did not confirm itself would be "
                      "rolled back on the next reset.",
                 esp_err_to_name(ret));
    }
    return ret;
}
