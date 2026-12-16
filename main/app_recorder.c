// main/app_recorder.c —— 实时联网录音机的 LVGL 界面实现。
//
// 参考设计稿(240x320)由用户提供,本文件按本仓库的 LVGL 9.5.0 与 BSP 约束重写:
//   - 30 px 圆角遮罩由显示层(bsp_display_lvgl)统一完成,页面里不再重复实现;
//   - 按键只有 UP/OK/DOWN 三枚硬件键(独立电源键不接 MCU,无法读取);
//   - 所有文字改为中文,字形来自 tools/gen_recorder_fonts.py 生成的子集字体;
//   - 计时用 esp_timer 的单调时钟,不再用 1 Hz 定时器自增(避免漂移);
//   - 自动息屏在所有状态下倒计时,并在唤醒后立即整体刷新(避免看到旧数据);
//   - 电量读取失败(-1)显示 "--",不会显示成"满电"。
//
// 线程模型:本文件的所有 ui_recorder_* 函数都必须在 LVGL 任务上下文或持有
// bsp_lvgl_lock() 时调用。回调(on_start_record 等)也在这个上下文里被调用,
// 业务层只做置位/投递,不做 I2S、网络等阻塞操作。
#include "app_recorder.h"

#include "app_recorder_text.h"
#include "bsp_display.h"
#include "recorder_core.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

// 字体(由 assets/fonts/rec_font_*.c 提供,见 tools/gen_recorder_fonts.py)。
//   rec_font_12: 所有中文 + ASCII,正文/提示/遥测
//   rec_font_14: 中文 + ASCII,状态胶囊(比正文大一号)
//   rec_font_44: 仅数字与 ':',大号计时
LV_FONT_DECLARE(rec_font_12);
LV_FONT_DECLARE(rec_font_14);
LV_FONT_DECLARE(rec_font_44);

#define UI_FONT_TEXT          (&rec_font_14)
#define UI_FONT_SMALL         (&rec_font_12)
#define UI_FONT_TIMER         (&rec_font_44)

// 配色(与设计稿一致)
#define COL_BG_BLACK            lv_color_hex(0x000000)
#define COL_BG_BAR              lv_color_hex(0x0A0A0C)
#define COL_BG_WAVE             lv_color_hex(0x050506)
#define COL_CARD                lv_color_hex(0x1C1C1E)
#define COL_BORDER              lv_color_hex(0x2C2C2E)
#define COL_BORDER_HI           lv_color_hex(0x3F3F46)
#define COL_TEXT_WHITE          lv_color_hex(0xFFFFFF)
#define COL_TEXT_SUB            lv_color_hex(0xA1A1AA)
#define COL_TEXT_DIM            lv_color_hex(0x52525B)
#define COL_REC_RED             lv_color_hex(0xFF3B30)
#define COL_WARN_ORANGE         lv_color_hex(0xF37021)
#define COL_READY_GREEN         lv_color_hex(0x34C759)

#define VU_BAR_COUNT            16
// 音谱柱(录音中)视觉参数: 输入电平 0..100 → 先查表做 γ=0.5 提亮(中低电平更明显),
// 再按“立即上升、每 30 ms 衰减 6 单位”的包络显示; 柱高 4..48 px(底边固定 y=52)。
// 刷新由 recorder_app.c 的 30 ms 状态定时器驱动(约 33 fps)。
#define VU_DECAY_PER_TICK       6
#define VU_BAR_MIN_H            4
#define VU_BAR_MAX_H            48
static const uint8_t s_vu_boost[101] = {
      0,  10,  14,  17,  20,  22,  24,  26,  28,  30,
     32,  33,  35,  36,  37,  39,  40,  41,  42,  44,
     45,  46,  47,  48,  49,  50,  51,  52,  53,  54,
     55,  56,  57,  57,  58,  59,  60,  61,  62,  62,
     63,  64,  65,  66,  66,  67,  68,  69,  69,  70,
     71,  71,  72,  73,  73,  74,  75,  75,  76,  77,
     77,  78,  79,  79,  80,  81,  81,  82,  82,  83,
     84,  84,  85,  85,  86,  87,  87,  88,  88,  89,
     89,  90,  91,  91,  92,  92,  93,  93,  94,  94,
     95,  95,  96,  96,  97,  97,  98,  98,  99,  99,
    100,
};
// 长按判定门限: 800 ms(原 1500 ms, 用户要求缩短)。适配层每 50 ms 送一次 hold_ms;
// CONFIRM 长按=结束录音/返回, 待机时 UP 长按=设置, DOWN 长按=设备信息。
#define LONG_PRESS_MS           800

// 录音页/暂停页按“上/下”调整的增益档: 只保留 18 / 24 / 30 dB 三档(均为 6 dB 硬件 PGA 档,
// 不需要 3 dB 软件余量); 默认 30 dB。
static const uint8_t s_gain_steps[]   = { 18, 24, 30 };
// 设置页“麦克风增益”循环档位(与录音页一致: 18 / 24 / 30 dB)。
static const uint8_t s_setting_gains[] = { 18, 24, 30 };
// 自动熄屏档位:10 秒 / 15 秒 / 0(常亮)。
static const uint8_t s_setting_off_s[] = { 10, 15, 0 };
// 屏幕亮度档位(背光 LEDC PWM 占空比 %, 设置页“亮度”循环); 默认 100%。
static const uint8_t s_setting_bright[] = { 30, 60, 100 };
// 设置项: 增益 / 自动熄屏 / 格式 / 亮度 / 开始配网 / 网页配置(6 项整页显示, 不再滚动)
#define SETTING_ROW_COUNT       6
#define SETTING_ROW_H           28   // 行高(14 px 字体)
#define SETTING_ROW_PITCH       30   // 行距(2 px 间隔)
#define SETTING_ROWS_Y          30   // 第一行在黑色设置页里的 y("设置"标题之下)

typedef struct {
    /* 运行时状态 */
    ui_state_t      state;
    ui_net_status_t net_status;
    bool            is_screen_off;
    bool            woke_on_press;
    bool            long_triggered;
    bool            provisioning;     // 配网热点开启中(待机页显示"配网中")

    uint32_t        elapsed_sec;
    uint32_t        last_record_sec;
    int             battery_pct;      // -1 = 读取失败(电量图标置灰)
    uint8_t         gain_db;
    uint8_t         brightness;       // 背光亮度 0..100(设置页可选 30/60/100)
    uint8_t         buffer_pct;
    uint8_t         auto_off_sec;
    uint8_t         auto_off_rem;
    uint8_t         setting_cursor;
    ui_audio_fmt_t  audio_fmt;

    ui_callbacks_t  cb;

    /* 区域 1:顶部状态栏 */
    lv_obj_t *ws_dot;
    lv_obj_t *ws_label;
    lv_obj_t *clock_label;   // 顶部中间当前时间(HH:MM)
    lv_obj_t *bat_fill;      // 电池图标内的电量条(只画图标,不显示百分比数字)

    /* 区域 2:核心状态与计时 */
    lv_obj_t *status_pill;
    lv_obj_t *status_dot;
    lv_obj_t *status_label;
    lv_obj_t *timer_label;
    lv_obj_t *longpress_bar;

    /* 区域 3:子视图容器 */
    lv_obj_t *view_standby;
    lv_obj_t *standby_node_val;
    lv_obj_t *standby_last_val;

    lv_obj_t *view_recording;
    lv_obj_t *vu_bars[VU_BAR_COUNT];
    lv_obj_t *telemetry_label;

    lv_obj_t *view_settings;
    lv_obj_t *setting_rows[SETTING_ROW_COUNT];
    lv_obj_t *setting_vals[SETTING_ROW_COUNT];

    lv_obj_t *view_info;
    lv_obj_t *view_webcfg;        // 网页配置: 设备 IP + 网页地址说明(黑色覆盖区)
    lv_obj_t *webcfg_body;        // 网页配置正文(IP 变化时更新)

    lv_obj_t *view_finishing;
    lv_obj_t *finishing_pct_label;
    lv_obj_t *finishing_bar;
    lv_obj_t *finishing_meta_label;

    /* 区域 4:底部三按键提示 */
    lv_obj_t *hint_up;
    lv_obj_t *hint_confirm;
    lv_obj_t *hint_down;

    /* 1 Hz 内部计时器 */
    lv_timer_t *sec_timer;
} ui_ctx_t;

