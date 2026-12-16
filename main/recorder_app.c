// main/recorder_app.c —— 录音机装配层:把 BSP 按键事件适配成 UI 事件、轮询引擎状态。
//
// 这里有三条小规则:
//   1) 按键回调在 esp_timer 任务里跑,只能入队;所有 LVGL 调用都在 lv_timer 里做。
//   2) 引擎状态每 30 ms 轮询一次(电量每 5 s),UI 的耗时刷新只在值变化时触发;
//      30 ms 也用于驱动录音中音谱柱的包络动画(约 33 fps)。
//   3) UI 需要 800 ms 长按 + 按住进度,而 BSP 的 LONG 在 500 ms 就触发,所以
//      这里自己按 esp_timer 计算 hold_ms,每 50 ms 发一次 LONG_TICK(三枚键都发)。
#include "recorder_app.h"

#include "app_recorder.h"
#include "bsp_battery.h"
#include "bsp_button.h"
#include "bsp_display.h"
#include "recorder_engine.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "lvgl.h"

#include <string.h>

static const char *TAG = "recorder_app";

// 按键原始事件:由 BSP 回调入队,由 20 ms 的 lv_timer 消费。
typedef struct {
    uint8_t btn;
    uint8_t ev;
} raw_key_t;

static QueueHandle_t s_keyq;

// 三枚键的按住状态:用于合成 LONG_TICK(UI 用 hold_ms 画进度条并判定 800 ms 长按:
// OK=结束录音/返回, 待机时长按"上"=设置、长按"下"=设备信息)。索引与 ui_key_t 一致。
static bool    s_key_down[3];
static int64_t s_key_down_us[3];
static int64_t s_key_next_tick_us[3];

// 电量/网络缓存的"上次值",用于只在变化时让 UI 重绘。
static int             s_last_batt = -2;
static ui_net_status_t s_last_net = (ui_net_status_t)-1;
static uint8_t         s_last_pct = 255;
static uint8_t         s_last_finish_pct = 255;
static int64_t         s_last_tele_us;

static ui_key_t map_key(bsp_btn_t btn)
{
    switch (btn) {
        case BSP_BTN_UP: return UI_KEY_UP;
        case BSP_BTN_DOWN: return UI_KEY_DOWN;
        default: return UI_KEY_CONFIRM;
    }
}

// BSP 按键回调的入口在 main.c(带唤醒键守卫);这里只接收已经过滤过的事件。
// 只入队,不碰 LVGL。CLICK/DOUBLE/LONG 忽略 —— 短按由 RELEASE 触发,
// 长按由 20 ms 定时器合成 LONG_TICK(门限 800 ms,不是 BSP 的 500 ms)。
bool recorder_app_post_key(bsp_btn_t btn, bsp_btn_ev_t ev)
{
    if (ev != BSP_BTN_PRESS && ev != BSP_BTN_RELEASE) return false;
    if (s_keyq == NULL) return false;
    const raw_key_t k = { .btn = (uint8_t)btn, .ev = (uint8_t)ev };
    return xQueueSend(s_keyq, &k, 0) == pdTRUE;
}

// 20 ms:消费按键队列、合成 LONG_TICK。
static void key_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    raw_key_t k;
    while (xQueueReceive(s_keyq, &k, 0) == pdTRUE) {
        const ui_key_t key = map_key((bsp_btn_t)k.btn);
        const int ki = (int)key;
        if (k.ev == BSP_BTN_PRESS) {
            ui_recorder_on_key_event(key, UI_KEY_EVT_PRESSED, 0);
            s_key_down[ki] = true;
            s_key_down_us[ki] = esp_timer_get_time();
            s_key_next_tick_us[ki] = s_key_down_us[ki] + 50LL * 1000LL;
        } else if (k.ev == BSP_BTN_RELEASE) {
            ui_recorder_on_key_event(key, UI_KEY_EVT_RELEASED, 0);
            s_key_down[ki] = false;
        }
    }

    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < 3; i++) {
        if (!s_key_down[i] || now < s_key_next_tick_us[i]) {
            continue;
        }
        const uint32_t hold_ms = (uint32_t)((now - s_key_down_us[i]) / 1000LL);
        ui_recorder_on_key_event((ui_key_t)i, UI_KEY_EVT_LONG_TICK, hold_ms);
        s_key_next_tick_us[i] = now + 50LL * 1000LL;
    }
}

// UI 回调(全部在 LVGL 任务上下文被调用,只允许置位/入队,不做阻塞操作)。
static void cb_start_record(ui_audio_fmt_t fmt, uint8_t gain_db)
{
    const rec_fmt_t rf = (fmt == AUDIO_FMT_PCM) ? REC_FMT_PCM16 : REC_FMT_ADPCM;
    recorder_engine_start_record(rf, gain_db);
}

