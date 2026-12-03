#!/bin/zsh
# 双击打开寻仙模型查看器：启动网页界面，浏览器里一键启动游戏（录像模式，不登录）。
cd -- "${0:A:h}" || exit 1
if lsof -iTCP:47811 -sTCP:LISTEN >/dev/null 2>&1; then
  open "http://127.0.0.1:47811/"
  exit 0
fi
exec .venv/bin/python server.py "$@"
