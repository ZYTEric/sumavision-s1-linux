#!/bin/bash
# 构建内核 + initramfs。
#   用法: ./tools/build.sh /path/to/S1-clean [jobs]
# 前提: linaro 4.7.4 工具链已在 PATH，或设置 CROSS_COMPILE 前缀。
set -euo pipefail

KSRC=${1:?用法: $0 <内核源码树> [jobs]}
JOBS=${2:-4}
HERE=$(cd "$(dirname "$0")/.." && pwd)

# 工具链：默认按本项目的路径找，可用环境变量覆盖
TC=${TC:-/home/user/linaro-toolchains/arm-unknown-linux-gnueabi-linaro_4.7.4-2013.12/bin}
export PATH="$TC:$PATH"
export CROSS_COMPILE=${CROSS_COMPILE:-arm-unknown-linux-gnueabi-}

echo "==> 检查 init 语法"
sh -n "$HERE/src/rootfs/init"

echo "==> 检查 cmdline"
# 这两项是硬要求：不静屏、串口与控制台都可用
if ! grep -q 'consoleblank=0' "$KSRC/arch/arm/configs/meson3_defconfig" 2>/dev/null; then
  echo "    注意: 确认 CONFIG_CMDLINE 里带 consoleblank=0 与 console=tty0"
fi

echo "==> 编译内核（含 initramfs）"
cd "$KSRC"
make -j"$JOBS" zImage

echo "==> 完成: $KSRC/arch/arm/boot/zImage"
echo "    下一步: python3 tools/mk-uimage.py $KSRC/arch/arm/boot/zImage uImage.img 0x80008000"
