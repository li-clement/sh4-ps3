# Silent Hill 4: The Room — PS3 原生移植版（PSL1GHT）

[English](README.md) | **中文**

> **状态：在 RPCS3 中已能启动、进入游戏并持续稳定渲染；PS3 真机（CFW）尚未验证。本仓库不包含任何游戏本体文件。**

![Silent Hill 4: The Room 在 RPCS3 上的标题画面](docs/screenshot_title.png)

---

## 这是什么

本项目将 GOG 版 PC《Silent Hill 4: The Room》的 `SILENT HILL 4.exe`（32 位 x86）通过 [xboxrecomp](third_party/xboxrecomp) 静态重编译为 C 代码，再使用 **PSL1GHT** 交叉编译为运行在 PS3 Cell PPU 上的原生程序。

它**不是模拟器**：游戏自身的 x86 机器码被逐函数静态翻译为 C 函数，而游戏依赖的 Windows API 与组件（Direct3D 8、DirectSound、DirectInput、kernel32、user32、DirectShow）由 [src/](src) 下的原生实现接管——分别映射到 PS3 的 **RSX / `libgcm`**（图形）、**`libaudio`**（音频）和 **`io/pad`**（手柄输入与震动）。

运行时架构基于 cutarev 的 [sh2-nx](https://github.com/cutarev/sh2-nx) / [sh3-nx](https://github.com/cutarev/sh3-nx)（Nintendo Switch）移植并重构为 PS3 目标：
- [src/runtime/host_ps3.c](src/runtime/host_ps3.c)：PPU 线程管理与 32 位访客内存分段映射
- [src/d3d8/d3d8_ps3.c](src/d3d8/d3d8_ps3.c)：Direct3D 8 → RSX（`libgcm`）渲染后端
- [Makefile.ps3](Makefile.ps3)：PS3 构建入口（含 NV40 着色器编译与 `make_self` 打包）

---

## 最新进展

- **RPCS3 稳定运行**：可从启动、过场视频到开门切图全流程稳定运行，默认 `1280x720` 分辨率与 `hor+` 宽屏修复均已生效（此前已知的卡死、FIFO 溢出死锁与内存耗尽闪退问题已全部修复）。
- **RSX 硬件着色器、命令缓冲与亮度修复**：
  - 通过 `tools/gen_ps3_vs.py` 将全部 210 个 `vs_1_1` 顶点着色器下放至 RSX 硬件顶点程序（NV40 微码）。
  - 新增 `MODULATE2X`（[shaders/sh4_fp2x.fpa](shaders/sh4_fp2x.fpa)）与 `MODULATE4X`（[shaders/sh4_fp4x.fpa](shaders/sh4_fp4x.fpa)）片段着色器，完整匹配游戏内光照与贴图倍率混合。
  - 实现 `IDirect3DDevice8::SetGammaRamp` 联动 `dev_Present` 的零拷贝硬件乘法混合亮度调节（`GCM_DST_COLOR + GCM_ONE`），保留纯黑像素同时支持游戏内 Gamma 调整。
  - 增加帧中 RSX 命令缓冲安全回绕（`rsx_fifo_wrap_now()` / `rsx_fifo_ensure()` 在 Draw、常量上传、Clear 与 `dev_Present` 处按 448 KB 阈值保护），彻底消除复杂切图首帧触发 `librsx` 默认回调引起的死锁。
- **访客内存扩容与显存兜底**：
  - 通过回收 C 堆空闲余量作为第二段连续访客堆，将 PS3 访客堆总上限提升至 **150 MB**（[src/runtime/host_ps3.c](src/runtime/host_ps3.c)），并配合哨兵保护、`best-fit` 分配、末尾块回缩与隔离区自动清理显著降低碎片（[src/runtime/rt_core.c](src/runtime/rt_core.c)）。
  - 为 D3D8 小型影子资源新增 128 MB RSX 显存池高端反向分配兜底（`vram_guest_alloc_high()`，`vram_blks` 上限扩至 512），主存紧张时自动溢出到显存。
- **音频、输入与过场动画**：`libaudio` 48 kHz 立体声输出、`io/pad` 端口 0 手柄输入（含死区与震动），以及基于 `pl_mpeg` 的 `movie/*.pac` MPEG-1 视频与 MP2 音轨解码（[src/win32/dshow.c](src/win32/dshow.c)）均已接通。
- **真机状态**：尚未在 PS3 实机验证。产物为 PSL1GHT `make_self` 生成的 SELF 或通过 [build_pkg.py](build_pkg.py) 打包的 NPDRM PKG，需要 CFW（自制系统）运行。
- **调试提示**：PS3 环境无崩溃 backtrace，排查问题请查看 `TTY.log` / stderr 输出。

---

## 构建指南

### 一键生成 PS3 PKG（支持 macOS / Windows）

准备好 GOG 版《Silent Hill 4》游戏目录并安装好 `ps3toolchain` + `PSL1GHT` 后，直接运行 [build_pkg.py](build_pkg.py) 即可自动完成静态重编译（如尚未生成）、交叉编译与标准 `.pkg` 安装包打包（Title ID：`SH4PS3001`）：

```sh
# 完整安装包（包含 EBOOT.BIN、sh4.exe、data/、demo/、sound/、movie/）
python3 build_pkg.py --game-dir "/path/to/Silent Hill 4"

# 轻量启动器包（约 8.5 MB，不含大资源；适合自行通过 FTP 上传资源到 /dev_hdd0/game/SH4PS3001/USRDIR/）
python3 build_pkg.py --game-dir "/path/to/Silent Hill 4" --lite
```

- 原生支持 **macOS**、**Linux** 与 **Windows**（自动探测 `PS3DEV`，在无 `make` 的 Windows 环境下会自动使用 Python 多线程并行编译）。
- 常用参数：`--no-movie`（跳过 `movie/` 节省约 620 MB）、`--resolution 1280x720`、`--ps3dev <路径>`、`--regen`、`--clean`。

### 手动分步构建

仓库不包含自动生成的重编译源码（`src/recomp/gen/`），因此需要先从原版 exe 生成 C 代码，再编译 PS3 目标：

```sh
python3 -m venv .venv && .venv/bin/pip install capstone
cp "/path/to/Silent Hill 4/SILENT HILL 4.exe" game/sh4.exe
ROOT=$PWD sh tools/regen.sh    # exe -> src/recomp/gen，约 6 分钟
make -f Makefile.ps3           # 约 10 分钟 -> 生成 sh4-ps3.elf 和 sh4-ps3.self
```

### 构建说明

- **重编译管线（[tools/regen.sh](tools/regen.sh)）**：基于 xboxrecomp 执行 PE 对齐 → 宽屏常量修补 → PE 转 XBE → 反汇编 → ABI 分析 → 逐函数重编译。[src/game/sh4.c](src/game/sh4.c) 中手写替换的函数通过 `--exclude-manual` 排除（原函数在需要时以 `sub_XXXX_gen` 保留）。
- **工具链要求**：需要 `ps3toolchain` + `PSL1GHT`（默认路径 `~/ps3dev`，可通过 `make -f Makefile.ps3 PS3DEV=/path/to/ps3dev` 覆盖），依赖 `ppu-gcc`、`ppu-as`、`cgcomp`、`bin2s`、`sprxlinker`、`make_self`。
- **着色器编译**：[shaders/sh4_vp.vpa](shaders/sh4_vp.vpa)、[shaders/sh4_fp.fpa](shaders/sh4_fp.fpa)、[shaders/sh4_fp2x.fpa](shaders/sh4_fp2x.fpa)、[shaders/sh4_fp4x.fpa](shaders/sh4_fp4x.fpa) 经 `cgcomp` 编译为 RSX NV40 微码，再由 `bin2s` 转为汇编链入 ELF。
- **桌面调试构建**：仓库中保留的 [CMakeLists.txt](CMakeLists.txt)（SDL2 + OpenGL）仅用于在 PC 上调试访客逻辑；PS3 目标请始终使用 `Makefile.ps3`。

---

## 运行方式

### 1. 准备游戏目录

程序启动时会优先检查可执行文件所在目录（例如 `/app_home`）是否存在 `sh4.exe`；若不存在，则回退到内置路径 `/dev_hdd0/game/SH4PS3001/USRDIR`。找到后会 `chdir` 到该目录，后续资源读取、存档与日志均以此为基准。

将 `sh4-ps3.self` 与以下游戏文件放在同一目录下即可：

```text
sh4.exe          GOG 安装目录中的 "SILENT HILL 4.exe"（重命名为 sh4.exe）
input.ini
sh4_caps.dat
data/            约 1.2 GB
demo/            约 1.7 GB
sound/           约 35 MB
movie/           可选，约 620 MB（当前版本会跳过播放）
save/            空目录（用于存放存档）
sh4.ini          可选配置文件
```

### 2. 在 RPCS3 中启动与无界面测试

[tools/rpcs3_run.sh](tools/rpcs3_run.sh) 是用于在 macOS 上进行无界面自动化验证的脚本：清空 TTY 日志并启动 `sh4-ps3.self`，等待日志命中指定关键字（默认 `frame=150`）、进程退出或超时后打印 TTY 尾部；传入 `SHOT=/tmp/x.png` 可在退出前自动截图。

```sh
SHOT=/tmp/shot.png tools/rpcs3_run.sh dev_Present 300
```

### 3. `sh4.ini` 配置项

```ini
resolution=1280x720
trace=0
```

- `resolution`：默认 `1280x720`，支持范围 `320x240` 至 `1920x1440`。同时控制显示输出模式、渲染分辨率与宽屏比例计算。
- `trace`：设为 `1` 时逐条记录 Win32/D3D8 桥接调用（会显著拖慢帧率，仅用于定位特定 API 问题）。
- 日志输出统一走 `stderr`（RPCS3 下对应 `TTY.log`，真机对应 TTY）。原 Switch/Linux 版的 `log=` 与 `cores=` 配置项在 PS3 上不生效。

---

## 宽屏适配（Widescreen Fix）

移植自 ThirteenAG 的 [SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack)：
- 游戏始终按照 `sh4.ini` 中的 `resolution=` 渲染，忽略游戏内置菜单的 Resolution 选项。
- 宽高比大于 `4:3` 时自动启用相机横向扩展（`hor+`），菜单、文字与 HUD 保持居中 `4:3` 区域，全屏淡入淡出与后期滤镜铺满整屏，并剔除为 `4:3` 设计的过场黑边与部分屏幕空间残留特效。
- 大部分逻辑在 [src/game/sh4.c](src/game/sh4.c) 中依据调用返回地址区分，少数函数内的立即数由 [tools/patch_exe.py](tools/patch_exe.py) 修补。
- 当设置为 `resolution=640x480` 或其他 `4:3` 分辨率时，所有参数回退为原版 `4:3` 行为。

---

## PS3 底层架构实现

- **访客内存映射**：将 32 位 Xbox/x86 地址空间按 1 MB 分段映射到 PS3 内存，代码镜像区固定 16 MB，堆区自适应分配（138–184 MB，RPCS3 下为 160 MB），跨段 `memcpy` 不会踩坏宿主堆。
- **RSX 渲染管线**：D3D8 COM 接口翻译为 `libgcm` 命令，原生上传 DXT1/DXT3/DXT5 压缩纹理及非压缩纹理，双帧缓冲轮换呈现。顶点位置依据 `vs_1_1` 常量（3D MVP 或 2D 缩放偏移）在 CPU 端完成变换后送入固定顶点着色器 `sh4_vp.vpa`，片段阶段根据 `D3DTSS_COLOROP` 在 `sh4_fp` / `sh4_fp2x` / `sh4_fp4x` 间切换。
- **多线程调度**：每个访客线程 1:1 映射到 PPU 线程，通过互斥量 + 条件变量实现 Win32 `SuspendThread` / `ResumeThread`（Cell 只有一个物理 PPU 核心，不做绑核）。

---

## 与 `sh3-nx` 的主要差异

- **新增 PS3 专属后端**：[src/runtime/host_ps3.c](src/runtime/host_ps3.c)、[src/d3d8/d3d8_ps3.c](src/d3d8/d3d8_ps3.c)、[src/win32/dsound.c](src/win32/dsound.c)（`libaudio`）、[src/win32/dinput.c](src/win32/dinput.c)（`io/pad`）、[shaders/](shaders)、[Makefile.ps3](Makefile.ps3)、[tools/rpcs3_run.sh](tools/rpcs3_run.sh)。
- **PE 节对齐（[tools/realign_pe.py](tools/realign_pe.py)）**：GOG 原版 exe 为 `0x200` 文件对齐，重编译管线要求节的文件偏移等于 RVA。
- **CRT 函数替换（[src/game/sh4.c](src/game/sh4.c)）**：将静态链接 CRT 中的两处 `memcpy`（`0x57FE90`、`0x576BC0`）替换为手写安全实现。
- **新增 Win32 导入垫片**：补齐 SH4 用到但 SH3 未用到的 API，包括 `GetVersion`、`RtlUnwind`、`MsgWaitForMultipleObjects`、`GetQueueStatus`、`PostThreadMessageA`、`GetDesktopWindow`、`DestroyWindow`、`UnregisterClassA`、`GetWindowPlacement`、`GetClientRect`、`RegSetValueExA`、`RegDeleteValueA`、`ImmAssociateContextEx`。
- **注册表与可选 DLL**：`SOFTWARE\Konami\SILENT HILL 4\1.00.000` 可正常打开并返回空值，由游戏使用默认配置；`CheckSpec.dll` 与 `drc.dll` 故意不桥接，游戏通过 `LoadLibraryA` 拿到 `NULL` 后自动跳过。
- **DirectShow 过场解码（[src/win32/dshow.c](src/win32/dshow.c)）**：通过 `pl_mpeg` 解码 `movie/*.pac` 中的 MPEG-1 视频与 MP2 音轨（线性重采样至 48 kHz 送入 `dsound` 混音器），并直接投递至游戏自身的视频渲染器。
- **CPU 指令集回退**：exe 中包含 D3DX 的 3DNow! 与 SSE2 路径（重编译阶段保留为 TODO stub），运行时向游戏报告无此扩展，使其自动走常规 x87 路径。

---

## 已知限制

- **PS3 实机（CFW）尚未验证**：目前所有功能与性能均在 RPCS3 下测试；真机上的访客堆上限、C 堆余量与 RSX 显存分配可能仍需微调。
- **D3D8 仅覆盖本作使用子集**：[src/d3d8/d3d8_ps3.c](src/d3d8/d3d8_ps3.c) 已支持 210 个硬件下放的 `vs_1_1` 顶点程序、`ps_1_1` 常量 Alpha 覆盖、Swizzled 纹理与 Mipmap、立方体贴图上传及 1x/2x/4x 调制，但未实现硬件模板缓冲、自定义裁剪面与通用复杂多阶段纹理混合。
- **崩溃时无调用栈（backtrace）**：需依赖 `TTY.log` / `RPCS3.log` 排查。

---

## 仓库内容说明

游戏本体、GOG 安装目录、自动生成的 `src/recomp/gen/` 以及编译产物（`.elf` / `.self`）均已通过 [.gitignore](.gitignore) 排除，不会提交到仓库。请自备正版 GOG《Silent Hill 4: The Room》并按上述步骤本地构建。

---

## 致谢

- **cutarev**：[sh2-nx](https://github.com/cutarev/sh2-nx) / [sh3-nx](https://github.com/cutarev/sh3-nx) 运行时框架、工具链及 xboxrecomp 补丁。
- **sp00nznet**：[xboxrecomp](third_party/xboxrecomp)（x86 → C 静态重编译器）。
- **ThirteenAG**：[SilentHill4.WidescreenFix](https://github.com/ThirteenAG/WidescreenFixesPack) 宽屏补丁逻辑。
- **PSL1GHT / ps3toolchain** 与 **RPCS3** 团队。
