// main/recorder_core.c —— 实时联网录音机的纯逻辑实现(无 ESP-IDF/LVGL 依赖)。
//
// 帧格式(小端):
//   off  size  field
//   0    2     magic 'A','P'
//   2    1     version (1)
//   3    1     type (1=START, 2=AUDIO, 3=END, 0x11=FIN_ACK)
//   4    1     format (0=PCM16, 1=IMA-ADPCM)
//   5    1     reserved (0)
//   6    2     seq
//   8    4     session_id
//   12   4     timestamp_ms
//   16   2     samples
//   18   2     payload_len
//   20   4     sample_rate (START 帧为 16000,其他为 0)
//   24   N     payload
//
// 服务器参考实现见 tools/recorder_server.py,必须与本文件逐字节一致。
#include "recorder_core.h"

#include <stdio.h>
#include <string.h>

// ============================================================================
// 帧头编解码
// ============================================================================

// 小端读写辅助。不用 memcpy 到结构体,避免编译器对齐/填充带来的歧义。
static void put_u16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)(v >> 8);
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFF);
    p[1] = (uint8_t)((v >> 8) & 0xFF);
    p[2] = (uint8_t)((v >> 16) & 0xFF);
    p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static uint16_t get_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

size_t rec_pkt_encode(uint8_t *out, size_t cap, const rec_pkt_t *pkt,
                      const void *payload, size_t payload_len)
{
    if (out == NULL || pkt == NULL) return 0;
    if (payload_len > REC_MAX_PAYLOAD || payload_len > 0xFFFF) return 0;
    if (pkt->fmt > REC_FMT_ADPCM || pkt->type == 0) return 0;
    const size_t total = REC_PKT_HDR_LEN + payload_len;
    if (cap < total) return 0;

    out[0] = REC_MAGIC0;
    out[1] = REC_MAGIC1;
    out[2] = REC_PROTOCOL_VERSION;
    out[3] = pkt->type;
    out[4] = pkt->fmt;
    out[5] = 0;
    put_u16(out + 6, pkt->seq);
    put_u32(out + 8, pkt->session_id);
    put_u32(out + 12, pkt->timestamp_ms);
    put_u16(out + 16, pkt->samples);
    put_u16(out + 18, (uint16_t)payload_len);
    put_u32(out + 20, (pkt->type == REC_PKT_START) ? pkt->sample_rate : 0);
    if (payload_len > 0 && payload != NULL) {
        memcpy(out + REC_PKT_HDR_LEN, payload, payload_len);
    }
    return total;
}

bool rec_pkt_parse(const uint8_t *buf, size_t len, rec_pkt_t *out)
{
    if (buf == NULL || out == NULL || len < REC_PKT_HDR_LEN) return false;
    if (buf[0] != REC_MAGIC0 || buf[1] != REC_MAGIC1) return false;
    if (buf[2] != REC_PROTOCOL_VERSION) return false;

    rec_pkt_t pkt;
    pkt.type = buf[3];
    pkt.fmt = buf[4];
    pkt.seq = get_u16(buf + 6);
    pkt.session_id = get_u32(buf + 8);
    pkt.timestamp_ms = get_u32(buf + 12);
    pkt.samples = get_u16(buf + 16);
    pkt.payload_len = get_u16(buf + 18);
    pkt.sample_rate = get_u32(buf + 20);

    // 只接受自洽的帧:头部声明了负载但实际长度不够时返回 false,不越界读。
    if ((size_t)pkt.payload_len > len - REC_PKT_HDR_LEN) return false;
    *out = pkt;
    return true;
}

// ============================================================================
// IMA-ADPCM 4-bit 编解码
// ============================================================================
// 表来自 IMA 标准(与常见 ADPCM 实现一致)。step 越大,量化越粗。
static const int8_t s_index_table[16] = {
    -1, -1, -1, -1, 2, 4, 6, 8,
    -1, -1, -1, -1, 2, 4, 6, 8,
};

