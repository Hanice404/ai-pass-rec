// main/main.c —— 实时联网录音机入口(本分支用完整应用替换了基线硬件测试菜单)。
//
// 启动顺序:
//   1) I2C 共享总线(ES8311/CW2017);
//   2) 显示 + LVGL(硬依赖,失败直接返回);
//   3) 电量计(软依赖,失败只影响电量显示);
//   4) 录音引擎:音频 I2S/codec 初始化、采集/发送任务、Wi-Fi + WebSocket;
//   5) App 装配层:UI、按键队列、轮询定时器;
//   6) 按键回调(带唤醒键守卫,契约见 tests/test_key_wake_contract.py)。
#include "recorder_app.h"
#include "recorder_engine.h"

#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "bsp_i2c.h"
#include "bsp_pins.h"      // 用于显示初始化失败时打印引脚号与按键松开阈值
#include "key_guard.h"

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"

static const char *TAG = "main";

// 按键队列是否已就绪(recorder_app_start() 创建队列后置 true)。
static volatile bool s_input_ready;

// 唤醒键守卫的兜底时限:即使按键卡住,也不能让设备永远不响应按键。
#define KEY_GUARD_MAX_US (10LL * 1000 * 1000)
static key_guard_t s_key_guard;

// 按键回调:运行在 button 组件使用的共享 esp_timer 任务里。
// 先推进唤醒键守卫,再把事件交给录音机 App(只入队,不访问 LVGL)。
// 顺序要求:守卫必须在"队列是否就绪"判断之前消费 —— 唤醒键可能在界面就绪之前
// 松手,先判 s_input_ready 会把 release 丢掉,导致守卫一直武装到兜底。
static void on_key(bsp_btn_t btn, bsp_btn_ev_t ev, void *user)
{
    (void)user;
    const bool was_armed = s_key_guard.armed;
    if (key_guard_consume(&s_key_guard, ev == BSP_BTN_RELEASE, esp_timer_get_time())) {
        if (was_armed && !s_key_guard.armed) {
            ESP_LOGI(TAG, "唤醒键已松手,按键恢复响应");
        }
        return;
    }
    if (!s_input_ready) {
        return;
    }
    (void)recorder_app_post_key(btn, ev);
}

void app_main(void)
{
    ESP_LOGI(TAG, "AI Pass REC 实时联网录音机启动");

    ESP_LOGI(TAG, "复位原因=%d (4=panic/溢出, 1=上电, 3=软复位)", (int)esp_reset_reason());

    const uint32_t wake_causes = esp_sleep_get_wakeup_causes();
    if (wake_causes & ~(1u << ESP_SLEEP_WAKEUP_UNDEFINED)) {
        ESP_LOGI(TAG, "上次唤醒原因位图: 0x%02x", (unsigned)wake_causes);
    }
    // 按键唤醒时那颗键在整个启动期间还按着,按键组件会把它判成长按(本板 500 ms)。
    // 本应用的长按门限是 0.8 s,但短按/抬起仍可能在启动期间被误触发,先挡住动作。
    if (wake_causes & (1u << ESP_SLEEP_WAKEUP_GPIO)) {
        key_guard_arm(&s_key_guard, esp_timer_get_time(), KEY_GUARD_MAX_US);
        ESP_LOGI(TAG, "按键唤醒:先屏蔽按键动作,直到那颗键松手");
    }

    bsp_i2c_init();
    bsp_i2c_scan();

    if (bsp_display_init() != ESP_OK || !bsp_lvgl_init()) {
        ESP_LOGE(TAG, "显示/LVGL 初始化失败,录音机无法启动。"
                      "检查 SPI 接线(MOSI=%d SCLK=%d CS=%d DC=%d BL=%d)",
                 BSP_LCD_MOSI, BSP_LCD_SCLK, BSP_LCD_CS, BSP_LCD_DC, BSP_LCD_BL);
        return;
    }
    bsp_display_backlight(100);

    const esp_err_t batt_err = bsp_battery_init();
    if (batt_err != ESP_OK) {
        ESP_LOGW(TAG, "电量计不可用(%s),界面电量显示为 --", esp_err_to_name(batt_err));
    }

    if (recorder_engine_start() != ESP_OK) {
        ESP_LOGE(TAG, "录音引擎启动失败");
        return;
    }
    recorder_app_start();
    s_input_ready = true;

    const esp_err_t btn_err = bsp_button_init(on_key, NULL);
    if (btn_err != ESP_OK) {
        ESP_LOGE(TAG, "按键初始化失败: %s —— 界面可见但无法操作", esp_err_to_name(btn_err));
        s_input_ready = false;
    } else if (s_key_guard.armed) {
        // 唤醒键在按键驱动启动前已松手:按真实电压同步一次,避免守卫一直拦到兜底。
        const bool released = bsp_button_read_mv() >= BSP_BTN_MV_RELEASED_MIN;
        key_guard_sync_released(&s_key_guard, released);
        if (!s_key_guard.armed) {
            ESP_LOGI(TAG, "唤醒键在按键驱动启动前已松手,提前撤防");
        }
    }

    ESP_LOGI(TAG, "就绪:Battery=%d heap=%u largest=%u", batt_err == ESP_OK,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}
