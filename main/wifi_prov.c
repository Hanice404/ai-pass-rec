// main/wifi_prov.c —— Wi-Fi 配网(SoftAP + HTTP 网页)与 STA 连接管理。
//
// 网页(见 wifi_portal.html, 编译时 EMBED_TXTFILES 嵌入):
//   GET  /       配网页面
//   GET  /scan   扫描周边 Wi-Fi, 返回 {"ok":true,"networks":[{"ssid","rssi","secure"}]}
//   POST /save   {"ssid":"...","password":"..."} → 校验并写入 NVS, 900 ms 后重启
//   GET  /*      其它路径 302 到 http://192.168.4.1/ (利于部分手机自动弹出配网页)
//
// 热点: "AI Pass REC", 开放无密码, 默认 IP 192.168.4.1(esp_netif 默认值, 仍显式设置)。
// 凭据存 NVS 命名空间 "wifi_cfg" 的 ssid/pass; 不写在仓库里。
//
// 任务/锁: 事件回调与定时器回调都只做短操作; HTTP 处理函数运行在 esp_http_server
// 的任务里; Wi-Fi 状态(热点是否开启)由事件维护, 读方只读 volatile bool。
#include "wifi_prov.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/select.h>
#include <sys/time.h>

#include "cJSON.h"
#include "esp_event.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_sntp.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/ip4_addr.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "recorder_config.h"

static const char *TAG = "wifi_prov";

#define PROV_AP_SSID       "AI Pass REC"
#define PROV_AP_CHANNEL    6
#define PROV_AP_MAX_CONN   4
#define PROV_AP_IP_STR     "192.168.4.1"
#define PROV_SNTP_SERVER   "ntp.aliyun.com"   // 顶部时钟校时(SNTP)

// 网页配置(服务端地址): NVS "web_cfg"/"ws_uri"; 空/缺失回退 APP_WS_URI。
#define PROV_WEB_NS        "web_cfg"
#define PROV_WEB_KEY_URI   "ws_uri"
#define PROV_WS_URI_MAX    96
#define PROV_CFG_TEST_TIMEOUT_MS 3000

// SNTP 校时完成回调(在 lwip 任务上下文): 只打一条日志, 便于串口确认时间已同步。
static void sntp_sync_cb(struct timeval *tv)
{
    ESP_LOGI(TAG, "SNTP 校时完成: UTC epoch=%ld", (long)tv->tv_sec);
}

#define PROV_NVS_NS        "wifi_cfg"
#define PROV_NVS_KEY_SSID  "ssid"
#define PROV_NVS_KEY_PASS  "pass"

#define PROV_SCAN_MAX      24
#define PROV_STA_RETRY_US  (3LL * 1000 * 1000)   // 断线/失败后 3 s 重试
#define PROV_RESTART_US    (900LL * 1000)        // 保存成功后留给 HTTP 响应的时间
#define PROV_ENTER_DELAY_US (10LL * 1000)        // 手动进入配网: 异步切模式

// 嵌入的配网页面与设备网页配置页(EMBED_TXTFILES)
extern const char wifi_portal_html_start[] asm("_binary_wifi_portal_html_start");
extern const char wifi_portal_html_end[] asm("_binary_wifi_portal_html_end");
extern const char web_config_html_start[] asm("_binary_web_config_html_start");
extern const char web_config_html_end[] asm("_binary_web_config_html_end");

static httpd_handle_t s_httpd;
static esp_err_t start_httpd(void);   // 定义在下方(enter_timer_cb 会提前用到)
static esp_timer_handle_t s_retry_timer;      // STA 重连
static esp_timer_handle_t s_restart_timer;    // 保存凭据后的重启
static esp_timer_handle_t s_enter_timer;      // 手动进入配网(异步)
static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;

static volatile bool s_wifi_ready;
static volatile bool s_ap_active;     // 由 WIFI_EVENT_AP_START/AP_STOP 维护
static volatile bool s_sta_connected;
static bool s_has_creds;
static bool s_enter_pending;
static char s_saved_ssid[33];
static char s_saved_pass[65];

// 扫描结果缓存: 只在 httpd 任务里用(单线程), 放静态区避免大数组占 httpd 栈。
static wifi_ap_record_t s_scan_recs[PROV_SCAN_MAX];

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t secure;
} scan_item_t;
static scan_item_t s_scan_out[PROV_SCAN_MAX];

