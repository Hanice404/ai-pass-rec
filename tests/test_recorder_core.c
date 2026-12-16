// tests/test_recorder_core.c —— 录音机纯逻辑的主机测试(不依赖 ESP-IDF/LVGL)。
//
// 覆盖:帧头编解码、IMA-ADPCM 编解码往返质量、16 段电平、有界帧队列、时间格式化。
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "recorder_core.h"

static void test_format(void)
{
    char buf[16];
    rec_format_hms(0, buf, sizeof(buf));
    assert(strcmp(buf, "00:00:00") == 0);
    rec_format_hms(59, buf, sizeof(buf));
    assert(strcmp(buf, "00:00:59") == 0);
    rec_format_hms(60, buf, sizeof(buf));
    assert(strcmp(buf, "00:01:00") == 0);
    rec_format_hms(3661, buf, sizeof(buf));
    assert(strcmp(buf, "01:01:01") == 0);
    rec_format_hms(360000, buf, sizeof(buf));
    assert(strcmp(buf, "100:00:00") == 0);
}

static void test_packet(void)
{
    uint8_t payload[REC_CHUNK_SAMPLES * 2];
    for (size_t i = 0; i < sizeof(payload); i++) payload[i] = (uint8_t)i;
    uint8_t frame[REC_MAX_FRAME];

    rec_pkt_t pkt = {
        .type = REC_PKT_AUDIO, .fmt = REC_FMT_PCM16, .seq = 7,
        .session_id = 0x11223344, .timestamp_ms = 500, .samples = REC_CHUNK_SAMPLES,
        .sample_rate = 0,
    };
    const size_t n = rec_pkt_encode(frame, sizeof(frame), &pkt, payload, sizeof(payload));
    assert(n == REC_MAX_FRAME);

    rec_pkt_t out;
    assert(rec_pkt_parse(frame, n, &out));
    assert(out.type == REC_PKT_AUDIO);
    assert(out.fmt == REC_FMT_PCM16);
    assert(out.seq == 7);
    assert(out.session_id == 0x11223344);
    assert(out.timestamp_ms == 500);
    assert(out.samples == REC_CHUNK_SAMPLES);
    assert(out.payload_len == sizeof(payload));
    assert(out.sample_rate == 0);
    assert(memcmp(frame + REC_PKT_HDR_LEN, payload, sizeof(payload)) == 0);

    // START 帧携带采样率;END 帧负载长度为 0。
    rec_pkt_t start = { .type = REC_PKT_START, .fmt = REC_FMT_ADPCM, .seq = 0,
                        .session_id = 1, .timestamp_ms = 0, .samples = 0,
                        .sample_rate = REC_SAMPLE_RATE_HZ };
    const size_t s = rec_pkt_encode(frame, sizeof(frame), &start, NULL, 0);
    assert(s == REC_PKT_HDR_LEN);
    assert(rec_pkt_parse(frame, s, &out));
    assert(out.type == REC_PKT_START);
    assert(out.sample_rate == REC_SAMPLE_RATE_HZ);
    assert(out.payload_len == 0);

    // 非法输入:截断的帧 / 错误魔数 / 超长负载声明都必须拒绝。
    assert(!rec_pkt_parse(frame, REC_PKT_HDR_LEN - 1, &out));
    frame[0] = 'X';
    assert(!rec_pkt_parse(frame, s, &out));
    frame[0] = 'A';
    frame[18] = 0x80;   // payload_len = 128,但只给了 header 24 字节
    frame[19] = 0x00;
    assert(!rec_pkt_parse(frame, REC_PKT_HDR_LEN, &out));

    // 编码失败:缓冲区不足、负载超限。
    assert(rec_pkt_encode(frame, 8, &pkt, NULL, 0) == 0);
    assert(rec_pkt_encode(frame, sizeof(frame), &pkt, payload, REC_MAX_PAYLOAD + 2) == 0);
}

