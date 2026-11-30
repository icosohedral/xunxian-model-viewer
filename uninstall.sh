#!/bin/zsh
# 卸载查看器插件，恢复原 gcchat.so。
set -euo pipefail
cd -- "${0:A:h}"
RELEASE="${1:-../xunxian_standalone/client/MhXunxian/release}"
[[ -f "$RELEASE/gcchat_real.dll" ]] || { echo "没有安装过（找不到 gcchat_real.dll）"; exit 0; }
mv -f "$RELEASE/gcchat_real.dll" "$RELEASE/gcchat.so"
echo "已恢复原 gcchat.so"