static ui_ctx_t s_ui;

// 单调时钟:录音时长 = 已冻结累计 + (当前 - 本段起点)。暂停时冻结,恢复时重置起点。
// 这样 LVGL 1 Hz 定时器的抖动不会让显示时长与真实采样数脱节。
static int64_t  s_rec_start_us;
static uint64_t s_rec_accum_us;

static void clock_begin_segment(void)
{
    s_rec_start_us = esp_timer_get_time();
}

// 把当前计时段的增量并入累计值。只在 RECORDING 状态有意义(暂停/待机时是空操作)。
static void clock_freeze(void)
{
    if (s_ui.state == UI_STATE_RECORDING) {
        s_rec_accum_us += (uint64_t)(esp_timer_get_time() - s_rec_start_us);
    }
    s_ui.elapsed_sec = (uint32_t)(s_rec_accum_us / 1000000ULL);
}

static void clock_reset(void)
{
    s_rec_accum_us = 0;
    s_ui.elapsed_sec = 0;
    clock_begin_segment();
}

static uint32_t clock_elapsed_sec(void)
{
    if (s_ui.state == UI_STATE_RECORDING) {
        return (uint32_t)((s_rec_accum_us +
                           (uint64_t)(esp_timer_get_time() - s_rec_start_us)) / 1000000ULL);
    }
    return s_ui.elapsed_sec;
}

static void reset_auto_off(void)
{
    s_ui.auto_off_rem = s_ui.auto_off_sec;
}

// 按当前亮度/息屏状态下发背光(0=熄屏; 亮屏时用设置里的亮度 30/60/100%)。
static void apply_backlight(void)
{
    if (s_ui.cb.on_backlight_set) {
        s_ui.cb.on_backlight_set(s_ui.is_screen_off ? 0 : s_ui.brightness);
    }
}

static void set_screen_backlight(bool on)
{
    s_ui.is_screen_off = !on;
    apply_backlight();
}

// 顶部中间当前时间:设备无 RTC, 由 SNTP 校时后显示 HH:MM(北京时间 UTC+8);
// 尚未校时(或断网重启后未同步)时显示 "--:--"。
static void update_clock_label(void)
{
    char buf[8];
    const time_t now = time(NULL);
    if (now > 1700000000) {
        const time_t bj = now + 8 * 3600;
        struct tm tmv;
        gmtime_r(&bj, &tmv);
        snprintf(buf, sizeof(buf), REC_TXT_CLOCK_FMT, tmv.tm_hour, tmv.tm_min);
    } else {
        snprintf(buf, sizeof(buf), "%s", REC_TXT_TIME_NA);
    }
    lv_label_set_text(s_ui.clock_label, buf);
}

// 更新录音/暂停状态下的遥测行(速率/缓存水位/增益)。
static void update_telemetry_line(void)
{
    char buf[64];
    const char *rate = (s_ui.audio_fmt == AUDIO_FMT_PCM) ? REC_TXT_RATE_PCM : REC_TXT_RATE_ADPCM;

    if (s_ui.net_status == NET_STATUS_DISCONNECTED) {
        snprintf(buf, sizeof(buf), REC_TXT_TELE_OFF, (unsigned)s_ui.buffer_pct,
                 (unsigned)s_ui.gain_db);
        lv_obj_set_style_text_color(s_ui.telemetry_label, COL_WARN_ORANGE, 0);
    } else if (s_ui.state == UI_STATE_PAUSED) {
        snprintf(buf, sizeof(buf), REC_TXT_TELE_PAUSED, (unsigned)s_ui.buffer_pct,
                 (unsigned)s_ui.gain_db);
        lv_obj_set_style_text_color(s_ui.telemetry_label, COL_WARN_ORANGE, 0);
    } else if (s_ui.net_status == NET_STATUS_CONGESTED) {
        snprintf(buf, sizeof(buf), REC_TXT_TELE_BUSY, (unsigned)s_ui.buffer_pct,
                 (unsigned)s_ui.gain_db);
        lv_obj_set_style_text_color(s_ui.telemetry_label, COL_WARN_ORANGE, 0);
    } else {
        snprintf(buf, sizeof(buf), REC_TXT_TELE_OK, rate, (unsigned)s_ui.buffer_pct,
                 (unsigned)s_ui.gain_db);
        lv_obj_set_style_text_color(s_ui.telemetry_label, COL_TEXT_SUB, 0);
    }
    lv_label_set_text(s_ui.telemetry_label, buf);
}

static void update_settings_view(void)
{
    char buf[16];
    snprintf(buf, sizeof(buf), REC_TXT_GAIN_FMT, (unsigned)s_ui.gain_db);
    lv_label_set_text(s_ui.setting_vals[0], buf);

    if (s_ui.auto_off_sec == 0) {
        lv_label_set_text(s_ui.setting_vals[1], REC_TXT_ALWAYS);
    } else {
        snprintf(buf, sizeof(buf), REC_TXT_SECS_FMT, (unsigned)s_ui.auto_off_sec);
        lv_label_set_text(s_ui.setting_vals[1], buf);
    }

    lv_label_set_text(s_ui.setting_vals[2],
                      (s_ui.audio_fmt == AUDIO_FMT_PCM) ? REC_TXT_PCM : REC_TXT_ADPCM);

    snprintf(buf, sizeof(buf), REC_TXT_PCT_FMT, (unsigned)s_ui.brightness);
    lv_label_set_text(s_ui.setting_vals[3], buf);

    lv_label_set_text(s_ui.setting_vals[4], REC_TXT_PROV_GO);   // 开始配网: 按 OK
    lv_label_set_text(s_ui.setting_vals[5], REC_TXT_PROV_GO);   // 网页配置: 按 OK

    // 6 项整页显示(黑底整页 220 px 高), 不需要滚动; 仅高亮当前光标行。
    for (int i = 0; i < SETTING_ROW_COUNT; i++) {
        if (i == s_ui.setting_cursor) {
            lv_obj_set_style_bg_opa(s_ui.setting_rows[i], LV_OPA_COVER, 0);
            lv_obj_set_style_border_color(s_ui.setting_rows[i], COL_READY_GREEN, 0);
        } else {
            lv_obj_set_style_bg_opa(s_ui.setting_rows[i], LV_OPA_TRANSP, 0);
            lv_obj_set_style_border_color(s_ui.setting_rows[i], COL_BG_WAVE, 0);
        }
    }
}

// 网页配置页正文: 显示当前设备 IP、网页地址, 并说明在网页里配置什么。
static void update_webcfg_text(void)
{
    char ip[24] = "";
    const bool have_ip = (s_ui.cb.on_get_sta_ip &&
                          s_ui.cb.on_get_sta_ip(ip, sizeof(ip)) && ip[0] != '\0');
    char l_ip[48];
    if (have_ip) {
        snprintf(l_ip, sizeof(l_ip), REC_TXT_WEB_IP_FMT, ip);
        char l_url[48];
        snprintf(l_url, sizeof(l_url), REC_TXT_WEB_URL_FMT, ip);
        lv_label_set_text_fmt(s_ui.webcfg_body,
                              "%s\n%s\n%s\n%s\n\n%s\n%s",
                              l_ip, REC_TXT_WEB_HINT1, REC_TXT_WEB_HINT2, l_url,
                              REC_TXT_WEB_CAP1, REC_TXT_WEB_CAP2);
    } else {
        snprintf(l_ip, sizeof(l_ip), REC_TXT_WEB_IP_FMT, REC_TXT_WEB_NO_WIFI);
        lv_label_set_text_fmt(s_ui.webcfg_body,
                              "%s\n\n%s\n\n%s\n%s",
                              l_ip, REC_TXT_WEB_NEED_WIFI,
                              REC_TXT_WEB_CAP1, REC_TXT_WEB_CAP2);
    }
}

