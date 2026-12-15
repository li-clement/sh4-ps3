# Silent Hill 4: The Room — PS3 版（PSL1GHT）

**状态：在 RPCS3 中已能启动并持续渲染；PS3 真机（CFW）尚未验证。仓库不含任何游戏文件。**

[English summary](#english-summary)

## 这是什么

把 GOG 版 PC《Silent Hill 4: The Room》的 `SILENT HILL 4.exe`（x86）静态重编译成 C
（[xboxrecomp](third_party/xboxrecomp)），再用 PSL1GHT 交叉编译成跑在 PS3 PPU 上的程序。不是模拟器：
游戏自己的机器码被逐函数翻译成 C，它上面那层 Windows API（Direct3D 8、DirectSound、DirectInput、
kernel32、user32、DirectShow）由 `src/` 里的实现顶上——RSX/libgcm 渲染、libaudio 出声、io/pad 读手柄。

运行时代码的起点是 cutarev 的 [sh2-nx](https://github.com/cutarev/sh2-nx) /
[sh3-nx](https://github.com/cutarev/sh3-nx)（Nintendo Switch），这一份把它落到 PS3：
[src/runtime/host_ps3.c](src/runtime/host_ps3.c) 管 PPU 线程与 32 位访客内存映射，
[src/d3d8/d3d8_ps3.c](src/d3d8/d3d8_ps3.c) 是 RSX 后端，[Makefile.ps3](Makefile.ps3) 是构建入口。

## 现状

- RPCS3：可以从启动一路跑下去（TTY 日志里帧计数持续增长），1280x720、宽屏 hor+ 都已生效；音频和
  手柄输入已经接上（libaudio 48 kHz 立体声、io/pad 端口 0 + 震动）。
- 真机：未验证。产物是 PSL1GHT `make_self` 打出来的 SELF，需要 CFW 才能运行（官方系统不行）。
- 过场动画不播：`movie/*.pac` 的 MPEG-1 走 DirectShow，这里的 filter graph 只回 EC_COMPLETE，什么都不播。
- PS3 上没有崩溃 backtrace，崩了只能看 TTY 日志。

## 构建

克隆下来没有 `src/recomp/gen`（重编译产物不进仓库），所以先重编译游戏代码，再编 PS3 目标：

```sh
python3 -m venv .venv && .venv/bin/pip install capstone
cp "/path/to/Silent Hill 4/SILENT HILL 4.exe" game/sh4.exe
ROOT=$PWD sh tools/regen.sh    # exe -> src/recomp/gen，约 6 分钟
make -f Makefile.ps3           # 约 10 分钟 -> sh4-ps3.elf 和 sh4-ps3.self
```

- [tools/regen.sh](tools/regen.sh) 是 xboxrecomp 管线：PE 对齐 → 改宽屏常量 → PE 转 XBE → 反汇编 →
  ABI 分析 → 逐函数重编译。[src/game/sh4.c](src/game/sh4.c) 里手写的函数通过 `--exclude-manual`
  留在生成结果之外，被替换的函数需要时仍以 `sub_XXXX_gen` 的形式生成。
- 编译要 ps3toolchain + PSL1GHT，默认在 `~/ps3dev`，可用 `make -f Makefile.ps3 PS3DEV=/path/to/ps3dev`
  覆盖。用到 `ppu-gcc`/`ppu-as`、`cgcomp`、`bin2s`、`sprxlinker`、`make_self`。
- 着色器：[shaders/sh4_vp.vpa](shaders/sh4_vp.vpa)、[shaders/sh4_fp.fpa](shaders/sh4_fp.fpa) 经
  `cgcomp` 编成 RSX 的 NV40 微码，`bin2s` 成汇编后链进 ELF。
- 桌面/Linux 构建（[CMakeLists.txt](CMakeLists.txt)、SDL2 + GL）还留在仓库里，用来不开 PS3 调 guest
  代码；PS3 目标只用 `Makefile.ps3`。

## 运行

### 游戏目录

程序这样找游戏目录：先看可执行文件所在目录（例如 `/app_home`）里有没有 `sh4.exe`，没有就用内置的
`/dev_hdd0/game/SH4PS3001/USRDIR`。找到后 `chdir` 进去，数据、存档、日志都相对它。

把 `sh4-ps3.self` 和游戏文件放同一个目录即可，或者装进上面那个 game 目录：

```text
sh4.exe          GOG 安装里的 "SILENT HILL 4.exe"，改名
input.ini
sh4_caps.dat
data/            1.2 GB
demo/            1.7 GB
sound/           35 MB
movie/           可选，620 MB，目前不会播
save/            空目录
sh4.ini          可选
```

### RPCS3

[tools/rpcs3_run.sh](tools/rpcs3_run.sh) 是作者 macOS 上的无界面启动脚本：清空 TTY 日志，跑
`sh4-ps3.self`，等日志里出现关键字（默认 `frame=150`）、进程退出或超时，然后打印 TTY 尾部；
`SHOT=/tmp/x.png` 顺手截一张图。

```sh
SHOT=/tmp/shot.png tools/rpcs3_run.sh dev_Present 300
```

### sh4.ini

```ini
resolution=1280x720
trace=0
```

- `resolution`：默认 1280x720，允许 320x240 到 1920x1440。它同时决定呈现模式、渲染分辨率和宽屏计算。
- `trace`：逐条记录桥接调用，很慢，只在查某个 API 时打开。
- 日志一律走 stderr：RPCS3 里是 `TTY.log`，真机是 TTY。`log=`、`cores=` 是 Switch/Linux 目标的遗留项，
  在 PS3 上不起作用。

## 宽屏

从 ThirteenAG 的 [SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack) 移植：
游戏按 `resolution=` 的分辨率渲染，不管它自己 Resolution 选项里写什么。画面比 4:3 宽时相机横向扩展
（hor+），菜单、文字和 HUD 保持居中 4:3 区域，全屏淡入淡出和滤镜铺满整屏，为 4:3 画的过场黑边和几个
屏幕空间特效不画。大部分逻辑在 [src/game/sh4.c](src/game/sh4.c)，按调用的返回地址区分；
[tools/patch_exe.py](tools/patch_exe.py) 改掉几个函数里的立即数。

`resolution=640x480` 或任何 4:3 模式下，所有数值就是游戏自己的 4:3 数值。

## PS3 这块是怎么接的

- 访客内存：Xbox 的 32 位地址空间按 1 MB 分段映射到 PS3 大页内存，镜像区 16 MB、堆区尽量大
  （自适应 138–184 MB，RPCS3 里是 160 MB），跨段 memcpy 不会踩坏宿主堆。
- 渲染：D3D8 的 COM 接口落到 libgcm 的 RSX 命令，纹理上传含 DXT1/3/5 原生格式，两个 framebuffer
  轮换呈现。顶点位置按生成/手写的 MVP 或 2D 缩放偏移算完再进固定 VS。
- 线程：客线程一对一映射到 PPU 线程，用互斥量 + 条件变量做挂起/恢复（Cell 只有一个物理核心，
  不绑核）。

## 和 sh3-nx 的差别

- 新增 PS3 专属层：[src/runtime/host_ps3.c](src/runtime/host_ps3.c)、
  [src/d3d8/d3d8_ps3.c](src/d3d8/d3d8_ps3.c)、[src/win32/dsound.c](src/win32/dsound.c) 的 libaudio 路径、
  [src/win32/dinput.c](src/win32/dinput.c) 的 io/pad 路径、[shaders/](shaders)、`Makefile.ps3`、
  [tools/rpcs3_run.sh](tools/rpcs3_run.sh)。
- [tools/realign_pe.py](tools/realign_pe.py)：GOG 的 exe 是 0x200 对齐的，管线要求 section 的文件偏移等于 RVA。
- [src/game/sh4.c](src/game/sh4.c)：静态 CRT 里两份 memcpy（0x57FE90、0x576BC0）换成手写实现。
- 桥接补上了 SH3 没用的导入：`GetVersion`、`RtlUnwind`、`MsgWaitForMultipleObjects`、`GetQueueStatus`、
  `PostThreadMessageA`、`GetDesktopWindow`、`DestroyWindow`、`UnregisterClassA`、`GetWindowPlacement`、
  `GetClientRect`、`RegSetValueExA`、`RegDeleteValueA`、`ImmAssociateContextEx`。
- 注册表键 `SOFTWARE\Konami\SILENT HILL 4\1.00.000` 能打开但没有任何值，游戏用它的默认值。
- `CheckSpec.dll` 和 `drc.dll` 通过 `LoadLibraryA` / `GetProcAddress` 加载，故意不桥接：游戏拿到 NULL 就跳过。
- [src/win32/dshow.c](src/win32/dshow.c)：filter graph 交出游戏找的 pin、接受连接、Run 之后立刻报
  EC_COMPLETE，于是 FMV 被跳过而游戏不报错。
- exe 里的 D3DX 数学带 3DNow! 和 SSE2 路径，lifter 把它们留成 TODO stub；运行时上报的 CPU 没有这两个
  扩展，于是走 x87 的普通路径。

## 已知限制

- 过场动画不播。
- D3D8 只实现本作用到的那部分：一套固定的 VS/FS，顶点着色器的效果按声明和它用到的常量近似（MVP 或
  2D 缩放/偏移），纹理状态只处理 COLOROP/ALPHAOP 的几档，没有模板、裁剪面、多重纹理混合。
- 真机未验证，真机上的访客堆大小和 RSX 显存占用可能还要调。
- 崩了没有 backtrace，只能看 TTY。

## 仓库里没有什么

游戏本体、GOG 安装目录、从 exe 生成的 `src/recomp/gen`、构建产物都不进仓库，见 [.gitignore](.gitignore)。
你需要自备一份 GOG 版《Silent Hill 4》，再按上面的构建步骤自己编。

## 致谢

- **cutarev**：sh2-nx / sh3-nx 的运行时与工具，以及 xboxrecomp 的补丁。
- **sp00nznet**：xboxrecomp，x86 → C 的 lifter。
- **ThirteenAG**：SilentHill4.WidescreenFix，宽屏从这里来。
- **PSL1GHT / ps3toolchain**、**RPCS3**。

## English summary

A native PS3 port of the PC (GOG) version of *Silent Hill 4: The Room*. `SILENT HILL 4.exe` is statically
recompiled to C by xboxrecomp and built for the Cell PPU with PSL1GHT; the Windows layer the game expects
(Direct3D 8, DirectSound, DirectInput, kernel32, user32, DirectShow) is reimplemented on PSL1GHT's
RSX/libgcm, libaudio and io/pad. It is not an emulator. The runtime started from cutarev's sh2-nx / sh3-nx
ports for the Nintendo Switch and was retargeted here.

Status: boots and keeps rendering in RPCS3 at 1280x720 with the widescreen fix; audio (48 kHz stereo) and
gamepad input are wired up. Not yet verified on real CFW hardware. The FMVs are skipped for now.

Build: `tools/regen.sh` (needs `.venv` with capstone and `game/sh4.exe`) generates `src/recomp/gen`, then
`make -f Makefile.ps3` (needs ps3toolchain + PSL1GHT in `~/ps3dev`) writes `sh4-ps3.self`. Put the SELF
next to your `sh4.exe` and its `data/`, `demo/`, `sound/`, or into `/dev_hdd0/game/SH4PS3001/USRDIR`.
Optional `sh4.ini`: `resolution=WxH` (default 1280x720). The repository holds no game files; bring your own
GOG install.