// ---------------------------------------------------------------------------
// NVS 凭据读写
// ---------------------------------------------------------------------------
static bool load_credentials(void)
{
    nvs_handle_t h;
    if (nvs_open(PROV_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = sizeof(s_saved_ssid);
    esp_err_t e = nvs_get_str(h, PROV_NVS_KEY_SSID, s_saved_ssid, &len);
    if (e == ESP_OK && s_saved_ssid[0] != '\0') {
        len = sizeof(s_saved_pass);
        if (nvs_get_str(h, PROV_NVS_KEY_PASS, s_saved_pass, &len) != ESP_OK) {
            s_saved_pass[0] = '\0';
        }
        nvs_close(h);
        s_saved_ssid[sizeof(s_saved_ssid) - 1] = '\0';
        s_saved_pass[sizeof(s_saved_pass) - 1] = '\0';
        return true;
    }
    nvs_close(h);
    return false;
}

static esp_err_t save_credentials(const char *ssid, const char *pass)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(PROV_NVS_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    e = nvs_set_str(h, PROV_NVS_KEY_SSID, ssid);
    if (e == ESP_OK) {
        e = nvs_set_str(h, PROV_NVS_KEY_PASS, pass);
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

// ---------------------------------------------------------------------------
// AP 配置与 netif
// ---------------------------------------------------------------------------
static esp_err_t apply_ap_config(void)
{
    wifi_config_t apc;
    memset(&apc, 0, sizeof(apc));
    const size_t sl = strlen(PROV_AP_SSID);
    memcpy(apc.ap.ssid, PROV_AP_SSID, sl);
    apc.ap.ssid_len = (uint8_t)sl;
    apc.ap.channel = PROV_AP_CHANNEL;
    apc.ap.authmode = WIFI_AUTH_OPEN;     // 开放热点,无密码
    apc.ap.max_connection = PROV_AP_MAX_CONN;
    apc.ap.pmf_cfg.required = false;
    return esp_wifi_set_config(WIFI_IF_AP, &apc);
}

// 显式把配网热点地址设为 192.168.4.1/24 (ESP-IDF default 已是该地址, 这里再设一次
// 保证行为不随 SDK 默认值变化)。DHCP 服务器由 esp_netif 默认 AP 实例自带。
static void ap_netif_set_ip(void)
{
    if (!s_ap_netif) {
        return;
    }
    esp_netif_ip_info_t info;
    memset(&info, 0, sizeof(info));
    IP4_ADDR(&info.ip, 192, 168, 4, 1);
    IP4_ADDR(&info.gw, 192, 168, 4, 1);
    IP4_ADDR(&info.netmask, 255, 255, 255, 0);
    (void)esp_netif_dhcps_stop(s_ap_netif);
    const esp_err_t e = esp_netif_set_ip_info(s_ap_netif, &info);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "设置配网 IP 失败: %s", esp_err_to_name(e));
    }
    (void)esp_netif_dhcps_start(s_ap_netif);
}

// ---------------------------------------------------------------------------
// 定时器回调
// ---------------------------------------------------------------------------
static void retry_timer_cb(void *arg)
{
    (void)arg;
    if (s_wifi_ready && s_has_creds && !s_sta_connected) {
        const esp_err_t e = esp_wifi_connect();
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "esp_wifi_connect: %s", esp_err_to_name(e));
        }
    }
}

static void restart_timer_cb(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "保存成功,重启设备使其生效");
    esp_restart();
}

static void enter_timer_cb(void *arg)
{
    (void)arg;
    s_enter_pending = false;
    if (!s_wifi_ready) {
        return;
    }
    if (s_ap_active) {
        ESP_LOGI(TAG, "配网热点已在运行: 连接 %s(开放) 后访问 http://%s/", PROV_AP_SSID, PROV_AP_IP_STR);
        return;
    }
    // 切到 APSTA: 配网热点与 STA(重连/保持) 共存; 扫描需要 STA 接口
    esp_err_t e = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "切换 APSTA 失败: %s", esp_err_to_name(e));
        return;
    }
    e = apply_ap_config();
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "设置配网热点失败: %s", esp_err_to_name(e));
        return;
    }
    if (start_httpd() != ESP_OK) {
        ESP_LOGE(TAG, "配网网页启动失败");
        return;
    }
    ESP_LOGI(TAG, "已进入配网模式: 连接热点 %s(开放) 后访问 http://%s/", PROV_AP_SSID, PROV_AP_IP_STR);
}

// ---------------------------------------------------------------------------
// HTTP 配网页面与 API
// ---------------------------------------------------------------------------
static esp_err_t send_error(httpd_req_t *req, const char *status, const char *msg)
{
    cJSON *o = cJSON_CreateObject();
    if (o) {
        cJSON_AddBoolToObject(o, "ok", false);
        cJSON_AddStringToObject(o, "error", msg);
    }
    char *s = o ? cJSON_PrintUnformatted(o) : NULL;
    if (o) {
        cJSON_Delete(o);
    }
    httpd_resp_set_status(req, status);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r;
    if (s) {
        r = httpd_resp_sendstr(req, s);
        cJSON_free(s);
    } else {
        r = httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no memory\"}");
    }
    return r;
}