static const int16_t s_step_table[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,
    23,    25,    28,    31,    34,    37,    41,    45,    50,    55,    60,    66,
    73,    80,    88,    97,    107,   118,   130,   143,   157,   173,   190,   209,
    230,   253,   279,   307,   337,   371,   408,   449,   494,   544,   598,   658,
    724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,
    7132,  7845,  8630,  9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350,
    22385, 24623, 27086, 29794, 32767,
};

static int16_t clamp_predictor(int32_t v)
{
    if (v > 32767) return 32767;
    if (v < -32768) return -32768;
    return (int16_t)v;
}

// 用 4-bit 码更新预测值与步长索引。编解码共用,保证端到端一致。
static int16_t adpcm_step(int16_t predictor, int index, uint8_t code, int *new_index)
{
    const int32_t step = s_step_table[index];
    int32_t delta = step >> 3;
    if (code & 4) delta += step;
    if (code & 2) delta += step >> 1;
    if (code & 1) delta += step >> 2;

    int32_t pred = predictor;
    if (code & 8) pred -= delta;
    else pred += delta;

    int idx = index + s_index_table[code & 0x0F];
    if (idx < 0) idx = 0;
    if (idx > 88) idx = 88;
    *new_index = idx;
    return clamp_predictor(pred);
}

void rec_adpcm_state_init(rec_adpcm_state_t *st)
{
    if (st) st->index = 0;
}

size_t rec_adpcm_encode(rec_adpcm_state_t *st, const int16_t *pcm, size_t n,
                        uint8_t *out, size_t cap)
{
    if (st == NULL || pcm == NULL || out == NULL || n == 0 || (n % 2) != 0) return 0;
    const size_t need = 4 + n / 2;
    if (cap < need) return 0;

    // 块头:初始预测值 = 第一个采样,步长索引沿用上一块末尾的值(块间自适应连续);
    // 非法索引(被破坏的状态)归零重来,避免越界读表。
    int16_t predictor = pcm[0];
    int index = st->index;
    if (index < 0 || index > 88) index = 0;
    out[0] = (uint8_t)((uint16_t)predictor & 0xFF);
    out[1] = (uint8_t)((uint16_t)predictor >> 8);
    out[2] = (uint8_t)index;
    out[3] = 0;

    // 第 1 个采样之后的每个采样各编码成 4 bit;低 nibble 先。
    // 共 n-1 个 nibble,占 (n)/2 字节(n 为偶数时最后一个高 nibble 空置为 0)。
    size_t out_pos = 4;
    uint8_t packed = 0;
    int nibble_count = 0;
    for (size_t i = 1; i < n; i++) {
        const int32_t step = s_step_table[index];
        int32_t diff = (int32_t)pcm[i] - predictor;
        uint8_t code = 0;
        if (diff < 0) {
            code = 8;
            diff = -diff;
        }
        if (diff >= step) {
            code |= 4;
            diff -= step;
        }
        if (diff >= (step >> 1)) {
            code |= 2;
            diff -= step >> 1;
        }
        if (diff >= (step >> 2)) {
            code |= 1;
        }
        int next_index = 0;
        predictor = adpcm_step(predictor, index, code, &next_index);
        index = next_index;

        if ((nibble_count % 2) == 0) {
            packed = code & 0x0F;
        } else {
            packed |= (uint8_t)((code & 0x0F) << 4);
            out[out_pos++] = packed;
        }
        nibble_count++;
    }
    if ((nibble_count % 2) == 1) {
        out[out_pos++] = packed;    // 最后一个空出的高 nibble 写 0
    }
    st->index = index;              // 步长索引跨块保留(index 始终在 0..88)
    return out_pos;                 // == 4 + n/2
}

size_t rec_adpcm_decode(const uint8_t *in, size_t len, size_t samples,
                        int16_t *out, size_t out_cap)
{
    if (in == NULL || out == NULL || len < 4 || samples == 0) return 0;
    if (samples > 1 && 4 + (samples - 1 + 1) / 2 > len) return 0;  // nibble 不够
    if (out_cap < samples) return 0;

    int16_t predictor = (int16_t)((uint16_t)in[0] | ((uint16_t)in[1] << 8));
    int index = in[2];
    if (index > 88) return 0;               // 非法步长索引:数据损坏或不是本格式
    out[0] = predictor;

    size_t pos = 1;
    const size_t nibbles = samples - 1;
    for (size_t k = 0; k < nibbles; k++) {
        const uint8_t byte = in[4 + k / 2];
        const uint8_t code = (uint8_t)((byte >> ((k % 2) * 4)) & 0x0F);
        int next_index = 0;
        predictor = adpcm_step(predictor, index, code, &next_index);
        index = next_index;
        out[pos++] = predictor;
    }
    return pos;
}

