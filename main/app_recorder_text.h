// main/app_recorder_text.h —— 录音机界面的全部用户可见文案(中文,尽可能短以适配 240x320)。
//
// 为什么集中在这里:
//   tools/gen_recorder_fonts.py 会把本文件所有字符串字面量里的字符(加上 ASCII)
//   交给 lv_font_conv 生成子集字体。新增/修改文案后必须重新生成字体,否则
//   tests/test_recorder_text.py 会失败 —— 编译通过不代表设备上有字形。
//
// 约束:只写 UTF-8 明文,不用 \uXXXX 转义;不要写超长句(界面最窄的文字框 61 px)。
#pragma once

// ---- 顶部状态栏 -------------------------------------------------------------
#define REC_TXT_NET_OK        "在线"
#define REC_TXT_NET_BUSY_TOP  "繁忙"      // 顶部状态栏用,空间有限
#define REC_TXT_NET_OFF       "离线"
// 顶部中间当前时间(HH:MM, 北京时间); SNTP 校时前显示 "--:--"。电量只画图标不显示数字。
#define REC_TXT_CLOCK_FMT     "%02d:%02d"
#define REC_TXT_TIME_NA       "--:--"

// ---- 状态胶囊 ---------------------------------------------------------------
#define REC_TXT_READY         "就绪"
#define REC_TXT_RECORDING     "录音中"
#define REC_TXT_PAUSED        "已暂停"
#define REC_TXT_SETTINGS      "设置"
#define REC_TXT_DEVICE_INFO   "设备信息"
#define REC_TXT_UPLOADING     "上传中"
#define REC_TXT_RECONNECTING  "重连中"
#define REC_TXT_RECONNECT     "重连中"
#define REC_TXT_NET_BUSY      "网络繁忙"
#define REC_TXT_PROVISIONING  "配网中"    // 配网热点 AI Pass REC 开启中(待机页状态胶囊)

// ---- 待机子视图 -------------------------------------------------------------
#define REC_TXT_NODE          "节点"
#define REC_TXT_NODE_PCM      "WS (PCM)"
#define REC_TXT_NODE_ADPCM    "WS (ADPCM)"
#define REC_TXT_LAST          "上次"
#define REC_TXT_TIP_STANDBY   "按 OK 开始录音"

// ---- 底部按键提示 -----------------------------------------------------------
#define REC_TXT_HINT_SET      "长按设置"  // 待机:长按"上"
#define REC_TXT_HINT_REC      "录音"
#define REC_TXT_HINT_INFO     "长按信息"  // 待机:长按"下"
#define REC_TXT_HINT_PAUSE    "暂停/结束"
#define REC_TXT_HINT_SLEEP    "熄屏"
#define REC_TXT_HINT_GO       "继续/结束"
#define REC_TXT_HINT_UP       "上"
#define REC_TXT_HINT_DOWN     "下"
#define REC_TXT_HINT_EDIT     "编辑/返回"
#define REC_TXT_HINT_BACK     "返回"
#define REC_TXT_HINT_WAIT     "等待"
#define REC_TXT_HINT_GAIN     "增益"      // 录音中:按“上”在 18/24/30 dB 间切换
#define REC_TXT_HINT_GAIN_UP  "+6dB"
#define REC_TXT_HINT_GAIN_DN  "-6dB"
#define REC_TXT_HINT_NONE     "--"

// ---- 录音遥测行 -------------------------------------------------------------
// 中圆点 · 与百分号都要在字体子集里;生成器自动收集。
#define REC_TXT_TELE_OFF      "离线 · 缓存 %u%% · +%udB"
#define REC_TXT_TELE_PAUSED   "已暂停 · 缓存 %u%% · +%udB"
#define REC_TXT_TELE_BUSY     "繁忙 · 缓存 %u%% · +%udB"
#define REC_TXT_TELE_OK       "%s · 缓存 %u%% · +%udB"
#define REC_TXT_RATE_PCM      "32KB/s"
#define REC_TXT_RATE_ADPCM    "8KB/s"

// ---- 设置子视图 -------------------------------------------------------------
#define REC_TXT_SET_GAIN      "麦克风增益"
#define REC_TXT_SET_SLEEP     "自动熄屏"
#define REC_TXT_SET_FORMAT    "格式"
#define REC_TXT_SET_BRIGHT    "亮度"      // 背光亮度 30% / 60% / 100%
#define REC_TXT_SET_PROV      "开始配网"  // 按 OK 开启热点 AI Pass REC 并进入配网
#define REC_TXT_SET_WEB       "网页配置"  // 按 OK 查看设备 IP 与网页配置入口
#define REC_TXT_PROV_GO       "按 OK"
#define REC_TXT_ALWAYS        "常亮"
#define REC_TXT_SECS_FMT      "%u秒"
#define REC_TXT_GAIN_FMT      "+%udB"
#define REC_TXT_PCM           "PCM"
#define REC_TXT_ADPCM         "ADPCM"

// ---- 设备信息子视图(中间黑色说明区) ---------------------------------------
// 注意: 生成器不支持字符串里的转义序列, 所以每行单独一个宏, 由 app_recorder.c 用
// lv_label_set_text_fmt 拼成多行(行宽按 240-32 px、12 px 字体手工折行)。
#define REC_TXT_INFO_NOTE     "注意："
#define REC_TXT_INFO_WARN1    "此固件需要配合本地或服务器中的"
#define REC_TXT_INFO_WARN2    "Docker容器才可正常使用。"
#define REC_TXT_INFO_DESC     "说明："
#define REC_TXT_INFO_DESC1    "固件负责录音和实时上传音频，"
#define REC_TXT_INFO_DESC2    "服务端负责管理录音、转写和内容"
#define REC_TXT_INFO_DESC3    "提炼。"
#define REC_TXT_INFO_VER      "当前版本："
#define REC_TXT_INFO_VER_NO   "v1.0.0"

// ---- 封包上传子视图 ---------------------------------------------------------
#define REC_TXT_UPLOAD_DOTS   "上传中..."
#define REC_TXT_UPLOAD_META_PCM   "PCM 16kHz · 等待确认"
#define REC_TXT_UPLOAD_META_ADPCM "ADPCM 16kHz · 等待确认"
#define REC_TXT_PCT_FMT       "%u%%"

// ---- 网页配置子视图 ---------------------------------------------------------
// 进入后显示设备 IP 与说明: 服务端地址/连接测试都在设备网页里配置。
#define REC_TXT_WEB_IP_FMT    "设备 IP：%s"
#define REC_TXT_WEB_NO_WIFI   "未连接 Wi-Fi"
#define REC_TXT_WEB_HINT1     "请用同一 Wi-Fi 的手机/电脑，"
#define REC_TXT_WEB_HINT2     "在浏览器打开："
#define REC_TXT_WEB_URL_FMT   "http://%s/"
#define REC_TXT_WEB_NEED_WIFI "请先连接 Wi-Fi，再用浏览器打开设备网页。"
#define REC_TXT_WEB_CAP1      "可配置：服务端地址、"
#define REC_TXT_WEB_CAP2      "测试服务端通信状态。"

// ---- 底部按键帽 -------------------------------------------------------------
#define REC_TXT_CAP_UP        "上"
#define REC_TXT_CAP_OK        "OK"
#define REC_TXT_CAP_DOWN      "下"

// ---- 时间格式 ---------------------------------------------------------------
#define REC_TXT_HMS_FMT       "%02lu:%02lu:%02lu"
