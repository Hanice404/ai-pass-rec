// main/recorder_engine.c —— 录音采集 + WebSocket 上传引擎。
//
// 数据流:
//   capture_task: bsp_audio_read(20 ms) → 16 段电平 → PCM/ADPCM 编码 → 组帧 → 有界队列
//   net_task:     队列 → esp_websocket_client_send_bin → 服务器
//   WebSocket 事件回调(NimBLE/esp_websocket 任务): 连接状态、FIN_ACK 标志
//
// 关键约束(来自仓库的硬件/内存规则):
//   - PCM 读写是阻塞调用,只发生在 capture_task 中;
//   - 收发队列由互斥量保护;满了丢最旧帧(实时优先),UI 的"缓存 %"就是它的占用率;
//   - 音频格式切换必须经过 bsp_audio_set_format 的 close/open 路径;
//   - 暂停/结束时调用 bsp_audio_sleep 释放 codec 与 I2S,恢复时 bsp_audio_wake;
//   - 不启用 TLS(先跑 ws:// 局域网):C3 无 PSRAM,TLS 会再多占 40~60 KB 堆。
#include "recorder_engine.h"

#include "bsp_audio.h"
#include "recorder_config.h"
#include "recorder_core.h"
#include "wifi_prov.h"

#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_websocket_client.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include <string.h>

static const char *TAG = "recorder";

// ---------------------------------------------------------------------------
// 引擎状态(volatile,供 UI 轮询)
// ---------------------------------------------------------------------------
typedef enum {
    ENG_IDLE = 0,       // 没有会话
    ENG_RECORDING,      // 采集并发送中
    ENG_PAUSED,         // 采集暂停(audio codec 休眠)
    ENG_FINISHING,      // 已发 END,排空队列并等待 FIN_ACK
} eng_state_t;

static volatile eng_state_t s_state = ENG_IDLE;
static volatile bool s_ws_connected;
static volatile bool s_fin_ack;
static volatile uint8_t s_finish_pct;

// 采集参数(由 CMD_START 设置,仅 capture_task 使用)
static rec_fmt_t s_fmt = REC_FMT_PCM16;
static volatile uint8_t s_gain_db = 30;   // 默认与 UI 一致 30 dB(18/24/30 三档, 6 dB PGA + 0/3 dB 软件)
static uint32_t s_session_id;
static bool s_audio_sleeping;        // codec 当前是否处于 bsp_audio_sleep 状态

// 帧队列(有界 24 帧 ≈ 480 ms);生产/消费各一个任务,用 mutex 保护。
#define REC_QUEUE_SLOTS 32
static uint8_t s_slot_mem[REC_QUEUE_SLOTS][REC_MAX_FRAME];
static uint16_t s_slot_len[REC_QUEUE_SLOTS];
static rec_queue_t s_queue;
static SemaphoreHandle_t s_queue_lock;

// codec 打开 / 唤醒后会有一段约 70 ms 的强瞬态(实测 RMS 2.7 万、削顶 32767),
// 之后还有约 0.5 s 的衰减尾巴(240 ms 处 RMS 仍 ~110,环境底噪 ~5~10)。
// 每次开录/继续后先丢弃这么多帧(每帧 20 ms)再进入正常采集,避免 WAV 开头爆音。
#define REC_SETTLE_FRAMES 30   // 600 ms

// 命令队列(UI 任务 → capture_task)
typedef enum { CMD_START = 1, CMD_PAUSE, CMD_RESUME, CMD_FINISH, CMD_GAIN } cap_cmd_t;
typedef struct {
    uint8_t type;
    uint8_t fmt;
    uint8_t gain;
} cap_cmd_msg_t;
static QueueHandle_t s_cmdq;

// VU 快照(capture 写,UI 读;用临界区保护 16 字节拷贝)
static uint8_t s_vu[REC_VU_BANDS];
static portMUX_TYPE s_vu_mux = portMUX_INITIALIZER_UNLOCKED;

// WebSocket 客户端
static esp_websocket_client_handle_t s_ws;