// 把界面同步到当前状态。状态切换后统一调用,避免每个分支各自刷新。
static void refresh_all_ui(void)
{
    char tbuf[16];

    /* 1. 顶部网络状态 */
    if (s_ui.net_status == NET_STATUS_DISCONNECTED) {
        lv_obj_set_style_bg_color(s_ui.ws_dot, COL_REC_RED, 0);
        lv_label_set_text(s_ui.ws_label, REC_TXT_NET_OFF);
        lv_obj_set_style_text_color(s_ui.ws_label, COL_REC_RED, 0);
    } else if (s_ui.net_status == NET_STATUS_CONGESTED) {
        lv_obj_set_style_bg_color(s_ui.ws_dot, COL_WARN_ORANGE, 0);
        lv_label_set_text(s_ui.ws_label, REC_TXT_NET_BUSY_TOP);
        lv_obj_set_style_text_color(s_ui.ws_label, COL_WARN_ORANGE, 0);
    } else {
        lv_obj_set_style_bg_color(s_ui.ws_dot, COL_READY_GREEN, 0);
        lv_label_set_text(s_ui.ws_label, REC_TXT_NET_OK);
        lv_obj_set_style_text_color(s_ui.ws_label, COL_TEXT_SUB, 0);
    }

    /* 2. 顶部电量图标:只画电量条,不显示百分比数字;读不到(-1)时降到最低并置灰 */
    if (s_ui.battery_pct < 0) {
        lv_obj_set_width(s_ui.bat_fill, 2);
        lv_obj_set_style_bg_color(s_ui.bat_fill, COL_TEXT_DIM, 0);
    } else {
        lv_coord_t fill_w = (lv_coord_t)((s_ui.battery_pct * 14) / 100);
        if (fill_w < 2) fill_w = 2;
        lv_obj_set_width(s_ui.bat_fill, fill_w);
        lv_color_t bat_col = (s_ui.battery_pct <= 15) ? COL_REC_RED :
                             (s_ui.battery_pct <= 30) ? COL_WARN_ORANGE : COL_READY_GREEN;
        lv_obj_set_style_bg_color(s_ui.bat_fill, bat_col, 0);
    }

    /* 3. 中央计时器 */
    rec_format_hms(s_ui.elapsed_sec, tbuf, sizeof(tbuf));
    lv_label_set_text(s_ui.timer_label, tbuf);

    /* 4. 隐藏全部子视图(区域 3 子视图 + 两个黑色覆盖页) */
    lv_obj_add_flag(s_ui.view_standby, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ui.view_recording, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ui.view_settings, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ui.view_info, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ui.view_webcfg, LV_OBJ_FLAG_HIDDEN);
    lv_obj_add_flag(s_ui.view_finishing, LV_OBJ_FLAG_HIDDEN);

    /* 5. 按状态切换 */
    switch (s_ui.state) {
        case UI_STATE_STANDBY:
            if (s_ui.provisioning) {
                // 未配网/手动配网:热点 AI Pass REC 已开,先提示"配网中"
                lv_obj_set_style_bg_color(s_ui.status_dot, COL_WARN_ORANGE, 0);
                lv_label_set_text(s_ui.status_label, REC_TXT_PROVISIONING);
                lv_obj_set_style_text_color(s_ui.status_label, COL_WARN_ORANGE, 0);
            } else if (s_ui.net_status == NET_STATUS_DISCONNECTED) {
                lv_obj_set_style_bg_color(s_ui.status_dot, COL_WARN_ORANGE, 0);
                lv_label_set_text(s_ui.status_label, REC_TXT_RECONNECTING);
                lv_obj_set_style_text_color(s_ui.status_label, COL_WARN_ORANGE, 0);
            } else {
                lv_obj_set_style_bg_color(s_ui.status_dot, COL_READY_GREEN, 0);
                lv_label_set_text(s_ui.status_label, REC_TXT_READY);
                lv_obj_set_style_text_color(s_ui.status_label, COL_READY_GREEN, 0);
            }
            lv_obj_set_style_text_color(s_ui.timer_label, lv_color_hex(0xE4E4E7), 0);

            lv_obj_clear_flag(s_ui.view_standby, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_ui.standby_node_val,
                              (s_ui.audio_fmt == AUDIO_FMT_PCM) ? REC_TXT_NODE_PCM
                                                                : REC_TXT_NODE_ADPCM);
            rec_format_hms(s_ui.last_record_sec, tbuf, sizeof(tbuf));
            lv_label_set_text(s_ui.standby_last_val, tbuf);

            lv_label_set_text(s_ui.hint_up, REC_TXT_HINT_SET);
            lv_label_set_text(s_ui.hint_confirm, REC_TXT_HINT_REC);
            lv_label_set_text(s_ui.hint_down, REC_TXT_HINT_INFO);
            break;

        case UI_STATE_RECORDING:
            if (s_ui.net_status == NET_STATUS_DISCONNECTED) {
                lv_obj_set_style_bg_color(s_ui.status_dot, COL_WARN_ORANGE, 0);
                lv_label_set_text(s_ui.status_label, REC_TXT_RECONNECT);
                lv_obj_set_style_text_color(s_ui.status_label, COL_WARN_ORANGE, 0);
            } else if (s_ui.net_status == NET_STATUS_CONGESTED) {
                lv_obj_set_style_bg_color(s_ui.status_dot, COL_WARN_ORANGE, 0);
                lv_label_set_text(s_ui.status_label, REC_TXT_NET_BUSY);
                lv_obj_set_style_text_color(s_ui.status_label, COL_WARN_ORANGE, 0);
            } else {
                lv_obj_set_style_bg_color(s_ui.status_dot, COL_REC_RED, 0);
                lv_label_set_text(s_ui.status_label, REC_TXT_RECORDING);
                lv_obj_set_style_text_color(s_ui.status_label, COL_REC_RED, 0);
            }
            lv_obj_set_style_text_color(s_ui.timer_label, COL_TEXT_WHITE, 0);

            lv_obj_clear_flag(s_ui.view_recording, LV_OBJ_FLAG_HIDDEN);
            update_telemetry_line();

            lv_label_set_text(s_ui.hint_up, REC_TXT_HINT_GAIN);
            lv_label_set_text(s_ui.hint_confirm, REC_TXT_HINT_PAUSE);
            lv_label_set_text(s_ui.hint_down, REC_TXT_HINT_SLEEP);
            break;

        case UI_STATE_PAUSED:
            lv_obj_set_style_bg_color(s_ui.status_dot, COL_WARN_ORANGE, 0);
            lv_label_set_text(s_ui.status_label, REC_TXT_PAUSED);
            lv_obj_set_style_text_color(s_ui.status_label, COL_WARN_ORANGE, 0);
            lv_obj_set_style_text_color(s_ui.timer_label, COL_TEXT_SUB, 0);

            lv_obj_clear_flag(s_ui.view_recording, LV_OBJ_FLAG_HIDDEN);
            for (int i = 0; i < VU_BAR_COUNT; i++) {
                lv_obj_set_style_bg_color(s_ui.vu_bars[i], COL_TEXT_DIM, 0);
            }
            update_telemetry_line();

            lv_label_set_text(s_ui.hint_up, REC_TXT_HINT_GAIN_UP);
            lv_label_set_text(s_ui.hint_confirm, REC_TXT_HINT_GO);
            lv_label_set_text(s_ui.hint_down, REC_TXT_HINT_GAIN_DN);
            break;

        case UI_STATE_SETTINGS:
            lv_obj_set_style_bg_color(s_ui.status_dot, COL_TEXT_WHITE, 0);
            lv_label_set_text(s_ui.status_label, REC_TXT_SETTINGS);
            lv_obj_set_style_text_color(s_ui.status_label, COL_TEXT_WHITE, 0);
            lv_obj_set_style_text_color(s_ui.timer_label, COL_TEXT_DIM, 0);

            lv_obj_clear_flag(s_ui.view_settings, LV_OBJ_FLAG_HIDDEN);
            update_settings_view();

            lv_label_set_text(s_ui.hint_up, REC_TXT_HINT_UP);
            lv_label_set_text(s_ui.hint_confirm, REC_TXT_HINT_EDIT);
            lv_label_set_text(s_ui.hint_down, REC_TXT_HINT_DOWN);
            break;

        case UI_STATE_INFO:
            lv_obj_set_style_bg_color(s_ui.status_dot, COL_TEXT_WHITE, 0);
            lv_label_set_text(s_ui.status_label, REC_TXT_DEVICE_INFO);
            lv_obj_set_style_text_color(s_ui.status_label, COL_TEXT_WHITE, 0);
            lv_obj_set_style_text_color(s_ui.timer_label, COL_TEXT_DIM, 0);

            lv_obj_clear_flag(s_ui.view_info, LV_OBJ_FLAG_HIDDEN);

            lv_label_set_text(s_ui.hint_up, REC_TXT_HINT_BACK);
            lv_label_set_text(s_ui.hint_confirm, REC_TXT_HINT_BACK);
            lv_label_set_text(s_ui.hint_down, REC_TXT_HINT_BACK);
            break;

        case UI_STATE_WEBCFG:
            lv_obj_set_style_bg_color(s_ui.status_dot, COL_TEXT_WHITE, 0);
            lv_label_set_text(s_ui.status_label, REC_TXT_SET_WEB);
            lv_obj_set_style_text_color(s_ui.status_label, COL_TEXT_WHITE, 0);
            lv_obj_set_style_text_color(s_ui.timer_label, COL_TEXT_DIM, 0);

            lv_obj_clear_flag(s_ui.view_webcfg, LV_OBJ_FLAG_HIDDEN);
            update_webcfg_text();

            lv_label_set_text(s_ui.hint_up, REC_TXT_HINT_BACK);
            lv_label_set_text(s_ui.hint_confirm, REC_TXT_HINT_BACK);
            lv_label_set_text(s_ui.hint_down, REC_TXT_HINT_BACK);
            break;

        case UI_STATE_FINISHING:
            lv_obj_set_style_bg_color(s_ui.status_dot, COL_READY_GREEN, 0);
            lv_label_set_text(s_ui.status_label, REC_TXT_UPLOADING);
            lv_obj_set_style_text_color(s_ui.status_label, COL_READY_GREEN, 0);
            lv_obj_set_style_text_color(s_ui.timer_label, COL_TEXT_SUB, 0);

            lv_obj_clear_flag(s_ui.view_finishing, LV_OBJ_FLAG_HIDDEN);
            lv_label_set_text(s_ui.finishing_meta_label,
                              (s_ui.audio_fmt == AUDIO_FMT_PCM) ? REC_TXT_UPLOAD_META_PCM
                                                                : REC_TXT_UPLOAD_META_ADPCM);

            lv_label_set_text(s_ui.hint_up, REC_TXT_HINT_NONE);
            lv_label_set_text(s_ui.hint_confirm, REC_TXT_HINT_WAIT);
            lv_label_set_text(s_ui.hint_down, REC_TXT_HINT_NONE);
            break;
    }
}