// ============================================================================
// 16 段电平
// ============================================================================
// 整数平方根(逐位法),C3 无 FPU,避免 sqrt 软浮点开销。
static uint32_t isqrt_u64(uint64_t x)
{
    uint64_t res = 0;
    uint64_t bit = 1ULL << 62;
    while (bit > x) bit >>= 2;
    while (bit != 0) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return (uint32_t)res;
}

void rec_vu_levels(const int16_t *pcm, size_t n, uint8_t levels[REC_VU_BANDS])
{
    if (levels == NULL) return;
    if (pcm == NULL || n < REC_VU_BANDS) {
        memset(levels, 0, REC_VU_BANDS);
        return;
    }
    const size_t seg = n / REC_VU_BANDS;
    for (size_t b = 0; b < REC_VU_BANDS; b++) {
        uint64_t sum = 0;
        const int16_t *p = pcm + b * seg;
        for (size_t i = 0; i < seg; i++) {
            const int32_t v = p[i];
            sum += (uint64_t)(v * v);
        }
        const uint32_t rms = isqrt_u64(sum / seg);
        // 满量程 32768;RMS 6000 视为满格(经验值:语音在 12~30 dB 增益下的典型电平)。
        uint32_t level = (rms * 100U) / 6000U;
        if (level > 100) level = 100;
        levels[b] = (uint8_t)level;
    }
}

// ============================================================================
// 有界帧队列
// ============================================================================

void rec_queue_init(rec_queue_t *q, uint8_t *slots, uint16_t *lens,
                    size_t nslots, size_t slot_size)
{
    if (q == NULL) return;
    memset(q, 0, sizeof(*q));
    q->slots = slots;
    q->lens = lens;
    q->nslots = nslots;
    q->slot_size = slot_size;
    q->head = 0;
    q->count = 0;
    q->dropped = 0;
}

bool rec_queue_push(rec_queue_t *q, const void *frame, size_t len)
{
    if (q == NULL || frame == NULL) return false;
    if (len == 0 || len > q->slot_size || len > 0xFFFF) return false;
    if (q->nslots == 0) return false;

    // 队列满:丢最旧的一帧(实时流优先保留最新音频)。
    if (q->count == q->nslots) {
        q->head = (q->head + 1) % q->nslots;
        q->count--;
        q->dropped++;
    }
    const size_t tail = (q->head + q->count) % q->nslots;
    memcpy(q->slots + tail * q->slot_size, frame, len);
    q->lens[tail] = (uint16_t)len;
    q->count++;
    return true;
}

bool rec_queue_pop(rec_queue_t *q, void *out, size_t out_cap, size_t *len)
{
    if (q == NULL || out == NULL || len == NULL || q->count == 0) return false;
    const size_t n = q->lens[q->head];
    if (n > out_cap) return false;
    memcpy(out, q->slots + q->head * q->slot_size, n);
    q->head = (q->head + 1) % q->nslots;
    q->count--;
    *len = n;
    return true;
}

uint8_t rec_queue_fill_pct(const rec_queue_t *q)
{
    if (q == NULL || q->nslots == 0) return 0;
    return (uint8_t)((q->count * 100U) / q->nslots);
}

// ============================================================================
// 时间格式化
// ============================================================================

void rec_format_hms(uint32_t seconds, char *out, size_t len)
{
    if (out == NULL || len == 0) return;
    const uint32_t h = seconds / 3600U;
    const uint32_t m = (seconds % 3600U) / 60U;
    const uint32_t s = seconds % 60U;
    (void)snprintf(out, len, "%02lu:%02lu:%02lu",
                   (unsigned long)h, (unsigned long)m, (unsigned long)s);
}