static void cb_pause_record(void) { recorder_engine_pause(); }
static void cb_resume_record(void) { recorder_engine_resume(); }
static void cb_finish_record(void) { recorder_engine_finish(); }
static void cb_gain_changed(uint8_t db) { recorder_engine_set_gain(db); }

static void cb_backlight_set(uint8_t percent)
{
    bsp_display_backlight(percent > 100 ? 100 : percent);
}

// 设置页“开始配网”:异步进入配网模式(引擎内部用 esp_timer 切 APSTA,不阻塞 LVGL)
static void cb_enter_provision(void)
{
    recorder_engine_enter_provision();
}

// 设置→“网页配置”: 取当前设备 STA IP 供页面显示。
static bool cb_get_sta_ip(char *buf, size_t len)
{
    return recorder_engine_get_sta_ip(buf, len);
}

// 30 ms:拉取引擎状态,更新 VU/遥测/收尾进度;每 5 s 读一次电量。
static void status_timer_cb(lv_timer_t *timer)
{
    (void)timer;
    rec_engine_status_t st;
    recorder_engine_get_status(&st);

    // 0) 配网热点状态:变化时更新待机页"配网中"提示
    static int8_t s_last_prov = -1;
    const bool prov = recorder_engine_is_provisioning();
    if ((int8_t)prov != s_last_prov) {
        s_last_prov = (int8_t)prov;
        ui_recorder_set_provisioning(prov);
    }

    // 1) VU(界面内部只在 RECORDING 且亮屏时生效)
    ui_recorder_update_vu(st.vu);

    // 2) 网络状态 + 缓存水位:只在变化时刷新(ui_recorder_update_telemetry 会刷全屏)。
    //    缓存水位每帧都会动,但全屏刷新太贵:网络状态一变立即刷,水位最多 4 Hz 刷。
    ui_net_status_t net;
    if (!st.ws_connected) net = NET_STATUS_DISCONNECTED;
    else if (st.buffer_pct >= 80) net = NET_STATUS_CONGESTED;
    else net = NET_STATUS_OK;

    const int64_t now = esp_timer_get_time();
    const bool net_changed = (net != s_last_net);
    const bool due = (now - s_last_tele_us >= 250LL * 1000LL);
    if (net_changed || (due && st.buffer_pct != s_last_pct)) {
        s_last_net = net;
        s_last_pct = st.buffer_pct;
        s_last_tele_us = now;
        ui_recorder_update_telemetry(net, st.buffer_pct);
    }

    // 3) 收尾进度(界面只在 FINISHING 状态生效,其它状态自动忽略)
    if (st.finishing || st.finish_pct != s_last_finish_pct) {
        if (st.finish_pct != s_last_finish_pct) {
            s_last_finish_pct = st.finish_pct;
        }
        ui_recorder_set_finishing_progress(st.finish_pct);
    }

    // 4) 电量:5 s 一次;读不到时 bsp_battery_soc() 返回 -1,界面显示 "--"。
    static int64_t next_batt_us = 0;
    if (now >= next_batt_us) {
        next_batt_us = now + 5LL * 1000000LL;
        const int pct = bsp_battery_soc();
        if (pct != s_last_batt) {
            s_last_batt = pct;
            ui_recorder_set_battery(pct);
        }
    }
}

void recorder_app_start(void)
{
    s_keyq = xQueueCreate(16, sizeof(raw_key_t));
    if (!s_keyq) {
        ESP_LOGE(TAG, "按键队列创建失败");
        return;
    }

    const ui_callbacks_t cbs = {
        .on_start_record = cb_start_record,
        .on_pause_record = cb_pause_record,
        .on_resume_record = cb_resume_record,
        .on_finish_record = cb_finish_record,
        .on_gain_changed = cb_gain_changed,
        .on_backlight_set = cb_backlight_set,
        .on_enter_provision = cb_enter_provision,
        .on_get_sta_ip = cb_get_sta_ip,
    };

    if (!bsp_lvgl_lock(1000)) {
        ESP_LOGE(TAG, "获取 LVGL 锁失败,界面未创建");
        return;
    }
    ui_recorder_init(&cbs);
    lv_timer_create(key_timer_cb, 20, NULL);
    // 30 ms(约 33 fps): 音谱柱需要比 20 fps 更跟手的刷新, 其余状态轮询也顺带更快。
    lv_timer_create(status_timer_cb, 30, NULL);
    bsp_lvgl_unlock();

    // 按键回调由 main.c 统一注册(带唤醒键守卫),通过 recorder_app_post_key 入队。
    ESP_LOGI(TAG, "录音机界面已启动");
}