// 1 Hz 定时器:用单调时钟刷新计时显示,并负责自动息屏倒计时。
// 息屏对除"封包上传中"以外的所有状态都生效 —— 空闲待机也不能让屏幕一直亮着。
static void sec_timer_cb(lv_timer_t *timer)
{
    (void)timer;

    // 顶部中间当前时间: 每秒刷新(与屏幕是否点亮无关; 只是设置一个短文本)。
    update_clock_label();
    // 网页配置页: 每秒刷新一次正文(IP 可能在页面打开后才拿到/变化)。
    if (s_ui.state == UI_STATE_WEBCFG) {
        update_webcfg_text();
    }

    if (s_ui.state == UI_STATE_RECORDING) {
        s_ui.elapsed_sec = clock_elapsed_sec();
        if (!s_ui.is_screen_off) {
            char tbuf[16];
            rec_format_hms(s_ui.elapsed_sec, tbuf, sizeof(tbuf));
            lv_label_set_text(s_ui.timer_label, tbuf);
        }
    }

    if (!s_ui.is_screen_off && s_ui.state != UI_STATE_FINISHING && s_ui.auto_off_sec > 0) {
        if (s_ui.auto_off_rem > 0) {
            s_ui.auto_off_rem--;
        }
        if (s_ui.auto_off_rem == 0) {
            set_screen_backlight(false);
        }
    }
}

// ---------------------------------------------------------------------------
// 控件树构建(240x320)
// ---------------------------------------------------------------------------

static lv_obj_t *create_plain_box(lv_obj_t *parent, lv_coord_t x, lv_coord_t y,
                                  lv_coord_t w, lv_coord_t h, lv_color_t bg)
{
    lv_obj_t *obj = lv_obj_create(parent);
    lv_obj_remove_style_all(obj);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, w, h);
    lv_obj_set_style_bg_color(obj, bg, 0);
    lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
    lv_obj_clear_flag(obj, LV_OBJ_FLAG_SCROLLABLE);
    return obj;
}