// ---------------------------------------------------------------------------
// 网页配置: 服务端地址(NVS) + 校验 + 服务端 TCP 连通性测试
// ---------------------------------------------------------------------------
static bool (*s_ws_status_cb)(void);     // 由 recorder_engine 设置: WS 是否已连接

void wifi_prov_set_ws_status_provider(bool (*fn)(void))
{
    s_ws_status_cb = fn;
}

bool wifi_prov_load_ws_uri(char *out, size_t out_size)
{
    if (!out || out_size < 2) {
        return false;
    }
    out[0] = '\0';
    nvs_handle_t h;
    if (nvs_open(PROV_WEB_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t len = out_size;
    const esp_err_t e = nvs_get_str(h, PROV_WEB_KEY_URI, out, &len);
    nvs_close(h);
    if (e != ESP_OK || out[0] == '\0') {
        out[0] = '\0';
        return false;
    }
    out[out_size - 1] = '\0';
    return true;
}

esp_err_t wifi_prov_save_ws_uri(const char *uri)
{
    nvs_handle_t h;
    esp_err_t e = nvs_open(PROV_WEB_NS, NVS_READWRITE, &h);
    if (e != ESP_OK) {
        return e;
    }
    if (uri && uri[0] != '\0') {
        e = nvs_set_str(h, PROV_WEB_KEY_URI, uri);
    } else {
        e = nvs_erase_key(h, PROV_WEB_KEY_URI);   // 空 = 恢复固件默认 APP_WS_URI
        if (e == ESP_ERR_NVS_NOT_FOUND) {
            e = ESP_OK;
        }
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e;
}

bool wifi_prov_get_sta_ip(char *out, size_t out_size)
{
    if (!out || out_size < 8) {
        return false;
    }
    out[0] = '\0';
    if (!s_sta_connected || !s_sta_netif) {
        return false;
    }
    esp_netif_ip_info_t ip;
    memset(&ip, 0, sizeof(ip));
    if (esp_netif_get_ip_info(s_sta_netif, &ip) != ESP_OK || ip.ip.addr == 0) {
        return false;
    }
    snprintf(out, out_size, IPSTR, IP2STR(&ip.ip));
    return out[0] != '\0';
}

// "ws://host[:port][/path]" → host / port(默认 80); 不合法返回 false。
static bool ws_uri_parse_host(const char *u, char *host, size_t host_size, int *port_out)
{
    if (!u || strncmp(u, "ws://", 5) != 0) {
        return false;
    }
    const char *p = u + 5;
    const char *end = p;
    while (*end && *end != '/' && *end != '?') {
        end++;
    }
    const char *colon = NULL;
    for (const char *q = p; q < end; q++) {
        if (*q == ':') {
            colon = q;
            break;
        }
    }
    const char *host_end = colon ? colon : end;
    const size_t hlen = (size_t)(host_end - p);
    if (hlen == 0 || hlen >= host_size) {
        return false;
    }
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    int port = 80;
    if (colon) {
        if (colon + 1 >= end) {
            return false;
        }
        long v = 0;
        for (const char *q = colon + 1; q < end; q++) {
            if (*q < '0' || *q > '9') {
                return false;
            }
            v = v * 10 + (long)(*q - '0');
            if (v > 65535) {
                return false;
            }
        }
        port = (int)v;
        if (port <= 0) {
            return false;
        }
    }
    if (port_out) {
        *port_out = port;
    }
    return true;
}

static bool ws_uri_valid(const char *u)
{
    if (!u) {
        return false;
    }
    const size_t n = strlen(u);
    if (n < 8 || n >= PROV_WS_URI_MAX) {
        return false;
    }
    if (strncmp(u, "ws://", 5) != 0 || u[5] == '\0' || u[5] == ':' || u[5] == '/') {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        const unsigned char c = (unsigned char)u[i];
        if (c < 0x21 || c > 0x7e) {
            return false;    // 仅可见 ASCII, 不含空格/控制符
        }
    }
    char host[64];
    int port = 0;
    return ws_uri_parse_host(u, host, sizeof(host), &port);
}

// 非阻塞 connect + select 超时: 测 host:port 是否可达, 记录耗时(ms)与失败原因。
static bool tcp_probe(const char *host, int port, int timeout_ms, int *ms_out,
                      const char **err_out)
{
    if (ms_out) {
        *ms_out = 0;
    }
    if (err_out) {
        *err_out = "";
    }
    char portstr[8];
    snprintf(portstr, sizeof(portstr), "%d", port);
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, portstr, &hints, &res) != 0 || !res) {
        if (err_out) {
            *err_out = "无法解析主机名";
        }
        return false;
    }
    const int fd = socket(res->ai_family, res->ai_socktype, 0);
    if (fd < 0) {
        freeaddrinfo(res);
        if (err_out) {
            *err_out = "创建 socket 失败";
        }
        return false;
    }
    const int flags = fcntl(fd, F_GETFL, 0);
    (void)fcntl(fd, F_SETFL, flags | O_NONBLOCK);

    const int64_t t0 = esp_timer_get_time();
    errno = 0;
    const int rc = connect(fd, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    bool ok = false;
    if (rc == 0) {
        ok = true;
    } else if (errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv;
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        const int sel = select(fd + 1, NULL, &wfds, NULL, &tv);
        if (sel > 0) {
            int soerr = 0;
            socklen_t slen = sizeof(soerr);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &soerr, &slen) == 0 && soerr == 0) {
                ok = true;
            } else if (err_out) {
                *err_out = "连接被拒绝";
            }
        } else if (err_out) {
            *err_out = "连接超时";
        }
    } else if (err_out) {
        *err_out = "连接失败";
    }
    if (ok && ms_out) {
        *ms_out = (int)((esp_timer_get_time() - t0) / 1000);
    }
    close(fd);
    return ok;
}