// 完成态进度(由 net_task 在该轮会话中维护)
static uint32_t s_fin_total;    // 进入 FINISHING 时队列中的帧数
static uint32_t s_fin_done;     // 已发送的帧数
static int64_t  s_fin_start_us; // 进入 FINISHING 的时间戳
static int64_t  s_end_sent_us;  // END 帧发送成功的时间戳(0 = 未发)
static volatile bool s_end_sent;

// ---------------------------------------------------------------------------
// 队列辅助(全部加锁)
// ---------------------------------------------------------------------------
static bool queue_push(const void *frame, size_t len)
{
    if (xSemaphoreTake(s_queue_lock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    const bool ok = rec_queue_push(&s_queue, frame, len);
    xSemaphoreGive(s_queue_lock);
    return ok;
}

static bool queue_pop(void *out, size_t cap, size_t *len)
{
    if (xSemaphoreTake(s_queue_lock, pdMS_TO_TICKS(100)) != pdTRUE) return false;
    const bool ok = rec_queue_pop(&s_queue, out, cap, len);
    xSemaphoreGive(s_queue_lock);
    return ok;
}

static void queue_clear(void)
{
    if (xSemaphoreTake(s_queue_lock, pdMS_TO_TICKS(100)) != pdTRUE) return;
    rec_queue_init(&s_queue, &s_slot_mem[0][0], s_slot_len, REC_QUEUE_SLOTS, REC_MAX_FRAME);
    xSemaphoreGive(s_queue_lock);
}

static uint8_t queue_pct(void)
{
    uint8_t pct = 0;
    if (xSemaphoreTake(s_queue_lock, 0) == pdTRUE) {
        pct = rec_queue_fill_pct(&s_queue);
        xSemaphoreGive(s_queue_lock);
    }
    return pct;
}

// 队列满时累计被丢掉的旧帧数(诊断"缓存溢出丢帧"用)。
static uint32_t queue_dropped(void)
{
    uint32_t d = 0;
    if (xSemaphoreTake(s_queue_lock, 0) == pdTRUE) {
        d = s_queue.dropped;
        xSemaphoreGive(s_queue_lock);
    }
    return d;
}

// ---------------------------------------------------------------------------
// 组帧小工具
// ---------------------------------------------------------------------------
static bool push_start_frame(uint32_t session, rec_fmt_t fmt)
{
    rec_pkt_t pkt = {
        .type = REC_PKT_START,
        .fmt = (uint8_t)fmt,
        .seq = 0,
        .session_id = session,
        .timestamp_ms = 0,
        .samples = 0,
        .sample_rate = REC_SAMPLE_RATE_HZ,
    };
    // 静态缓存(只在 capture_task 里调用):避免在本就很大的采集栈帧上再叠 664 B。
    // 之前这些局部缓冲让 capture_task 的栈帧达到 2032 B(4096 B 任务栈),加上
    // ESP_LOGI 的 vsnprintf 路径(约 1.5 KB)会溢出并重启 —— 真机上按 OK 开始的
    // 那一刻就会看到设备反复重启。
    static uint8_t frame[REC_MAX_FRAME];
    const size_t n = rec_pkt_encode(frame, sizeof(frame), &pkt, NULL, 0);
    return n > 0 && queue_push(frame, n);
}

static bool push_end_frame(uint32_t session, rec_fmt_t fmt, uint32_t timestamp_ms)
{
    rec_pkt_t pkt = {
        .type = REC_PKT_END,
        .fmt = (uint8_t)fmt,
        .seq = 0,
        .session_id = session,
        .timestamp_ms = timestamp_ms,
        .samples = 0,
        .sample_rate = 0,
    };
    static uint8_t frame[REC_MAX_FRAME];   // 同上:静态缓存,降低任务栈占用
    const size_t n = rec_pkt_encode(frame, sizeof(frame), &pkt, NULL, 0);
    return n > 0 && queue_push(frame, n);
}

// ---------------------------------------------------------------------------
// 采集任务:所有 BSP 音频调用(阻塞)都只发生在这里
// ---------------------------------------------------------------------------
static void capture_task(void *arg)
{
    (void)arg;
    // 这三块缓冲放静态区而不是任务栈:它们是本任务独占的(单实例、串行使用),
    // 放栈上会让 capture_task 的栈帧达到 2032 B —— 4096 B 任务栈再叠加
    // bsp_audio_set_format 与 ESP_LOGI 的 vsnprintf 调用链就会栈溢出重启。
    static int16_t pcm[REC_CHUNK_SAMPLES];
    static uint8_t payload[REC_MAX_PAYLOAD];
    static uint8_t frame[REC_MAX_FRAME];
    uint16_t seq = 0;
    uint32_t frame_index = 0;
    uint32_t read_fail = 0;
    uint8_t applied_gain = 0xFF;
    uint8_t settle = 0;      // >0 时丢弃刚打开/唤醒 codec 的瞬态块
    uint8_t soft_rem = 0;    // 0 或 3:硬件 6 dB 档之外的 3 dB 软件余量
    rec_adpcm_state_t adpcm;
    rec_adpcm_state_init(&adpcm);

    for (;;) {
        // 1) 处理命令(非阻塞,保证采集循环不被拖住)
        cap_cmd_msg_t cmd;
        while (xQueueReceive(s_cmdq, &cmd, 0) == pdTRUE) {
            switch (cmd.type) {
                case CMD_START: {
                    if (s_state != ENG_IDLE) break;   // 正在录音/暂停/收尾:忽略
                    s_fmt = (rec_fmt_t)cmd.fmt;
                    s_gain_db = cmd.gain;
                    if (bsp_audio_init() != ESP_OK) {
                        ESP_LOGE(TAG, "bsp_audio_init 失败,本次录音无音频输入");
                    }
                    if (s_audio_sleeping) {
                        (void)bsp_audio_wake();
                        s_audio_sleeping = false;
                    }
                    if (bsp_audio_set_format(REC_SAMPLE_RATE_HZ, 16, 1) != ESP_OK) {
                        ESP_LOGE(TAG, "音频格式设置失败");
                    }
                    // ES8311 的 MIC PGA 只有 6 dB 档;UI 是 3 dB 步进 → 硬件取 6 dB
                    // 整数倍,余下的 3 dB 在采集中用软件增益补(见下)。
                    {
                        const uint8_t hw = (uint8_t)((s_gain_db / 6u) * 6u);
                        (void)bsp_audio_set_mic_gain(hw);
                        applied_gain = s_gain_db;
                        soft_rem = (uint8_t)(s_gain_db - hw);
                    }
                    settle = REC_SETTLE_FRAMES;   // 丢弃 codec 打开瞬态

                    s_session_id = (uint32_t)esp_random() | 1u;   // 非 0,作为服务器端的会话键
                    seq = 0;
                    frame_index = 0;
                    rec_adpcm_state_init(&adpcm);          // 新录音:步长索引从 0 开始
                    s_fin_ack = false;
                    s_finish_pct = 0;
                    s_end_sent = false;
                    s_fin_total = 0;
                    s_fin_done = 0;
                    s_fin_start_us = 0;
                    s_end_sent_us = 0;
                    queue_clear();
                    push_start_frame(s_session_id, s_fmt);

                    s_state = ENG_RECORDING;
                    ESP_LOGI(TAG, "开始录音 session=0x%08lx fmt=%s gain=%u dB (PGA %u + 软件 %u)",
                             (unsigned long)s_session_id,
                             s_fmt == REC_FMT_PCM16 ? "PCM16" : "IMA-ADPCM",
                             (unsigned)s_gain_db,
                             (unsigned)((s_gain_db / 6u) * 6u), (unsigned)soft_rem);
                    break;
                }
                case CMD_PAUSE:
                    if (s_state == ENG_RECORDING) {
                        s_state = ENG_PAUSED;
                        (void)bsp_audio_sleep();
                        s_audio_sleeping = true;
                        ESP_LOGI(TAG, "暂停录音(codec 已休眠)");
                    }
                    break;
                case CMD_RESUME:
                    if (s_state == ENG_PAUSED) {
                        (void)bsp_audio_wake();
                        s_audio_sleeping = false;
                        (void)bsp_audio_set_format(REC_SAMPLE_RATE_HZ, 16, 1);
                        {
                            const uint8_t hw = (uint8_t)((s_gain_db / 6u) * 6u);
                            (void)bsp_audio_set_mic_gain(hw);
                            applied_gain = s_gain_db;
                            soft_rem = (uint8_t)(s_gain_db - hw);
                        }
                        settle = REC_SETTLE_FRAMES;   // 唤醒后同样丢弃瞬态
                        s_state = ENG_RECORDING;
                        ESP_LOGI(TAG, "继续录音");
                    }
                    break;
                case CMD_FINISH:
                    if (s_state == ENG_RECORDING || s_state == ENG_PAUSED) {
                        // 先发布 FINISHING 与计时起点、再入队 END。END 一旦入队,
                        // net_task 可能立刻发出并写 s_end_sent_us;若之后才把
                        // s_end_sent_us 清 0,它会被误判成"已经过了 5 s" → 2 ms 就报
                        // FIN_ACK 超时(真机已复现)。顺序不能反。
                        s_fin_ack = false;
                        s_finish_pct = 0;
                        s_end_sent = false;
                        s_end_sent_us = 0;
                        s_fin_total = 0;
                        s_fin_done = 0;
                        s_fin_start_us = esp_timer_get_time();
                        s_state = ENG_FINISHING;

                        // END 时间戳 = 已采集帧的结束时刻;样本数不再携带(服务器按帧累计)
                        push_end_frame(s_session_id, s_fmt, (uint32_t)frame_index * 20u);
                        if (!s_audio_sleeping) {
                            (void)bsp_audio_sleep();
                            s_audio_sleeping = true;
                        }
                        ESP_LOGI(TAG, "结束录音:已采 %lu 帧(读失败 %lu 次),队列 %u%%,丢帧累计 %lu,等待 FIN_ACK",
                                 (unsigned long)frame_index, (unsigned long)read_fail,
                                 (unsigned)queue_pct(), (unsigned long)queue_dropped());
                    }
                    break;
                case CMD_GAIN:
                    s_gain_db = cmd.gain;
                    break;
                default:
                    break;
            }
        }

        // 2) 采集一个 20 ms 块
        if (s_state == ENG_RECORDING) {
            if (s_gain_db != applied_gain && s_gain_db <= 30) {
                applied_gain = s_gain_db;
                const uint8_t hw = (uint8_t)((applied_gain / 6u) * 6u);
                soft_rem = (uint8_t)(applied_gain - hw);
                (void)bsp_audio_set_mic_gain(hw);
                ESP_LOGI(TAG, "增益=%u dB (PGA %u dB + 软件 %u dB)",
                         (unsigned)applied_gain, (unsigned)hw, (unsigned)soft_rem);
            }
            if (bsp_audio_read(pcm, sizeof(pcm)) != ESP_OK) {
                read_fail++;
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            // 打开/唤醒后的强瞬态(实测 RMS 2.7 万、削顶 32767)不进入 WAV。
            if (settle > 0) {
                settle--;
                continue;
            }
            // 硬件 6 dB 档之外的 3 dB 余量:×10^(3/20)≈1.4125(Q15 = 46286/32768)。
            if (soft_rem) {
                for (int i = 0; i < REC_CHUNK_SAMPLES; i++) {
                    int32_t v = ((int32_t)pcm[i] * 46286) >> 15;
                    if (v > 32767) v = 32767;
                    else if (v < -32768) v = -32768;
                    pcm[i] = (int16_t)v;
                }
            }
            // 状态可能在阻塞读期间被命令改变?不会:命令只在上面处理,本任务单线程。
            uint8_t vu[REC_VU_BANDS];
            rec_vu_levels(pcm, REC_CHUNK_SAMPLES, vu);
            portENTER_CRITICAL(&s_vu_mux);
            memcpy(s_vu, vu, sizeof(s_vu));
            portEXIT_CRITICAL(&s_vu_mux);

            size_t plen;
            if (s_fmt == REC_FMT_PCM16) {
                memcpy(payload, pcm, sizeof(pcm));
                plen = sizeof(pcm);
            } else {
                plen = rec_adpcm_encode(&adpcm, pcm, REC_CHUNK_SAMPLES, payload, sizeof(payload));
                if (plen == 0) continue;   // 编码失败(不应发生):跳过这一块
            }

            rec_pkt_t pkt = {
                .type = REC_PKT_AUDIO,
                .fmt = (uint8_t)s_fmt,
                .seq = seq++,
                .session_id = s_session_id,
                .timestamp_ms = (uint32_t)frame_index * 20u,
                .samples = REC_CHUNK_SAMPLES,
                .sample_rate = 0,
            };
            const size_t n = rec_pkt_encode(frame, sizeof(frame), &pkt, payload, plen);
            if (n > 0) queue_push(frame, n);
            frame_index++;
        } else {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

// ---------------------------------------------------------------------------
// 网络任务: 排空队列 → 发送;跟踪 FINISHING 的排空进度与超时
// ---------------------------------------------------------------------------
static void net_task(void *arg)
{
    (void)arg;
    static uint8_t frame[REC_MAX_FRAME];   // 本任务独占;放静态区避免 688 B 栈帧
    bool finishing_active = false;

    for (;;) {
        bool sent_any = false;

        // 进入 FINISHING 的第一次:记录队列总量作为进度分母(此时 capture_task 已停止生产)
        if (s_state == ENG_FINISHING && !finishing_active) {
            finishing_active = true;
            uint32_t total = 0;
            if (xSemaphoreTake(s_queue_lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                total = (uint32_t)s_queue.count;
                xSemaphoreGive(s_queue_lock);
            }
            s_fin_total = total;
            s_fin_done = 0;
        } else if (s_state != ENG_FINISHING) {
            finishing_active = false;
        }

        // 连接正常且队列非空:发送一帧
        if (s_ws_connected && s_ws) {
            size_t len = 0;
            if (queue_pop(frame, sizeof(frame), &len)) {
                const int64_t send_t0 = esp_timer_get_time();
                const int r = esp_websocket_client_send_bin(s_ws, (const char *)frame, (int)len,
                                                            pdMS_TO_TICKS(2000));
                const int64_t send_us = esp_timer_get_time() - send_t0;
                if (send_us > 200000) {
                    ESP_LOGW(TAG, "send_bin 慢: %lld ms (len=%u)",
                             (long long)(send_us / 1000), (unsigned)len);
                }
                if (r < 0) {
                    ESP_LOGW(TAG, "WebSocket 发送失败(%d),该帧丢弃", r);
                } else {
                    sent_any = true;
                    if (frame[3] == REC_PKT_END) {
                        s_end_sent = true;
                        s_end_sent_us = esp_timer_get_time();
                    }
                    if (s_state == ENG_FINISHING) {
                        s_fin_done++;
                    }
                }
            }
        }

        // FINISHING 的进度与收尾
        if (s_state == ENG_FINISHING) {
            int64_t now = esp_timer_get_time();
            uint32_t pct = 0;
            if (s_end_sent) pct = 95;
            else if (s_fin_total > 0) {
                uint32_t v = (uint32_t)(90u * s_fin_done / s_fin_total);
                pct = v > 90u ? 90u : v;
            }

            const bool acked = s_fin_ack;
            const bool ack_timeout = s_end_sent && (now - s_end_sent_us > 5LL * 1000000LL);
            const bool overall_timeout = (now - s_fin_start_us > 15LL * 1000000LL);

            if (acked || ack_timeout || overall_timeout) {
                if (acked) {
                    ESP_LOGI(TAG, "服务器 FIN_ACK:上传完成");
                } else {
                    ESP_LOGW(TAG, "结束上传超时(%s),返回待机",
                             ack_timeout ? "FIN_ACK" : "连接/排队");
                }
                s_finish_pct = 100;
                s_state = ENG_IDLE;
                s_end_sent = false;
            } else {
                s_finish_pct = (uint8_t)pct;
            }
        }

        // 本圈没发出帧(空队列/未连接/等 ACK)就让出 CPU,避免在 FINISHING 上空转
        if (!sent_any) {
            vTaskDelay(pdMS_TO_TICKS(s_ws_connected ? 10 : 50));
        }
    }
}

// ---------------------------------------------------------------------------
// WebSocket 事件回调(运行在 esp_websocket_client 的任务里,只置标志)
// ---------------------------------------------------------------------------
static void ws_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    esp_websocket_event_data_t *ev = (esp_websocket_event_data_t *)data;

    switch (id) {
        case WEBSOCKET_EVENT_CONNECTED:
            s_ws_connected = true;
            ESP_LOGI(TAG, "WebSocket 已连接");
            break;
        case WEBSOCKET_EVENT_DISCONNECTED:
        case WEBSOCKET_EVENT_CLOSED:
        case WEBSOCKET_EVENT_ERROR:
            s_ws_connected = false;
            ESP_LOGW(TAG, "WebSocket 断开/错误,自动重连中");
            break;
        case WEBSOCKET_EVENT_DATA:
            if (ev && ev->op_code == 0x02 && ev->payload_offset == 0 &&
                ev->data_len >= REC_PKT_HDR_LEN) {
                rec_pkt_t pkt;
                if (rec_pkt_parse((const uint8_t *)ev->data_ptr, (size_t)ev->data_len, &pkt) &&
                    pkt.type == REC_PKT_FIN_ACK) {
                    s_fin_ack = true;
                }
            }
            break;
        default:
            break;
    }
}

// ---------------------------------------------------------------------------
// Wi-Fi(配网,见 wifi_prov.c)与 WebSocket 启动
// ---------------------------------------------------------------------------
// 当前生效的服务端地址: 网页配置保存到 NVS 的值优先, 否则编译期 APP_WS_URI。
static char s_ws_uri[96];

static bool engine_ws_connected_cb(void)
{
    return s_ws_connected;
}

static void ws_start(void)
{
    esp_websocket_client_config_t cfg = {
        .uri = s_ws_uri,
        // 断线自动重连(默认开启),用 2 s 的间隔;网络超时 5 s 避免任务挂死。
        .disable_auto_reconnect = false,
        .reconnect_timeout_ms = 2000,
        .network_timeout_ms = 5000,
        .task_stack = 4096,
    };
    s_ws = esp_websocket_client_init(&cfg);
    if (!s_ws) {
        ESP_LOGE(TAG, "esp_websocket_client_init 失败");
        return;
    }
    (void)esp_websocket_register_events(s_ws, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    const esp_err_t e = esp_websocket_client_start(s_ws);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_websocket_client_start 失败: %s", esp_err_to_name(e));
    } else {
        ESP_LOGI(TAG, "WebSocket 客户端已启动: %s", s_ws_uri);
    }
}

// ---------------------------------------------------------------------------
// 对外 API
// ---------------------------------------------------------------------------
esp_err_t recorder_engine_start(void)
{
    s_queue_lock = xSemaphoreCreateMutex();
    s_cmdq = xQueueCreate(8, sizeof(cap_cmd_msg_t));
    if (!s_queue_lock || !s_cmdq) {
        ESP_LOGE(TAG, "引擎同步对象创建失败");
        return ESP_ERR_NO_MEM;
    }
    rec_queue_init(&s_queue, &s_slot_mem[0][0], s_slot_len, REC_QUEUE_SLOTS, REC_MAX_FRAME);

    // 音频子系统初始化(只初始化 I2S/codec 对象,不打开 codec,省电)
    const esp_err_t ae = bsp_audio_init();
    if (ae != ESP_OK) {
        ESP_LOGW(TAG, "bsp_audio_init 失败(%s):将没有音频输入", esp_err_to_name(ae));
    }

    // 任务栈给足余量:采集任务会走 bsp_audio_* 与 ESP_LOG(vsnprintf 约 1.5 KB),
    // 4096 B 在真机上按 OK 开始录音时会栈溢出重启(已复现并改为 6144 B + 静态缓冲)。
    xTaskCreate(capture_task, "rec_cap", 6144, NULL, 5, NULL);
    xTaskCreate(net_task, "rec_net", 6144, NULL, 4, NULL);

    // Wi-Fi: NVS 里保存了凭据就用 STA 连接;没有就用配网热点 "AI Pass REC"
    // (192.168.4.1) + 网页配网(见 wifi_prov.h)。APP_WIFI_SSID/PASSWORD 已不再使用。
    if (wifi_prov_start() != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi 启动失败,本轮无网络(界面显示离线)");
    }
    // 网页配置页需要查询 WS 连接状态(显示 + 测试结果里带上“当前 WebSocket 是否已连接”)。
    wifi_prov_set_ws_status_provider(engine_ws_connected_cb);

    // 服务端地址: 设备网页配置保存到 NVS 的值优先, 没保存则用编译期 APP_WS_URI。
    if (!wifi_prov_load_ws_uri(s_ws_uri, sizeof(s_ws_uri))) {
        strncpy(s_ws_uri, APP_WS_URI, sizeof(s_ws_uri) - 1);
        s_ws_uri[sizeof(s_ws_uri) - 1] = '\0';
    }
    if (s_ws_uri[0] != '\0') {
        ws_start();
    } else {
        ESP_LOGW(TAG, "服务端地址未配置(网页配置/APP_WS_URI 均为空),不连接服务器");
    }
    return ESP_OK;
}

void recorder_engine_start_record(rec_fmt_t fmt, uint8_t gain_db)
{
    const cap_cmd_msg_t cmd = { .type = CMD_START, .fmt = (uint8_t)fmt, .gain = gain_db };
    (void)xQueueSend(s_cmdq, &cmd, 0);
}

void recorder_engine_pause(void)
{
    const cap_cmd_msg_t cmd = { .type = CMD_PAUSE };
    (void)xQueueSend(s_cmdq, &cmd, 0);
}

void recorder_engine_resume(void)
{
    const cap_cmd_msg_t cmd = { .type = CMD_RESUME };
    (void)xQueueSend(s_cmdq, &cmd, 0);
}

void recorder_engine_finish(void)
{
    const cap_cmd_msg_t cmd = { .type = CMD_FINISH };
    (void)xQueueSend(s_cmdq, &cmd, 0);
}

void recorder_engine_set_gain(uint8_t gain_db)
{
    const cap_cmd_msg_t cmd = { .type = CMD_GAIN, .gain = gain_db };
    (void)xQueueSend(s_cmdq, &cmd, 0);
}

void recorder_engine_get_status(rec_engine_status_t *out)
{
    if (!out) return;
    out->ws_connected = s_ws_connected;
    out->buffer_pct = queue_pct();
    out->finishing = (s_state == ENG_FINISHING);
    out->finish_pct = s_finish_pct;
    portENTER_CRITICAL(&s_vu_mux);
    memcpy(out->vu, s_vu, sizeof(out->vu));
    portEXIT_CRITICAL(&s_vu_mux);
}

void recorder_engine_enter_provision(void)
{
    wifi_prov_request_ap_mode();
}

bool recorder_engine_is_provisioning(void)
{
    return wifi_prov_is_ap_active();
}

bool recorder_engine_get_ws_uri(char *out, size_t out_size)
{
    if (!out || out_size == 0) {
        return false;
    }
    out[0] = '\0';
    if (s_ws_uri[0] == '\0') {
        return false;
    }
    strncpy(out, s_ws_uri, out_size - 1);
    out[out_size - 1] = '\0';
    return true;
}

bool recorder_engine_get_sta_ip(char *out, size_t out_size)
{
    return wifi_prov_get_sta_ip(out, out_size);
}
