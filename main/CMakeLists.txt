idf_component_register(
    SRCS "main.c"
         "recorder_app.c"
         "app_recorder.c"
         "recorder_engine.c"
         "recorder_core.c"
         "wifi_prov.c"
         "demo_navigation.c"
         "ui_pixel.c"
         "ui_pixel_math.c"
         "demo_display.c"
         "demo_button.c"
         "demo_audio.c"
         "demo_battery.c"
         "demo_radio.c"
         "demo_wifi.c"
         "demo_ble.c"
         "demo_low_power.c"
    INCLUDE_DIRS "."
    REQUIRES bsp bt esp_event esp_hw_support esp_netif esp_timer esp_wifi nvs_flash
             esp_http_server json lwip
    # 配网网页(热点 AI Pass REC 上的 http://192.168.4.1/)与设备网页配置页
    # (联网后 http://<设备IP>/): 编译时嵌入为 _binary_*_start/end; 改 HTML 不需要改 C 代码。
    EMBED_TXTFILES "wifi_portal.html" "web_config.html"
)

# 录音机界面的中文字体子集(由 tools/gen_recorder_fonts.py 生成,来源/Permit 见
# assets/README.zh_CN.md)。生成文件放在 assets/fonts/,逐条列出而不是 glob。
target_sources(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/rec_font_12.c"
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/rec_font_14.c"
    "${CMAKE_CURRENT_LIST_DIR}/../assets/fonts/rec_font_44.c"
)