static char *trim_ws(char *s)
{
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') {
        s++;
    }
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) {
        s[--n] = '\0';
    }
    return s;
}

// 读取并解析 JSON 请求体(小请求体); 返回解析后的 cJSON 或 NULL(已发错误响应由调用方处理).
static int http_read_body(httpd_req_t *req, char *buf, size_t buf_size)
{
    if (req->content_len <= 0 || (size_t)req->content_len >= buf_size) {
        return -1;
    }
    int got = 0;
    while (got < (int)req->content_len) {
        const int r = httpd_req_recv(req, buf + got, (size_t)((int)req->content_len - got));
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return -1;
        }
        got += r;
    }
    buf[got] = '\0';
    return got;
}

// ---------------------------------------------------------------------------
// HTTP 配置页面与 API
// ---------------------------------------------------------------------------
static esp_err_t serve_web_config(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const ssize_t len = (ssize_t)(web_config_html_end - web_config_html_start);
    return httpd_resp_send(req, web_config_html_start, len);
}

// GET /: 配网热点开启时是配网页面; 正常联网(仅 STA)时是设备网页配置页。
static esp_err_t root_get(httpd_req_t *req)
{
    if (s_ap_active) {
        httpd_resp_set_type(req, "text/html; charset=utf-8");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        const ssize_t len = (ssize_t)(wifi_portal_html_end - wifi_portal_html_start);
        return httpd_resp_send(req, wifi_portal_html_start, len);
    }
    return serve_web_config(req);
}

// GET /config: 总是返回设备网页配置页(热点开启时也能从热点 IP 访问)。
static esp_err_t config_get(httpd_req_t *req)
{
    return serve_web_config(req);
}

// GET /api/cfg: 设备 IP / Wi-Fi / 当前服务端地址 / 连接状态 / 已保存值。
static esp_err_t cfg_get(httpd_req_t *req)
{
    char saved[PROV_WS_URI_MAX] = "";
    char eff[PROV_WS_URI_MAX] = "";
    char ip[24] = "";
    (void)wifi_prov_load_ws_uri(saved, sizeof(saved));
    if (saved[0]) {
        snprintf(eff, sizeof(eff), "%s", saved);
    } else {
        snprintf(eff, sizeof(eff), "%s", APP_WS_URI);
    }
    (void)wifi_prov_get_sta_ip(ip, sizeof(ip));

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return send_error(req, "500 Internal Server Error", "内存不足");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "ip", ip);
    cJSON_AddBoolToObject(root, "sta_connected", s_sta_connected);
    cJSON_AddBoolToObject(root, "ap_active", s_ap_active);
    cJSON_AddStringToObject(root, "ws_uri", eff);
    cJSON_AddStringToObject(root, "ws_saved", saved);
    cJSON_AddStringToObject(root, "default_uri", APP_WS_URI);
    cJSON_AddBoolToObject(root, "ws_connected", s_ws_status_cb ? s_ws_status_cb() : false);
    char *s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r;
    if (s) {
        r = httpd_resp_sendstr(req, s);
        cJSON_free(s);
    } else {
        r = httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no memory\"}");
    }
    return r;
}

