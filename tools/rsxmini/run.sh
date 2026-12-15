#!/bin/zsh
# 构建并在 RPCS3 中运行最小 RSX 测试程序，截图保存到 /tmp/sh4shots/mini.png
set -e
cd /Users/lee/code/sh4-ps3
export PS3DEV=$HOME/ps3dev PSL1GHT=$HOME/ps3dev
OUT=build_ps3/mini
mkdir -p $OUT
$PS3DEV/bin/cgcomp -v -a shaders/sh4_vp.vpa $OUT/sh4_vp.vpo >/dev/null
$PS3DEV/bin/cgcomp -f -a ${FPA:-shaders/sh4_fp.fpa} $OUT/sh4_fp.fpo >/dev/null
for s in vp fp; do
  $PS3DEV/bin/bin2s -a 32 $OUT/sh4_$s.${s}o > $OUT/sh4_${s}_${s}o.s
  $PS3DEV/ppu/bin/ppu-as $OUT/sh4_${s}_${s}o.s -o $OUT/sh4_${s}_${s}o.o
done
$PS3DEV/ppu/bin/ppu-gcc -mcpu=cell -O2 -I$PS3DEV/ppu/include -L$PS3DEV/ppu/lib \
  tools/rsxmini/main.c $OUT/sh4_vp_vpo.o $OUT/sh4_fp_fpo.o -o $OUT/mini.elf \
  -lrsx -lgcm_sys -lio -lsysutil -lrt -llv2 -lm
$PS3DEV/bin/sprxlinker $OUT/mini.elf >/dev/null
$PS3DEV/bin/make_self $OUT/mini.elf $OUT/mini.self >/dev/null
TTY=$HOME/Library/Caches/rpcs3/TTY.log
pkill -f "MacOS/rpcs3" 2>/dev/null || true; sleep 1
: > $TTY
/Applications/RPCS3.app/Contents/MacOS/rpcs3 --no-gui $PWD/$OUT/mini.self >/dev/null 2>&1 &
PID=$!
for i in $(seq 1 18); do
  if grep -q "frame 300" $TTY 2>/dev/null; then sleep 2; screencapture -x ${SHOT:-/tmp/sh4shots/mini.png}; break; fi
  kill -0 $PID 2>/dev/null || { echo "exited"; break; }
  sleep 1
done
kill $PID 2>/dev/null || true
cat $TTY
grep -E "ROP|RSX: (Add|Invalid)|·E .*RSX" $HOME/Library/Caches/rpcs3/RPCS3.log | grep -v "GPU\|MSAA\|depth bounds" | head