static void test_adpcm_roundtrip(void)
{
    // 1) 8 个连续帧的 440 Hz 正弦(幅值 10000)。编码器跨块保留步长索引,
    //    所以块与块衔接处的误差不会重新收敛;第 0 块开头的自适应爬升不计入 SNR。
    enum { FRAMES = 8 };
    static int16_t src[FRAMES][REC_CHUNK_SAMPLES];
    static int16_t dec[FRAMES][REC_CHUNK_SAMPLES];
    for (int f = 0; f < FRAMES; f++) {
        for (int i = 0; i < REC_CHUNK_SAMPLES; i++) {
            const long idx = (long)f * REC_CHUNK_SAMPLES + i;
            src[f][i] = (int16_t)(10000.0 * sin(2.0 * 3.141592653589793 * 440.0 * idx / 16000.0));
        }
    }

    rec_adpcm_state_t st;
    rec_adpcm_state_init(&st);
    uint8_t enc[4 + REC_CHUNK_SAMPLES / 2];

    double err2 = 0.0, sig2 = 0.0;
    int max_err = 0;
    for (int f = 0; f < FRAMES; f++) {
        const size_t en = rec_adpcm_encode(&st, src[f], REC_CHUNK_SAMPLES, enc, sizeof(enc));
        assert(en == 4 + REC_CHUNK_SAMPLES / 2);
        const size_t dn = rec_adpcm_decode(enc, en, REC_CHUNK_SAMPLES, dec[f], REC_CHUNK_SAMPLES);
        assert(dn == REC_CHUNK_SAMPLES);
        // 块头就是该块第 0 个采样,必须逐位还原。
        assert(dec[f][0] == src[f][0]);
        for (int i = 0; i < REC_CHUNK_SAMPLES; i++) {
            if (f == 0 && i < 20) continue;   // 初始步长索引的爬升段,不计入质量指标
            const int e = dec[f][i] - src[f][i];
            if (e < 0 ? -e > max_err : e > max_err) max_err = e < 0 ? -e : e;
            err2 += (double)e * (double)e;
            sig2 += (double)src[f][i] * (double)src[f][i];
        }
    }
    assert(sig2 > 0.0);
    const double snr_db = 10.0 * log10(sig2 / (err2 > 0.0 ? err2 : 1e-9));
    printf("ADPCM 440Hz: max_err=%d SNR=%.1f dB (8 frames)\n", max_err, snr_db);
    assert(max_err < 1500);
    assert(snr_db > 25.0);

    // 2) 全 0 输入:编码后解码应保持 0(自适应不会凭空产生大振幅)。
    static int16_t zeros[REC_CHUNK_SAMPLES];
    memset(zeros, 0, sizeof(zeros));
    rec_adpcm_state_init(&st);
    assert(rec_adpcm_encode(&st, zeros, REC_CHUNK_SAMPLES, enc, sizeof(enc)) ==
           4 + REC_CHUNK_SAMPLES / 2);
    assert(rec_adpcm_decode(enc, 4 + REC_CHUNK_SAMPLES / 2, REC_CHUNK_SAMPLES, dec[0],
                            REC_CHUNK_SAMPLES) == REC_CHUNK_SAMPLES);
    for (size_t i = 0; i < REC_CHUNK_SAMPLES; i++) assert(dec[0][i] == 0);

    // 3) 非法参数:奇数采样、缓冲区不足、非法块头索引。
    rec_adpcm_state_init(&st);
    assert(rec_adpcm_encode(&st, src[0], 3, enc, sizeof(enc)) == 0);
    assert(rec_adpcm_encode(&st, src[0], REC_CHUNK_SAMPLES, enc, 10) == 0);
    assert(rec_adpcm_encode(&st, src[0], REC_CHUNK_SAMPLES, enc, sizeof(enc)) ==
           4 + REC_CHUNK_SAMPLES / 2);
    enc[2] = 200;   // 步长索引 > 88
    assert(rec_adpcm_decode(enc, 4 + REC_CHUNK_SAMPLES / 2, REC_CHUNK_SAMPLES, dec[0],
                            REC_CHUNK_SAMPLES) == 0);
    // 4) 空状态/NULL 安全。
    assert(rec_adpcm_encode(NULL, src[0], REC_CHUNK_SAMPLES, enc, sizeof(enc)) == 0);
    assert(rec_adpcm_decode(NULL, 10, 10, dec[0], REC_CHUNK_SAMPLES) == 0);
}