// POST /api/cfg/save {"ws_uri":"ws://host:port/audio"}: 保存服务端地址并重启设备。
static esp_err_t cfg_save_post(httpd_req_t *req)
{
    char body[320];
    if (http_read_body(req, body, sizeof(body)) < 0) {
        return send_error(req, "400 Bad Request", "请求体过大或为空");
    }
    cJSON *root = cJSON_Parse(body);
    if (!root) {
        return send_error(req, "400 Bad Request", "JSON 格式错误");
    }
    const cJSON *juri = cJSON_GetObjectItemCaseSensitive(root, "ws_uri");
    if (!cJSON_IsString(juri) || juri->valuestring == NULL) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "缺少 ws_uri");
    }
    char uri[PROV_WS_URI_MAX];
    strncpy(uri, juri->valuestring, sizeof(uri) - 1);
    uri[sizeof(uri) - 1] = '\0';
    cJSON_Delete(root);

    char *u = trim_ws(uri);
    if (u[0] != '\0' && !ws_uri_valid(u)) {
        return send_error(req, "400 Bad Request",
                          "服务端地址无效：需为 ws://主机:端口/路径（可见 ASCII，长度 < 96）");
    }
    const esp_err_t e = wifi_prov_save_ws_uri(u);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "保存服务端地址失败: %s", esp_err_to_name(e));
        return send_error(req, "500 Internal Server Error", "保存失败，请重试");
    }
    ESP_LOGI(TAG, "网页配置: 服务端地址已保存为 %s，约 1 s 后重启", u[0] ? u : "(清空→恢复默认 APP_WS_URI)");

    cJSON *o = cJSON_CreateObject();
    char *s = NULL;
    if (o) {
        cJSON_AddBoolToObject(o, "ok", true);
        cJSON_AddStringToObject(o, "message", u[0]
                                ? "已保存服务端地址，设备约 1 秒后重启并连接新地址"
                                : "已清空保存值（恢复默认服务端地址），设备约 1 秒后重启");
        s = cJSON_PrintUnformatted(o);
        cJSON_Delete(o);
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t r = httpd_resp_sendstr(req, s ? s : "{\"ok\":true}");
    if (s) {
        cJSON_free(s);
    }
    if (s_restart_timer) {
        (void)esp_timer_start_once(s_restart_timer, PROV_RESTART_US);
    } else {
        esp_restart();
    }
    return r;
}

// POST /api/cfg/test {"ws_uri":...}[可选]: 测服务端 host:port 的 TCP 可达性与耗时。
static esp_err_t cfg_test_post(httpd_req_t *req)
{
    char body[320];
    char uri[PROV_WS_URI_MAX] = "";
    if (http_read_body(req, body, sizeof(body)) >= 0) {
        cJSON *root = cJSON_Parse(body);
        if (root) {
            const cJSON *juri = cJSON_GetObjectItemCaseSensitive(root, "ws_uri");
            if (cJSON_IsString(juri) && juri->valuestring) {
                strncpy(uri, juri->valuestring, sizeof(uri) - 1);
                uri[sizeof(uri) - 1] = '\0';
            }
            cJSON_Delete(root);
        }
    }
    char *u = trim_ws(uri);
    if (u[0] == '\0') {
        // 没带 ws_uri: 用当前生效地址(NVS 保存值, 否则 APP_WS_URI)
        if (!wifi_prov_load_ws_uri(u, sizeof(uri))) {
            snprintf(uri, sizeof(uri), "%s", APP_WS_URI);
            u = uri;
        }
    }
    if (u[0] == '\0') {
        return send_error(req, "400 Bad Request", "服务端地址为空，请先填写 ws:// 地址");
    }
    if (!ws_uri_valid(u)) {
        return send_error(req, "400 Bad Request", "服务端地址格式无效（应为 ws://主机:端口/路径）");
    }
    char host[64];
    int port = 80;
    if (!ws_uri_parse_host(u, host, sizeof(host), &port)) {
        return send_error(req, "400 Bad Request", "无法解析服务端地址");
    }
    int ms = 0;
    const char *err = "";
    const bool reachable = tcp_probe(host, port, PROV_CFG_TEST_TIMEOUT_MS, &ms, &err);
    ESP_LOGI(TAG, "网页配置: 测试服务端 %s:%d -> %s%s (ms=%d)", host, port,
             reachable ? "可达" : "不可达", reachable ? "" : err, ms);

    char target[80];
    snprintf(target, sizeof(target), "%s:%d", host, port);
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return send_error(req, "500 Internal Server Error", "内存不足");
    }
    cJSON_AddBoolToObject(o, "ok", true);
    cJSON_AddBoolToObject(o, "reachable", reachable);
    cJSON_AddNumberToObject(o, "ms", ms);
    cJSON_AddStringToObject(o, "target", target);
    cJSON_AddStringToObject(o, "error", reachable ? "" : err);
    cJSON_AddBoolToObject(o, "ws_connected", s_ws_status_cb ? s_ws_status_cb() : false);
    char *s = cJSON_PrintUnformatted(o);
    cJSON_Delete(o);
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t r;
    if (s) {
        r = httpd_resp_sendstr(req, s);
        cJSON_free(s);
    } else {
        r = httpd_resp_sendstr(req, "{\"ok\":false,\"error\":\"no memory\"}");
    }
    return r;
}

