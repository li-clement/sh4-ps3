#!/bin/zsh
# 用法：tools/rpcs3_run.sh <等待的日志关键字> [超时秒数]
# 在 RPCS3 中无界面启动 sh4-ps3.self，直到 TTY.log 出现关键字、进程退出或超时
KEY=${1:-frame=150}
TMO=${2:-150}
TTY=$HOME/Library/Caches/rpcs3/TTY.log
pkill -f "MacOS/rpcs3" 2>/dev/null; sleep 1
: > $TTY  # 清空旧日志，避免误匹配上一次运行的输出
/Applications/RPCS3.app/Contents/MacOS/rpcs3 --no-gui /Users/lee/code/sh4-ps3/sh4-ps3.self >/dev/null 2>&1 &
PID=$!
for i in $(seq 1 $TMO); do
  if ! kill -0 $PID 2>/dev/null; then echo "RPCS3 exited after ${i}s"; break; fi
  if grep -q "$KEY" $TTY 2>/dev/null; then echo "matched '$KEY' at ${i}s"; sleep 3; [ -n "$SHOT" ] && screencapture -x "$SHOT"; break; fi
  sleep 1
done
kill $PID 2>/dev/null; wait $PID 2>/dev/null
echo "=== TTY.log ==="
grep -v "^CreateVS" $TTY | tail -n ${TAIL:-60}
