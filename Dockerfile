# AI Pass REC 服务端镜像：WebSocket 录音接收(8765) + 管理/转写/提炼(8766)
# 纯 Python 标准库实现，无需安装任何第三方依赖。
FROM python:3.12-alpine

ENV PYTHONUNBUFFERED=1 \
    TZ=CST-8 \
    CONFIG_PATH=/data/config/config.json

WORKDIR /app
COPY tools/recorder_server.py tools/recorder_admin.py /app/
RUN mkdir -p /data/recordings /data/config

VOLUME ["/data"]
EXPOSE 8765 8766

# 管理页 /api/files 可访问即视为健康（ADMIN_PORT=0 关闭管理页时不适用）
HEALTHCHECK --interval=30s --timeout=6s --start-period=10s --retries=3 \
  CMD python -c "import sys,urllib.request; urllib.request.urlopen('http://127.0.0.1:8766/api/files', timeout=4); sys.exit(0)" || exit 1

CMD ["python", "-u", "/app/recorder_server.py", "--host", "0.0.0.0", "--port", "8765", "--out", "/data/recordings"]