// 其它 GET 路径: 配网热点开启时 302 到配网页(强制门户探测会因此弹出登录页);
// 正常联网(STA)时返回 404(设备网页配置页是 / 与 /config)。
static esp_err_t redirect_get(httpd_req_t *req)
{
    if (!s_ap_active) {
        httpd_resp_set_status(req, "404 Not Found");
        httpd_resp_set_type(req, "text/plain; charset=utf-8");
        return httpd_resp_sendstr(req, "not found");
    }
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, "");
}

// GET /scan: 扫描周边 Wi-Fi, 按 SSID 去重(保留最强信号)、按信号从强到弱排序。
static esp_err_t scan_get(httpd_req_t *req)
{
    wifi_scan_config_t sc;
    memset(&sc, 0, sizeof(sc));
    sc.ssid = NULL;
    sc.bssid = NULL;
    sc.channel = 0;
    sc.show_hidden = false;
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 100;
    sc.scan_time.active.max = 300;

    esp_err_t e = esp_wifi_scan_start(&sc, true);    // 阻塞直到扫描结束(约 1~3 s)
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi 扫描失败: %s", esp_err_to_name(e));
        return send_error(req, "500 Internal Server Error", "扫描失败，请重试");
    }

    uint16_t got = PROV_SCAN_MAX;
    memset(s_scan_recs, 0, sizeof(s_scan_recs));
    e = esp_wifi_scan_get_ap_records(&got, s_scan_recs);
    if (e != ESP_OK) {
        got = 0;
    }
    if (got > PROV_SCAN_MAX) {
        got = PROV_SCAN_MAX;
    }

    int count = 0;
    for (int i = 0; i < (int)got; i++) {
        if (s_scan_recs[i].ssid[0] == '\0') {
            continue;    // 隐藏 SSID
        }
        const int8_t rssi = s_scan_recs[i].rssi;
        bool dup = false;
        for (int j = 0; j < count; j++) {
            if (strncmp((const char *)s_scan_recs[i].ssid, s_scan_out[j].ssid, 32) == 0) {
                dup = true;
                if (rssi > s_scan_out[j].rssi) {
                    s_scan_out[j].rssi = rssi;
                }
                break;
            }
        }
        if (dup || count >= PROV_SCAN_MAX) {
            continue;
        }
        memcpy(s_scan_out[count].ssid, s_scan_recs[i].ssid, 32);
        s_scan_out[count].ssid[32] = '\0';
        s_scan_out[count].rssi = rssi;
        s_scan_out[count].secure = (s_scan_recs[i].authmode != WIFI_AUTH_OPEN) ? 1 : 0;
        count++;
    }
    // 信号从强到弱(插入排序, count 很小)
    for (int i = 1; i < count; i++) {
        scan_item_t t = s_scan_out[i];
        int j = i - 1;
        while (j >= 0 && s_scan_out[j].rssi < t.rssi) {
            s_scan_out[j + 1] = s_scan_out[j];
            j--;
        }
        s_scan_out[j + 1] = t;
    }

    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return send_error(req, "500 Internal Server Error", "内存不足");
    }
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON *arr = cJSON_AddArrayToObject(root, "networks");
    for (int i = 0; i < count; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!o) {
            continue;
        }
        cJSON_AddStringToObject(o, "ssid", s_scan_out[i].ssid);
        cJSON_AddNumberToObject(o, "rssi", s_scan_out[i].rssi);
        cJSON_AddBoolToObject(o, "secure", s_scan_out[i].secure != 0);
        cJSON_AddItemToArray(arr, o);
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!out) {
        return send_error(req, "500 Internal Server Error", "内存不足");
    }
    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    e = httpd_resp_sendstr(req, out);
    cJSON_free(out);
    return e;
}