static void build_ui_tree(void)
{
    lv_obj_t *scr = lv_screen_active();
    lv_obj_remove_style_all(scr);
    lv_obj_set_style_bg_color(scr, COL_BG_BLACK, 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
    lv_obj_clear_flag(scr, LV_OBJ_FLAG_SCROLLABLE);

    /* 区域 1:顶部状态栏 (0..36),左右留 24 px 避开 30 px 圆角 */
    lv_obj_t *z1 = create_plain_box(scr, 0, 0, 240, 36, COL_BG_BAR);
    lv_obj_set_style_border_side(z1, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(z1, 1, 0);
    lv_obj_set_style_border_color(z1, lv_color_hex(0x1F1F22), 0);

    s_ui.ws_dot = create_plain_box(z1, 24, 15, 8, 8, COL_READY_GREEN);
    lv_obj_set_style_radius(s_ui.ws_dot, LV_RADIUS_CIRCLE, 0);

    s_ui.ws_label = lv_label_create(z1);
    lv_obj_set_pos(s_ui.ws_label, 38, 12);
    lv_obj_set_style_text_font(s_ui.ws_label, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_ui.ws_label, COL_TEXT_SUB, 0);
    lv_label_set_text(s_ui.ws_label, REC_TXT_NET_OK);

    /* 顶部中间: 当前时间 HH:MM(北京时间; 每秒由 sec_timer 刷新, SNTP 校时前 "--:--") */
    s_ui.clock_label = lv_label_create(z1);
    lv_obj_set_style_text_font(s_ui.clock_label, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_ui.clock_label, COL_TEXT_WHITE, 0);
    lv_label_set_text(s_ui.clock_label, REC_TXT_TIME_NA);
    lv_obj_align(s_ui.clock_label, LV_ALIGN_TOP_MID, 0, 10);

    /* 电量:只画图标(不显示百分比数字),靠右 */
    lv_obj_t *bat_shell = create_plain_box(z1, 240 - 24 - 20, 13, 18, 11, COL_BG_BAR);
    lv_obj_set_style_border_width(bat_shell, 1, 0);
    lv_obj_set_style_border_color(bat_shell, COL_TEXT_SUB, 0);
    lv_obj_set_style_radius(bat_shell, 2, 0);

    s_ui.bat_fill = create_plain_box(bat_shell, 2, 2, 12, 7, COL_READY_GREEN);
    lv_obj_set_style_radius(s_ui.bat_fill, 1, 0);

    create_plain_box(z1, 240 - 24 - 2, 16, 2, 5, COL_TEXT_SUB);

    /* 区域 2:状态胶囊 + 计时 (36..160) */
    lv_obj_t *z2 = create_plain_box(scr, 0, 36, 240, 124, COL_BG_BLACK);
    lv_obj_set_style_border_side(z2, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(z2, 1, 0);
    lv_obj_set_style_border_color(z2, COL_CARD, 0);

    s_ui.status_pill = lv_obj_create(z2);
    lv_obj_remove_style_all(s_ui.status_pill);
    lv_obj_set_size(s_ui.status_pill, LV_SIZE_CONTENT, 24);
    lv_obj_set_style_bg_color(s_ui.status_pill, COL_CARD, 0);
    lv_obj_set_style_bg_opa(s_ui.status_pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_ui.status_pill, 1, 0);
    lv_obj_set_style_border_color(s_ui.status_pill, COL_BORDER, 0);
    lv_obj_set_style_radius(s_ui.status_pill, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_pad_hor(s_ui.status_pill, 12, 0);
    lv_obj_set_flex_flow(s_ui.status_pill, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(s_ui.status_pill, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER,
                          LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(s_ui.status_pill, 6, 0);
    lv_obj_align(s_ui.status_pill, LV_ALIGN_TOP_MID, 0, 18);

    s_ui.status_dot = lv_obj_create(s_ui.status_pill);
    lv_obj_remove_style_all(s_ui.status_dot);
    lv_obj_set_size(s_ui.status_dot, 8, 8);
    lv_obj_set_style_radius(s_ui.status_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_opa(s_ui.status_dot, LV_OPA_COVER, 0);
    lv_obj_set_style_bg_color(s_ui.status_dot, COL_TEXT_SUB, 0);

    s_ui.status_label = lv_label_create(s_ui.status_pill);
    lv_obj_set_style_text_font(s_ui.status_label, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(s_ui.status_label, COL_TEXT_SUB, 0);
    lv_label_set_text(s_ui.status_label, REC_TXT_READY);

    s_ui.timer_label = lv_label_create(z2);
    lv_obj_set_style_text_font(s_ui.timer_label, UI_FONT_TIMER, 0);
    lv_obj_set_style_text_color(s_ui.timer_label, COL_TEXT_WHITE, 0);
    lv_obj_align(s_ui.timer_label, LV_ALIGN_CENTER, 0, 14);
    lv_label_set_text(s_ui.timer_label, "00:00:00");

    s_ui.longpress_bar = lv_bar_create(z2);
    lv_obj_remove_style_all(s_ui.longpress_bar);
    lv_obj_set_size(s_ui.longpress_bar, 240, 3);
    lv_obj_align(s_ui.longpress_bar, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_bar_set_range(s_ui.longpress_bar, 0, 100);
    lv_bar_set_value(s_ui.longpress_bar, 0, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(s_ui.longpress_bar, COL_REC_RED, LV_PART_INDICATOR);
    lv_obj_set_style_bg_opa(s_ui.longpress_bar, LV_OPA_COVER, LV_PART_INDICATOR);

    /* 区域 3:子视图 (160..256) */
    lv_obj_t *z3 = create_plain_box(scr, 0, 160, 240, 96, COL_BG_WAVE);
    lv_obj_set_style_border_side(z3, LV_BORDER_SIDE_BOTTOM, 0);
    lv_obj_set_style_border_width(z3, 1, 0);
    lv_obj_set_style_border_color(z3, COL_CARD, 0);

    /* --- 子视图 A:待机 --- */
    s_ui.view_standby = create_plain_box(z3, 12, 8, 240 - 24, 80, COL_BG_WAVE);
    lv_obj_t *card = create_plain_box(s_ui.view_standby, 0, 0, 240 - 24, 52, COL_CARD);
    lv_obj_set_style_radius(card, 6, 0);
    lv_obj_set_style_border_width(card, 1, 0);
    lv_obj_set_style_border_color(card, COL_BORDER, 0);

    lv_obj_t *lbl_n = lv_label_create(card);
    lv_label_set_text(lbl_n, REC_TXT_NODE);
    lv_obj_set_style_text_font(lbl_n, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(lbl_n, COL_TEXT_SUB, 0);
    lv_obj_set_pos(lbl_n, 10, 8);

    s_ui.standby_node_val = lv_label_create(card);
    lv_obj_set_style_text_font(s_ui.standby_node_val, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_ui.standby_node_val, COL_TEXT_WHITE, 0);
    lv_obj_align(s_ui.standby_node_val, LV_ALIGN_TOP_RIGHT, -10, 8);
    lv_label_set_text(s_ui.standby_node_val, REC_TXT_NODE_PCM);

    lv_obj_t *lbl_l = lv_label_create(card);
    lv_label_set_text(lbl_l, REC_TXT_LAST);
    lv_obj_set_style_text_font(lbl_l, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(lbl_l, COL_TEXT_SUB, 0);
    lv_obj_set_pos(lbl_l, 10, 30);

    s_ui.standby_last_val = lv_label_create(card);
    lv_obj_set_style_text_font(s_ui.standby_last_val, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_ui.standby_last_val, COL_TEXT_WHITE, 0);
    lv_obj_align(s_ui.standby_last_val, LV_ALIGN_TOP_RIGHT, -10, 30);
    lv_label_set_text(s_ui.standby_last_val, "00:00:00");

    lv_obj_t *lbl_tip = lv_label_create(s_ui.view_standby);
    lv_label_set_text(lbl_tip, REC_TXT_TIP_STANDBY);
    lv_obj_set_style_text_font(lbl_tip, UI_FONT_SMALL, 0);
    // 注意:是给 lbl_tip 自己上色(设计稿注释把颜色设到了 standby_last_val 上,
    // 结果提示文字用父级默认色,在近黑背景上几乎看不见)。
    lv_obj_set_style_text_color(lbl_tip, COL_TEXT_SUB, 0);
    lv_obj_align(lbl_tip, LV_ALIGN_BOTTOM_MID, 0, -2);

    /* --- 子视图 B:录音中/暂停:16 根电平柱 + 遥测 --- */
    s_ui.view_recording = create_plain_box(z3, 12, 8, 240 - 24, 80, COL_BG_WAVE);
    lv_obj_t *vu_box = create_plain_box(s_ui.view_recording, 0, 0, 240 - 24, 56,
                                        lv_color_hex(0x111113));
    lv_obj_set_style_radius(vu_box, 4, 0);
    lv_obj_set_style_border_width(vu_box, 1, 0);
    lv_obj_set_style_border_color(vu_box, lv_color_hex(0x242426), 0);

    for (int i = 0; i < VU_BAR_COUNT; i++) {
        lv_coord_t bx = 8 + i * 13;
        s_ui.vu_bars[i] = create_plain_box(vu_box, bx, 48, 8, 4, COL_REC_RED);
        lv_obj_set_style_radius(s_ui.vu_bars[i], 2, 0);
    }

    s_ui.telemetry_label = lv_label_create(s_ui.view_recording);
    lv_obj_set_style_text_font(s_ui.telemetry_label, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_ui.telemetry_label, COL_TEXT_SUB, 0);
    lv_obj_align(s_ui.telemetry_label, LV_ALIGN_BOTTOM_MID, 0, -2);
    lv_label_set_text(s_ui.telemetry_label, "");

    /* --- 子视图 E:封包上传中 --- */
    s_ui.view_finishing = create_plain_box(z3, 16, 12, 240 - 32, 72, COL_BG_WAVE);
    lv_obj_t *fin_title = lv_label_create(s_ui.view_finishing);
    lv_label_set_text(fin_title, REC_TXT_UPLOAD_DOTS);
    lv_obj_set_style_text_font(fin_title, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(fin_title, COL_TEXT_SUB, 0);
    lv_obj_set_pos(fin_title, 0, 8);

    s_ui.finishing_pct_label = lv_label_create(s_ui.view_finishing);
    lv_label_set_text(s_ui.finishing_pct_label, "0%");
    lv_obj_set_style_text_font(s_ui.finishing_pct_label, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_ui.finishing_pct_label, COL_READY_GREEN, 0);
    lv_obj_align(s_ui.finishing_pct_label, LV_ALIGN_TOP_RIGHT, 0, 8);

    s_ui.finishing_bar = lv_bar_create(s_ui.view_finishing);
    lv_obj_set_size(s_ui.finishing_bar, 240 - 32, 8);
    lv_obj_set_pos(s_ui.finishing_bar, 0, 30);
    lv_bar_set_range(s_ui.finishing_bar, 0, 100);
    lv_obj_set_style_bg_color(s_ui.finishing_bar, COL_CARD, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_ui.finishing_bar, COL_READY_GREEN, LV_PART_INDICATOR);

    s_ui.finishing_meta_label = lv_label_create(s_ui.view_finishing);
    lv_obj_set_style_text_font(s_ui.finishing_meta_label, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_ui.finishing_meta_label, COL_TEXT_DIM, 0);
    lv_obj_align(s_ui.finishing_meta_label, LV_ALIGN_BOTTOM_MID, 0, -4);

    /* --- 子视图 D:设备信息(中间黑色说明区) ---
     * 覆盖 z2+z3(36..256), 顶部状态栏(0..36, 在线/时间/电量)与底部三键提示(256..320)
     * 保持可见; 原“设备信息”胶囊/计时/二维码占位/ID/NFC 文案均已移除, 中间改为黑底 +
     * 说明文字(注意 / 说明 / 当前版本)。创建顺序在 z4 之前, 所以底部按键栏画在它上面。 */
    s_ui.view_info = create_plain_box(scr, 0, 36, 240, 220, COL_BG_BLACK);
    lv_obj_t *info_lbl = lv_label_create(s_ui.view_info);
    lv_obj_set_style_text_font(info_lbl, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(info_lbl, COL_TEXT_WHITE, 0);
    lv_obj_align(info_lbl, LV_ALIGN_CENTER, 0, 0);
    lv_label_set_text_fmt(info_lbl,
                          "%s\n%s\n%s\n\n%s\n%s\n%s\n%s\n\n%s\n%s",
                          REC_TXT_INFO_NOTE, REC_TXT_INFO_WARN1, REC_TXT_INFO_WARN2,
                          REC_TXT_INFO_DESC, REC_TXT_INFO_DESC1, REC_TXT_INFO_DESC2,
                          REC_TXT_INFO_DESC3, REC_TXT_INFO_VER, REC_TXT_INFO_VER_NO);
    lv_obj_add_flag(s_ui.view_info, LV_OBJ_FLAG_HIDDEN);

    /* --- 子视图 F:网页配置(设备 IP + 网页地址说明) ---
     * 与设备信息页一样覆盖 z2+z3(36..256), 顶部状态栏与底部三键提示保持可见;
     * IP 由 update_webcfg_text() 每秒/进入时刷新(未连 Wi-Fi 显示"未连接 Wi-Fi")。 */
    s_ui.view_webcfg = create_plain_box(scr, 0, 36, 240, 220, COL_BG_BLACK);
    lv_obj_t *web_title = lv_label_create(s_ui.view_webcfg);
    lv_label_set_text(web_title, REC_TXT_SET_WEB);
    lv_obj_set_style_text_font(web_title, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(web_title, COL_TEXT_WHITE, 0);
    lv_obj_align(web_title, LV_ALIGN_TOP_MID, 0, 16);

    s_ui.webcfg_body = lv_label_create(s_ui.view_webcfg);
    lv_obj_set_style_text_font(s_ui.webcfg_body, UI_FONT_SMALL, 0);
    lv_obj_set_style_text_color(s_ui.webcfg_body, COL_TEXT_SUB, 0);
    lv_obj_set_pos(s_ui.webcfg_body, 18, 54);
    lv_label_set_text(s_ui.webcfg_body, "");
    lv_obj_add_flag(s_ui.view_webcfg, LV_OBJ_FLAG_HIDDEN);

    /* --- 子视图 C:设置(与设备信息/网页配置同款黑底整页) ---
     * 覆盖 z2+z3(36..256), 顶部状态栏与底部三键提示保留; 6 项整页显示:
     * 行高 28 px、行距 30 px、条目用 14 px 字体(原来的 12 px 放大一号), 无需滚动。
     * 创建在 z4 之前, 所以底部按键栏画在它上面。 */
    s_ui.view_settings = create_plain_box(scr, 0, 36, 240, 220, COL_BG_BLACK);
    lv_obj_t *set_title = lv_label_create(s_ui.view_settings);
    lv_label_set_text(set_title, REC_TXT_SETTINGS);
    lv_obj_set_style_text_font(set_title, UI_FONT_TEXT, 0);
    lv_obj_set_style_text_color(set_title, COL_TEXT_WHITE, 0);
    lv_obj_align(set_title, LV_ALIGN_TOP_MID, 0, 8);

    static const char *const s_set_names[SETTING_ROW_COUNT] = {
        REC_TXT_SET_GAIN, REC_TXT_SET_SLEEP, REC_TXT_SET_FORMAT,
        REC_TXT_SET_BRIGHT, REC_TXT_SET_PROV, REC_TXT_SET_WEB,
    };
    for (int i = 0; i < SETTING_ROW_COUNT; i++) {
        lv_obj_t *row = create_plain_box(s_ui.view_settings, 12,
                                         SETTING_ROWS_Y + i * SETTING_ROW_PITCH,
                                         240 - 24, SETTING_ROW_H, COL_CARD);
        lv_obj_set_style_radius(row, 6, 0);
        lv_obj_set_style_border_width(row, 1, 0);
        s_ui.setting_rows[i] = row;

        lv_obj_t *k = lv_label_create(row);
        lv_label_set_text(k, s_set_names[i]);
        lv_obj_set_style_text_font(k, UI_FONT_TEXT, 0);
        lv_obj_set_style_text_color(k, COL_TEXT_SUB, 0);
        lv_obj_align(k, LV_ALIGN_LEFT_MID, 10, 0);

        s_ui.setting_vals[i] = lv_label_create(row);
        lv_obj_set_style_text_font(s_ui.setting_vals[i], UI_FONT_TEXT, 0);
        lv_obj_set_style_text_color(s_ui.setting_vals[i], COL_TEXT_WHITE, 0);
        lv_obj_align(s_ui.setting_vals[i], LV_ALIGN_RIGHT_MID, -10, 0);
        lv_label_set_text(s_ui.setting_vals[i], "");
    }
    lv_obj_add_flag(s_ui.view_settings, LV_OBJ_FLAG_HIDDEN);

    /* 区域 4:底部按键提示 (256..320) */
    lv_obj_t *z4 = create_plain_box(scr, 0, 256, 240, 64, COL_BG_BAR);
    lv_coord_t usable_w = 240 - 44;             // 196 px
    lv_coord_t gap = 6;
    lv_coord_t btn_w = (usable_w - gap * 2) / 3; // 61 px
    lv_coord_t btn_h = 46;

    lv_obj_t **hints[3] = { &s_ui.hint_up, &s_ui.hint_confirm, &s_ui.hint_down };
    static const char *const caps[3] = { REC_TXT_CAP_UP, REC_TXT_CAP_OK, REC_TXT_CAP_DOWN };

    for (int i = 0; i < 3; i++) {
        lv_obj_t *box = create_plain_box(z4, 22 + i * (btn_w + gap), 6, btn_w, btn_h, COL_CARD);
        lv_obj_set_style_radius(box, 8, 0);
        lv_obj_set_style_border_width(box, 1, 0);
        lv_obj_set_style_border_color(box, (i == 1) ? COL_BORDER_HI : COL_BORDER, 0);

        lv_obj_t *cap = lv_label_create(box);
        lv_label_set_text(cap, caps[i]);
        lv_obj_set_style_text_font(cap, UI_FONT_SMALL, 0);
        lv_obj_set_style_text_color(cap, COL_TEXT_SUB, 0);
        lv_obj_align(cap, LV_ALIGN_TOP_MID, 0, 6);

        *hints[i] = lv_label_create(box);
        lv_obj_set_style_text_font(*hints[i], UI_FONT_SMALL, 0);
        lv_obj_set_style_text_color(*hints[i], COL_TEXT_WHITE, 0);
        lv_obj_align(*hints[i], LV_ALIGN_BOTTOM_MID, 0, -6);
        lv_label_set_text(*hints[i], REC_TXT_HINT_NONE);
    }
}

// ---------------------------------------------------------------------------
// 状态机与按键
// ---------------------------------------------------------------------------

static void handle_short_press(ui_key_t key)
{
    if (s_ui.state == UI_STATE_FINISHING) return;
    reset_auto_off();

    switch (s_ui.state) {
        case UI_STATE_STANDBY:
            // 设置/信息改为长按进入(见 ui_recorder_on_key_event 的 LONG_TICK 处理),
            // 待机页短按上/下不再切换页面。
            if (key == UI_KEY_CONFIRM) {
                s_ui.state = UI_STATE_RECORDING;
                clock_reset();
                reset_auto_off();
                if (s_ui.cb.on_start_record) {
                    s_ui.cb.on_start_record(s_ui.audio_fmt, s_ui.gain_db);
                }
            }
            break;

        case UI_STATE_RECORDING:
            if (key == UI_KEY_UP) {
                for (size_t i = 0; i < sizeof(s_gain_steps); i++) {
                    if (s_gain_steps[i] == s_ui.gain_db) {
                        s_ui.gain_db = s_gain_steps[(i + 1) % (sizeof(s_gain_steps))];
                        break;
                    }
                }
                if (s_ui.cb.on_gain_changed) s_ui.cb.on_gain_changed(s_ui.gain_db);
            } else if (key == UI_KEY_DOWN) {
                set_screen_backlight(false);
            } else if (key == UI_KEY_CONFIRM) {
                clock_freeze();
                s_ui.state = UI_STATE_PAUSED;
                if (s_ui.cb.on_pause_record) s_ui.cb.on_pause_record();
            }
            break;

        case UI_STATE_PAUSED:
            if (key == UI_KEY_UP || key == UI_KEY_DOWN) {
                int idx = 0;
                for (int i = 0; i < (int)sizeof(s_gain_steps); i++) {
                    if (s_gain_steps[i] == s_ui.gain_db) { idx = i; break; }
                }
                if (key == UI_KEY_UP && idx < (int)sizeof(s_gain_steps) - 1) idx++;
                if (key == UI_KEY_DOWN && idx > 0) idx--;
                s_ui.gain_db = s_gain_steps[idx];
                if (s_ui.cb.on_gain_changed) s_ui.cb.on_gain_changed(s_ui.gain_db);
            } else if (key == UI_KEY_CONFIRM) {
                s_ui.state = UI_STATE_RECORDING;
                clock_begin_segment();
                reset_auto_off();
                if (s_ui.cb.on_resume_record) s_ui.cb.on_resume_record();
            }
            break;

        case UI_STATE_SETTINGS:
            if (key == UI_KEY_UP) {
                s_ui.setting_cursor = (uint8_t)((s_ui.setting_cursor + SETTING_ROW_COUNT - 1) %
                                                SETTING_ROW_COUNT);
            } else if (key == UI_KEY_DOWN) {
                s_ui.setting_cursor = (uint8_t)((s_ui.setting_cursor + 1) % SETTING_ROW_COUNT);
            } else if (key == UI_KEY_CONFIRM) {
                if (s_ui.setting_cursor == 0) {
                    const int ng = (int)(sizeof(s_setting_gains) / sizeof(s_setting_gains[0]));
                    int next = 0;
                    for (int i = 0; i < ng; i++) {
                        if (s_setting_gains[i] == s_ui.gain_db) { next = (i + 1) % ng; break; }
                    }
                    s_ui.gain_db = s_setting_gains[next];
                    if (s_ui.cb.on_gain_changed) s_ui.cb.on_gain_changed(s_ui.gain_db);
                } else if (s_ui.setting_cursor == 1) {
                    int next = 0;
                    for (int i = 0; i < 3; i++) {
                        if (s_setting_off_s[i] == s_ui.auto_off_sec) { next = (i + 1) % 3; break; }
                    }
                    s_ui.auto_off_sec = s_setting_off_s[next];
                    reset_auto_off();
                } else if (s_ui.setting_cursor == 2) {
                    s_ui.audio_fmt = (s_ui.audio_fmt == AUDIO_FMT_PCM) ? AUDIO_FMT_ADPCM : AUDIO_FMT_PCM;
                } else if (s_ui.setting_cursor == 3) {
                    // 亮度: 30% -> 60% -> 100% -> 30% ..., 立即生效(屏幕当前点亮)
                    const int nb = (int)(sizeof(s_setting_bright) / sizeof(s_setting_bright[0]));
                    int next = 0;
                    for (int i = 0; i < nb; i++) {
                        if (s_setting_bright[i] == s_ui.brightness) { next = (i + 1) % nb; break; }
                    }
                    s_ui.brightness = s_setting_bright[next];
                    apply_backlight();
                } else if (s_ui.setting_cursor == 4) {
                    // 开始配网: 异步开启热点 AI Pass REC + 配网页, 回到待机页显示"配网中"
                    if (s_ui.cb.on_enter_provision) s_ui.cb.on_enter_provision();
                    s_ui.state = UI_STATE_STANDBY;
                } else {
                    // 网页配置: 显示当前设备 IP 与网页地址说明(配置服务端地址/测试连接在网页里做)
                    s_ui.state = UI_STATE_WEBCFG;
                }
            }
            break;

        case UI_STATE_INFO:
            s_ui.state = UI_STATE_STANDBY;
            break;

        case UI_STATE_WEBCFG:
            s_ui.state = UI_STATE_STANDBY;
            break;

        default:
            break;
    }

    refresh_all_ui();
}

static void handle_confirm_long_press(void)
{
    if (s_ui.state == UI_STATE_RECORDING || s_ui.state == UI_STATE_PAUSED) {
        clock_freeze();
        s_ui.state = UI_STATE_FINISHING;
        set_screen_backlight(true);
        lv_bar_set_value(s_ui.finishing_bar, 0, LV_ANIM_OFF);
        lv_label_set_text(s_ui.finishing_pct_label, "0%");
        if (s_ui.cb.on_finish_record) s_ui.cb.on_finish_record();
        refresh_all_ui();
    } else if (s_ui.state == UI_STATE_SETTINGS) {
        s_ui.state = UI_STATE_STANDBY;
        refresh_all_ui();
    } else if (s_ui.state == UI_STATE_INFO || s_ui.state == UI_STATE_WEBCFG) {
        s_ui.state = UI_STATE_STANDBY;
        refresh_all_ui();
    }
}

// ---------------------------------------------------------------------------
// 对外 API
// ---------------------------------------------------------------------------

void ui_recorder_init(const ui_callbacks_t *callbacks)
{
    memset(&s_ui, 0, sizeof(s_ui));
    if (callbacks) {
        s_ui.cb = *callbacks;
    }

    s_ui.state        = UI_STATE_STANDBY;
    s_ui.net_status   = NET_STATUS_DISCONNECTED;
    s_ui.battery_pct  = -1;        // 未知:第一次读取前电量图标置灰
    s_ui.gain_db      = 30;        // 默认增益 30 dB; 可在录音页按“上”在 18/24/30 dB 间切换
    s_ui.brightness   = 100;       // 默认背光 100%; 设置页可调 30/60/100%
    s_ui.auto_off_sec = 15;
    s_ui.auto_off_rem = 15;
    s_ui.audio_fmt    = AUDIO_FMT_PCM;

    build_ui_tree();
    update_clock_label();
    refresh_all_ui();

    s_ui.sec_timer = lv_timer_create(sec_timer_cb, 1000, NULL);
    clock_reset();
}

void ui_recorder_on_key_event(ui_key_t key, ui_key_evt_t evt, uint32_t hold_ms)
{
    if (evt == UI_KEY_EVT_PRESSED) {
        /* 息屏状态下任意键第一下只唤醒,不执行动作(否则"点亮屏幕"会变成"开始录音") */
        if (s_ui.is_screen_off) {
            set_screen_backlight(true);
            reset_auto_off();
            s_ui.woke_on_press = true;
            refresh_all_ui();        // 息屏期间的更新被跳过,唤醒后立即补一次
            return;
        }
        reset_auto_off();
        s_ui.woke_on_press  = false;
        s_ui.long_triggered = false;
        return;
    }

    if (s_ui.woke_on_press) {
        if (evt == UI_KEY_EVT_RELEASED) {
            s_ui.woke_on_press = false;
        }
        return;
    }

    if (evt == UI_KEY_EVT_LONG_TICK) {
        // 三枚键都支持长按: OK=结束录音(录音/暂停)或返回(设置/信息);
        // 待机时 长按"上"=设置、长按"下"=设备信息。按住期间画进度条, 到 LONG_PRESS_MS 触发。
        bool allow_long = false;
        if (key == UI_KEY_CONFIRM) {
            allow_long = (s_ui.state == UI_STATE_RECORDING ||
                          s_ui.state == UI_STATE_PAUSED ||
                          s_ui.state == UI_STATE_SETTINGS ||
                          s_ui.state == UI_STATE_INFO ||
                          s_ui.state == UI_STATE_WEBCFG);
        } else if (key == UI_KEY_UP || key == UI_KEY_DOWN) {
            allow_long = (s_ui.state == UI_STATE_STANDBY);
        }
        if (!allow_long || s_ui.long_triggered) return;

        int32_t pct = (int32_t)((hold_ms * 100U) / LONG_PRESS_MS);
        if (pct > 100) pct = 100;

        // 录音/暂停时长按 OK 表示结束录音, 用红色; 其余(返回/进入设置/信息)用绿色。
        const bool danger = (key == UI_KEY_CONFIRM &&
                             (s_ui.state == UI_STATE_RECORDING || s_ui.state == UI_STATE_PAUSED));
        lv_obj_set_style_bg_color(s_ui.longpress_bar, danger ? COL_REC_RED : COL_READY_GREEN,
                                  LV_PART_INDICATOR);
        lv_bar_set_value(s_ui.longpress_bar, pct, LV_ANIM_OFF);

        if (hold_ms >= LONG_PRESS_MS) {
            s_ui.long_triggered = true;
            lv_bar_set_value(s_ui.longpress_bar, 0, LV_ANIM_OFF);
            if (key == UI_KEY_CONFIRM) {
                handle_confirm_long_press();
            } else if (key == UI_KEY_UP) {
                s_ui.state = UI_STATE_SETTINGS;
                s_ui.setting_cursor = 0;
                reset_auto_off();
                refresh_all_ui();
            } else {
                s_ui.state = UI_STATE_INFO;
                reset_auto_off();
                refresh_all_ui();
            }
        }
        return;
    }

    if (evt == UI_KEY_EVT_RELEASED) {
        lv_bar_set_value(s_ui.longpress_bar, 0, LV_ANIM_OFF);
        // 已经长按触发过的键,松手不再当成短按(长按进入设置/信息后不会再多触发一次动作)
        if (s_ui.long_triggered) {
            s_ui.long_triggered = false;
            return;
        }
        handle_short_press(key);
    }
}

void ui_recorder_update_vu(const uint8_t levels[VU_BAR_COUNT])
{
    // 显示包络(静止电平): 上升立即跟到新值, 下降按 VU_DECAY_PER_TICK/30 ms 回落,
    // 这样说话时音谱柱会“窜上去再落下来”, 比直接贴原始值更明显、更有动感。
    static uint8_t s_disp[VU_BAR_COUNT];
    // 上次已经画到界面上的柱状态(比对原值更省: 显示包络不变就不重设样式/布局)。
    static uint8_t s_last_drawn[VU_BAR_COUNT];
    static uint8_t s_last_col_tag = 0xFF;
    static bool s_have_last;

    if (s_ui.is_screen_off || s_ui.state != UI_STATE_RECORDING || !levels) {
        // 离开录音态/息屏/暂停: 清空包络与缓存, 下次录音从底部重新起跳。
        memset(s_disp, 0, sizeof(s_disp));
        s_have_last = false;
        return;
    }

    const bool warn_col = (s_ui.net_status == NET_STATUS_CONGESTED ||
                           s_ui.net_status == NET_STATUS_DISCONNECTED);
    lv_color_t col = warn_col ? COL_WARN_ORANGE : COL_REC_RED;
    const uint8_t col_tag = warn_col ? 1 : 0;

    for (int i = 0; i < VU_BAR_COUNT; i++) {
        const uint8_t raw = (levels[i] > 100) ? 100 : levels[i];
        const uint8_t target = s_vu_boost[raw];           // γ=0.5: 中低电平提亮
        uint8_t cur = s_disp[i];
        if (target >= cur) {
            cur = target;                                 // 立即上升
        } else {
            const uint8_t down = (uint8_t)(cur - target);
            cur = (down > VU_DECAY_PER_TICK) ? (uint8_t)(cur - VU_DECAY_PER_TICK) : target;
        }
        s_disp[i] = cur;
    }

    if (s_have_last && col_tag == s_last_col_tag &&
        memcmp(s_last_drawn, s_disp, sizeof(s_disp)) == 0) {
        return;
    }
    memcpy(s_last_drawn, s_disp, sizeof(s_disp));
    s_last_col_tag = col_tag;
    s_have_last = true;

    for (int i = 0; i < VU_BAR_COUNT; i++) {
        const lv_coord_t h = (lv_coord_t)(VU_BAR_MIN_H +
            ((lv_coord_t)s_disp[i] * (VU_BAR_MAX_H - VU_BAR_MIN_H)) / 100);   // 4 ~ 48 px
        lv_obj_set_height(s_ui.vu_bars[i], h);
        lv_obj_set_y(s_ui.vu_bars[i], 52 - h);        // 底边固定 y=52, 向上长
        lv_obj_set_style_bg_color(s_ui.vu_bars[i], col, 0);
    }
}

void ui_recorder_set_battery(int pct)
{
    if (pct > 100) pct = 100;
    if (pct < 0) pct = -1;
    s_ui.battery_pct = pct;
    if (!s_ui.is_screen_off) refresh_all_ui();
}

void ui_recorder_set_provisioning(bool on)
{
    if (s_ui.provisioning == on) return;
    s_ui.provisioning = on;
    if (!s_ui.is_screen_off) refresh_all_ui();
}

void ui_recorder_update_telemetry(ui_net_status_t net_status, uint8_t buffer_pct)
{
    s_ui.net_status = net_status;
    s_ui.buffer_pct = (buffer_pct > 100) ? 100 : buffer_pct;
    if (!s_ui.is_screen_off) refresh_all_ui();
}

void ui_recorder_set_finishing_progress(uint8_t pct)
{
    if (s_ui.state != UI_STATE_FINISHING) return;
    if (pct > 100) pct = 100;

    char buf[8];
    snprintf(buf, sizeof(buf), REC_TXT_PCT_FMT, (unsigned)pct);
    lv_label_set_text(s_ui.finishing_pct_label, buf);
    lv_bar_set_value(s_ui.finishing_bar, pct, LV_ANIM_OFF);

    if (pct >= 100) {
        s_ui.last_record_sec = s_ui.elapsed_sec;
        s_ui.elapsed_sec     = 0;
        s_ui.state           = UI_STATE_STANDBY;
        refresh_all_ui();
    }
}
