// main/recorder_core.h —— 实时联网录音机的纯逻辑(与 ESP-IDF/LVGL 无关,可主机单测)。
//
// 这里只有四类不依赖硬件的东西:
//   1) WebSocket 二进制帧的编解码(protocol header + payload);
//   2) IMA-ADPCM 4-bit 编码器与参考解码器(测试/服务器对齐用);
//   3) 16 段电平计算(界面的 VU 柱);
//   4) 帧队列(有界,满了丢最旧帧,保证"实时优先")与时间格式化。
//
// 约定:所有多字节字段都是小端序(LE)。采样率 16 kHz、16 bit、单声道。
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define REC_SAMPLE_RATE_HZ   16000
#define REC_CHUNK_SAMPLES    320                 // 20 ms @16 kHz,每个 WebSocket 帧一次
#define REC_VU_BANDS         16
#define REC_PKT_HDR_LEN      24
#define REC_MAX_PAYLOAD      (REC_CHUNK_SAMPLES * 2)   // PCM16 是最大负载(640 B)
#define REC_MAX_FRAME        (REC_PKT_HDR_LEN + REC_MAX_PAYLOAD)

#define REC_MAGIC0           'A'
#define REC_MAGIC1           'P'
#define REC_PROTOCOL_VERSION 1

typedef enum {
    REC_FMT_PCM16 = 0,   // 16 kHz / 16 bit 单声道 PCM:32 KB/s
    REC_FMT_ADPCM = 1,   // 16 kHz / 4 bit 单声道 IMA-ADPCM:约 8.2 KB/s(每帧带 4 B 块头)
} rec_fmt_t;

typedef enum {
    REC_PKT_START   = 1,    // 设备 → 服务器:开始一段新录音(session_id 唯一)
    REC_PKT_AUDIO   = 2,    // 设备 → 服务器:一帧音频(20 ms)
    REC_PKT_END     = 3,    // 设备 → 服务器:本段结束
    REC_PKT_FIN_ACK = 0x11, // 服务器 → 设备:确认收到 END
} rec_pkt_type_t;

// 解析后的帧头。字段含义:
//   type          rec_pkt_type_t
//   fmt           rec_fmt_t(START/AUDIO 有效)
//   seq           20 ms 音频帧序号,从 0 递增(START/END 固定 0)
//   session_id    本次录音随机 ID;重连后用同一个 ID,服务器据此续写同一文件
//   timestamp_ms  该帧首采样相对录音开始的毫秒数
//   samples       该帧代表的采样数(16000 Hz 单声道);START/END 为 0
//   payload_len   负载字节数
//   sample_rate   START 帧填 16000;其他帧为 0
typedef struct {
    uint8_t  type;
    uint8_t  fmt;
    uint16_t seq;
    uint32_t session_id;
    uint32_t timestamp_ms;
    uint32_t sample_rate;
    uint16_t samples;
    uint16_t payload_len;
} rec_pkt_t;

// 编码一个完整帧(头 + 负载)到 out。cap 不足或参数非法返回 0;成功返回总字节数。
size_t rec_pkt_encode(uint8_t *out, size_t cap, const rec_pkt_t *pkt,
                      const void *payload, size_t payload_len);

// 解析帧头。只检查魔数/版本/长度自洽(header + payload_len <= len),不复制负载。
// 成功返回 true。
bool rec_pkt_parse(const uint8_t *buf, size_t len, rec_pkt_t *out);

// ---- IMA-ADPCM 4-bit ------------------------------------------------------
// 每帧一个自包含块:4 字节块头 [int16 起始预测值 LE][u8 步长索引][u8 保留 0]
// + 其余采样各 4 bit(低 nibble 先),总长 4 + samples/2(偶数采样)。预测值即第 0 个
// 采样;块内每个 nibble 解出一个采样。
//
// 编码器在块与块之间保留自适应步长索引(否则每 20 ms 都从 index=0 重新收敛,
// 语音开头的瞬态会被压成台阶);预测值每个块都用该块第 0 个采样重置。因此每帧
// 仍可独立解码(块头包含解码所需的全部状态),但连续解码时下一帧从自己的块头
// 继续,不会累积漂移。
typedef struct {
    int index;   // 当前步长索引 0..88,跨块保留
} rec_adpcm_state_t;

// 复位编码状态(index = 0)。每次开始新录音时调用。
void rec_adpcm_state_init(rec_adpcm_state_t *st);

// 编码一帧。成功返回写入字节数(固定 4 + n/2);n 为奇数/超过 cap 时返回 0。
size_t rec_adpcm_encode(rec_adpcm_state_t *st, const int16_t *pcm, size_t n,
                        uint8_t *out, size_t cap);

// 参考解码(主机测试与服务器实现对齐用)。samples 取自帧头(REC_PKT_AUDIO 的
// samples 字段):块头 1 个采样 + (samples-1) 个 nibble,因此不能只按 len 反推
// (n 为偶数时最后一个 nibble 是补零的填充位)。返回还原出的采样数;
// 数据不足、块头索引非法或 out_cap 不足返回 0。
size_t rec_adpcm_decode(const uint8_t *in, size_t len, size_t samples,
                        int16_t *out, size_t out_cap);

// ---- 16 段电平 ------------------------------------------------------------
// 把一帧 PCM 均分 16 段,每段算 RMS 并映射到 0..100(界面 VU 柱的输入)。
// 纯时域幅度包络,不是频谱:没有 FFT,CPU 只做一次平方和/平方根。
void rec_vu_levels(const int16_t *pcm, size_t n, uint8_t levels[REC_VU_BANDS]);

// ---- 有界帧队列 -----------------------------------------------------------
// 槽位数由调用方(引擎)按内存预算决定;本模块只要求提供 slots/lens 存储。

// 队列由调用方提供存储;每槽 slot_size 字节,需 >= REC_MAX_FRAME。
// 生产者在采集任务,消费者在发送任务,双方必须在外部互斥。
typedef struct {
    uint8_t  *slots;      // nslots * slot_size
    uint16_t *lens;       // 每槽长度
    size_t    nslots;
    size_t    slot_size;
    size_t    head;       // 下一个要读的槽
    size_t    count;      // 当前帧数
    uint32_t  dropped;    // 因队列满被丢掉的旧帧数
} rec_queue_t;

void rec_queue_init(rec_queue_t *q, uint8_t *slots, uint16_t *lens,
                    size_t nslots, size_t slot_size);

// 入队一帧。队列满时丢掉最旧一帧腾位置(实时优先);返回 false 仅当
// frame 超过 slot_size。len > 0xFFFF 也返回 false。
bool rec_queue_push(rec_queue_t *q, const void *frame, size_t len);

// 出队一帧到 out。成功返回 true 并写 *len;空队列或 out_cap 不足返回 false。
bool rec_queue_pop(rec_queue_t *q, void *out, size_t out_cap, size_t *len);

// 当前占用百分比(按帧数),用于界面的 BUF % 与拥塞判定(>=80% 视为拥塞)。
uint8_t rec_queue_fill_pct(const rec_queue_t *q);

// ---- 时间格式化 -----------------------------------------------------------
// 秒 → "HH:MM:SS",写入 out(至少 9 字节)。
void rec_format_hms(uint32_t seconds, char *out, size_t len);