// POST /save: 校验并保存 SSID/密码到 NVS, 响应后 900 ms 重启。
static esp_err_t save_post(httpd_req_t *req)
{
    char body[192];
    if (req->content_len <= 0 || req->content_len >= (int)sizeof(body)) {
        return send_error(req, "400 Bad Request", "请求体过大或为空");
    }
    int got = 0;
    while (got < (int)req->content_len) {
        const int r = httpd_req_recv(req, body + got, req->content_len - got);
        if (r == HTTPD_SOCK_ERR_TIMEOUT) {
            continue;
        }
        if (r <= 0) {
            return ESP_FAIL;
        }
        got += r;
    }
    body[got] = '\0';

    cJSON *root = cJSON_Parse(body);
    if (!root) {
        return send_error(req, "400 Bad Request", "JSON 格式错误");
    }
    const cJSON *jssid = cJSON_GetObjectItemCaseSensitive(root, "ssid");
    const cJSON *jpass = cJSON_GetObjectItemCaseSensitive(root, "password");
    if (!cJSON_IsString(jssid) || jssid->valuestring == NULL) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "缺少 SSID");
    }
    const char *ssid = jssid->valuestring;
    const char *pass = (jpass && cJSON_IsString(jpass) && jpass->valuestring) ? jpass->valuestring : "";
    const size_t sl = strlen(ssid);
    const size_t pl = strlen(pass);
    if (sl == 0 || sl > 32) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "SSID 长度需为 1-32 字节");
    }
    if (pl != 0 && (pl < 8 || pl > 64)) {
        cJSON_Delete(root);
        return send_error(req, "400 Bad Request", "密码需为空(开放网络)或 8-64 位");
    }

    const esp_err_t e = save_credentials(ssid, pass);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "保存 Wi-Fi 凭据失败: %s", esp_err_to_name(e));
        cJSON_Delete(root);
        return send_error(req, "500 Internal Server Error", "保存失败，请重试");
    }
    ESP_LOGI(TAG, "配网已保存: SSID=%s (%s, %u 字节密码),900 ms 后重启连接",
             ssid, pl ? "加密" : "开放", (unsigned)pl);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t r = httpd_resp_sendstr(req, "{\"ok\":true,\"message\":\"已保存，设备即将重启并连接该 Wi-Fi\"}");
    if (s_restart_timer) {
        (void)esp_timer_start_once(s_restart_timer, PROV_RESTART_US);
    } else {
        esp_restart();
    }
    return r;
}

static esp_err_t start_httpd(void)
{
    if (s_httpd) {
        return ESP_OK;
    }
    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.lru_purge_enable = true;
    cfg.max_uri_handlers = 12;         // 配网 + 网页配置路由(含通配)
    cfg.stack_size = 8192;             // cJSON + 扫描调用链余量
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    esp_err_t e = httpd_start(&s_httpd, &cfg);
    if (e != ESP_OK) {
        s_httpd = NULL;
        ESP_LOGE(TAG, "httpd_start 失败: %s", esp_err_to_name(e));
        return e;
    }
    static const httpd_uri_t uris[] = {
        { .uri = "/",           .method = HTTP_GET,  .handler = root_get,       .user_ctx = NULL },
        { .uri = "/config",     .method = HTTP_GET,  .handler = config_get,     .user_ctx = NULL },
        { .uri = "/scan",       .method = HTTP_GET,  .handler = scan_get,       .user_ctx = NULL },
        { .uri = "/save",       .method = HTTP_POST, .handler = save_post,      .user_ctx = NULL },
        { .uri = "/api/cfg",    .method = HTTP_GET,  .handler = cfg_get,        .user_ctx = NULL },
        { .uri = "/api/cfg/save", .method = HTTP_POST, .handler = cfg_save_post, .user_ctx = NULL },
        { .uri = "/api/cfg/test", .method = HTTP_POST, .handler = cfg_test_post, .user_ctx = NULL },
        { .uri = "/*",          .method = HTTP_GET,  .handler = redirect_get,   .user_ctx = NULL },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        e = httpd_register_uri_handler(s_httpd, &uris[i]);
        if (e != ESP_OK) {
            ESP_LOGW(TAG, "注册路由 %s 失败: %s", uris[i].uri, esp_err_to_name(e));
        }
    }
    return ESP_OK;
}