static void test_vu_levels(void)
{
    int16_t pcm[REC_CHUNK_SAMPLES];
    uint8_t levels[REC_VU_BANDS];

    // 静音 → 全 0
    memset(pcm, 0, sizeof(pcm));
    rec_vu_levels(pcm, REC_CHUNK_SAMPLES, levels);
    for (int i = 0; i < REC_VU_BANDS; i++) assert(levels[i] == 0);

    // 大幅值正弦 → 满格(100,被钳制)。
    for (size_t i = 0; i < REC_CHUNK_SAMPLES; i++) pcm[i] = (int16_t)(20000.0 * sin(i * 0.3));
    rec_vu_levels(pcm, REC_CHUNK_SAMPLES, levels);
    for (int i = 0; i < REC_VU_BANDS; i++) assert(levels[i] == 100);

    // 中等幅值 → 约一半(幅值 3000 的正弦 RMS≈2121 → 2121*100/6000≈35);
    // 再减半后应约为原来的一半(取整误差 ±1 量级)。
    for (size_t i = 0; i < REC_CHUNK_SAMPLES; i++) pcm[i] = (int16_t)(3000.0 * sin(i * 0.3));
    rec_vu_levels(pcm, REC_CHUNK_SAMPLES, levels);
    const uint8_t mid = levels[0];
    assert(mid > 20 && mid < 60);
    for (size_t i = 0; i < REC_CHUNK_SAMPLES; i++) pcm[i] /= 2;
    rec_vu_levels(pcm, REC_CHUNK_SAMPLES, levels);
    assert(levels[0] > 0);
    assert(levels[0] + 2 >= mid / 2 && levels[0] <= mid / 2 + 2);

    // 采样数不足 16 段时安全清零。
    memset(levels, 0xAA, sizeof(levels));
    rec_vu_levels(pcm, 4, levels);
    for (int i = 0; i < REC_VU_BANDS; i++) assert(levels[i] == 0);
}

static void test_queue(void)
{
    uint8_t slots[4][REC_MAX_FRAME];
    uint16_t lens[4];
    rec_queue_t q;
    rec_queue_init(&q, &slots[0][0], lens, 4, REC_MAX_FRAME);

    uint8_t frame[REC_MAX_FRAME];
    size_t out_len = 0;

    // 空队列 pop 失败。
    assert(!rec_queue_pop(&q, frame, sizeof(frame), &out_len));
    assert(rec_queue_fill_pct(&q) == 0);

    // 压入 6 帧(容量 4):应丢弃最旧的两帧,保留 2..5,drop 计数 = 2。
    for (uint8_t i = 0; i < 6; i++) {
        memset(frame, i, 8);
        assert(rec_queue_push(&q, frame, 8));
    }
    assert(q.count == 4);
    assert(q.dropped == 2);
    assert(rec_queue_fill_pct(&q) == 100);

    for (uint8_t i = 2; i < 6; i++) {
        assert(rec_queue_pop(&q, frame, sizeof(frame), &out_len));
        assert(out_len == 8);
        assert(frame[0] == i);
    }
    assert(!rec_queue_pop(&q, frame, sizeof(frame), &out_len));
    assert(rec_queue_fill_pct(&q) == 0);

    // 帧超过槽大小、零长度都拒绝。
    assert(!rec_queue_push(&q, frame, REC_MAX_FRAME + 1));
    assert(!rec_queue_push(&q, frame, 0));

    // 输出缓冲不足时 pop 失败且队列不变。
    assert(rec_queue_push(&q, frame, 8));
    assert(!rec_queue_pop(&q, frame, 4, &out_len));
    assert(q.count == 1);
}

int main(void)
{
    test_format();
    test_packet();
    test_adpcm_roundtrip();
    test_vu_levels();
    test_queue();
    printf("recorder_core: all assertions passed\n");
    return 0;
}
