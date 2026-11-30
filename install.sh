#!/bin/zsh
# 把查看器插件装进客户端：原 gcchat.so 改名为 gcchat_real.dll（插件导出会转发给它），
# 再放入编译好的替身。可用第一个参数指定客户端的 release 目录。
set -euo pipefail
cd -- "${0:A:h}"
RELEASE="${1:-../xunxian_standalone/client/MhXunxian/release}"
[[ -f "$RELEASE/tty3d.exe" ]] || { echo "找不到 $RELEASE/tty3d.exe"; exit 1; }
./build.sh

if [[ ! -f "$RELEASE/gcchat_real.dll" ]]; then
  cp "$RELEASE/gcchat.so" "$RELEASE/gcchat.so.orig"
  mv "$RELEASE/gcchat.so" "$RELEASE/gcchat_real.dll"
  echo "原插件已改名为 gcchat_real.dll，并备份为 gcchat.so.orig"
fi
cp build/gcchat.so "$RELEASE/gcchat.so"
echo "已安装查看器插件到 $RELEASE/gcchat.so"