// ---------------------------------------------------------------------------
// Wi-Fi 事件
// ---------------------------------------------------------------------------
static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        if (s_has_creds) {
            (void)esp_wifi_connect();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *ev = (const wifi_event_sta_disconnected_t *)data;
        s_sta_connected = false;
        if (s_has_creds) {
            ESP_LOGW(TAG, "Wi-Fi 连接失败/断开(reason=%d),%d s 后重试",
                     ev ? (int)ev->reason : -1, (int)(PROV_STA_RETRY_US / 1000000));
            if (s_retry_timer) {
                (void)esp_timer_start_once(s_retry_timer, PROV_STA_RETRY_US);
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        s_sta_connected = true;
        ESP_LOGI(TAG, "Wi-Fi 已连接 SSID=%s IP=" IPSTR, s_saved_ssid, IP2STR(&ev->ip_info.ip));
        ESP_LOGI(TAG, "网页配置: http://" IPSTR "/ (同一 Wi-Fi 下浏览器打开, 配置服务端地址/测试连接)",
                 IP2STR(&ev->ip_info.ip));
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        s_ap_active = true;
        ESP_LOGI(TAG, "配网热点已启动: SSID=%s(开放) 地址 http://%s/", PROV_AP_SSID, PROV_AP_IP_STR);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STOP) {
        s_ap_active = false;
        ESP_LOGI(TAG, "配网热点已关闭");
    }
}

// ---------------------------------------------------------------------------
// 对外 API
// ---------------------------------------------------------------------------
esp_err_t wifi_prov_start(void)
{
    if (s_wifi_ready) {
        return ESP_OK;
    }

    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        // 不自动擦除: 那会清掉别的组件/用户已存的数据。
        ESP_LOGE(TAG, "NVS 初始化需要擦除(%s),按策略不自动擦除,本轮不启用 Wi-Fi", esp_err_to_name(e));
        return e;
    }
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "nvs_flash_init 失败: %s", esp_err_to_name(e));
        return e;
    }

    (void)esp_netif_init();
    e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "event loop: %s", esp_err_to_name(e));
    }
    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    ap_netif_set_ip();

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    e = esp_wifi_init(&wcfg);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init 失败: %s", esp_err_to_name(e));
        return e;
    }
    (void)esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL);
    (void)esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL);

    // 系统时间(顶部状态栏中间的当前时间用): SNTP 联网后自动校时。设备无 RTC, 每次上电
    // 需重新同步; 界面显示时换算北京时间(UTC+8)。校时前顶部显示 "--:--"。
    esp_sntp_setoperatingmode(ESP_SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, PROV_SNTP_SERVER);
    esp_sntp_set_time_sync_notification_cb(sntp_sync_cb);
    esp_sntp_init();
    ESP_LOGI(TAG, "SNTP 已启动: %s (联网后自动校时, 顶部时钟显示 HH:MM 北京时间)", PROV_SNTP_SERVER);

    esp_timer_create_args_t ta;
    memset(&ta, 0, sizeof(ta));
    ta.dispatch_method = ESP_TIMER_TASK;
    ta.callback = retry_timer_cb;
    ta.name = "wifi_retry";
    (void)esp_timer_create(&ta, &s_retry_timer);
    ta.callback = restart_timer_cb;
    ta.name = "prov_restart";
    (void)esp_timer_create(&ta, &s_restart_timer);
    ta.callback = enter_timer_cb;
    ta.name = "prov_enter";
    (void)esp_timer_create(&ta, &s_enter_timer);

    s_has_creds = load_credentials();
    if (s_has_creds) {
        wifi_config_t wc;
        memset(&wc, 0, sizeof(wc));
        strncpy((char *)wc.sta.ssid, s_saved_ssid, sizeof(wc.sta.ssid) - 1);
        strncpy((char *)wc.sta.password, s_saved_pass, sizeof(wc.sta.password) - 1);
        wc.sta.threshold.authmode = s_saved_pass[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
        e = esp_wifi_set_mode(WIFI_MODE_STA);
        if (e == ESP_OK) {
            e = esp_wifi_set_config(WIFI_IF_STA, &wc);
        }
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "配置 STA 失败: %s", esp_err_to_name(e));
            s_has_creds = false;
        } else {
            ESP_LOGI(TAG, "使用已保存的 Wi-Fi: SSID=%s", s_saved_ssid);
        }
    }
    if (!s_has_creds) {
        e = esp_wifi_set_mode(WIFI_MODE_APSTA);   // APSTA: 热点 + STA 扫描
        if (e == ESP_OK) {
            e = apply_ap_config();
        }
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "配置配网热点失败: %s", esp_err_to_name(e));
            return e;
        }
    }

    e = esp_wifi_start();
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start 失败: %s", esp_err_to_name(e));
        return e;
    }
    s_wifi_ready = true;

    // 网页服务常驻(80 端口): 配网热点开启时 / 是配网页, 联网后 / 是设备网页配置页。
    if (start_httpd() != ESP_OK) {
        ESP_LOGE(TAG, "网页服务(httpd)启动失败");
    } else if (!s_has_creds) {
        ESP_LOGI(TAG, "未保存 Wi-Fi: 连接热点 %s(开放) 后浏览器访问 http://%s/ 配网",
                 PROV_AP_SSID, PROV_AP_IP_STR);
    }
    return ESP_OK;
}

void wifi_prov_request_ap_mode(void)
{
    if (!s_wifi_ready || !s_enter_timer) {
        ESP_LOGW(TAG, "Wi-Fi 未就绪,无法进入配网");
        return;
    }
    if (s_enter_pending) {
        return;
    }
    s_enter_pending = true;
    const esp_err_t e = esp_timer_start_once(s_enter_timer, PROV_ENTER_DELAY_US);
    if (e != ESP_OK) {
        s_enter_pending = false;
        ESP_LOGW(TAG, "调度配网模式失败: %s", esp_err_to_name(e));
    }
}

bool wifi_prov_is_ap_active(void)
{
    return s_ap_active;
}
