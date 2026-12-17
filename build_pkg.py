#!/usr/bin/env python3
"""
Silent Hill 4: The Room (PS3) 一键构建与 PKG 打包工具（支持 macOS / Windows / Linux）。
用法示例：
  python3 build_pkg.py --game-dir "/path/to/Silent Hill 4"
  python3 build_pkg.py --game-dir "D:\\Games\\Silent Hill 4" --lite
"""

import argparse
import concurrent.futures
import os
import platform
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
TITLE_ID = "SH4PS3001"
CONTENT_ID = "UP0001-SH4PS3001_00-SILENTHILL4PS300"
DEFAULT_OUT = f"sh4-ps3-{TITLE_ID}.pkg"


def is_windows() -> bool:
    return platform.system().lower().startswith("win")


def find_exe(directory: Path, name: str) -> Path | None:
    """在指定目录查找可执行文件（兼容 Windows .exe 后缀）。"""
    candidates = [directory / f"{name}.exe", directory / name] if is_windows() else [directory / name]
    for p in candidates:
        if p.is_file():
            return p
    return None


def find_ps3dev(user_path: str | None) -> Path:
    """自动探测 PS3DEV 工具链根目录。"""
    candidates: list[Path] = []
    if user_path:
        candidates.append(Path(user_path).expanduser())
    if os.environ.get("PS3DEV"):
        candidates.append(Path(os.environ["PS3DEV"]).expanduser())
    home = Path.home()
    candidates.extend([
        home / "ps3dev",
        Path("/usr/local/ps3dev"),
        Path("/opt/ps3dev"),
    ])
    if is_windows():
        candidates.extend([
            Path("C:/ps3dev"),
            Path("C:/msys64/usr/local/ps3dev"),
            Path("C:/msys64/opt/ps3dev"),
            Path("C:/msys64/home") / os.environ.get("USERNAME", "") / "ps3dev",
        ])

    for c in candidates:
        if find_exe(c / "ppu" / "bin", "ppu-gcc") and find_exe(c / "bin", "pkg"):
            return c.resolve()

    raise FileNotFoundError(
        "未找到 PS3DEV 工具链（需要 ppu-gcc 与 pkg）。请安装 ps3toolchain + PSL1GHT，"
        "并设置 PS3DEV 环境变量或通过 --ps3dev 指定路径。"
    )


def find_python_with_capstone() -> Path:
    """确保用于重编译管线的 Python 环境中已安装 capstone。"""
    venv_py = ROOT / ".venv" / ("Scripts/python.exe" if is_windows() else "bin/python3")
    for py in [Path(sys.executable), venv_py]:
        if not py.is_file():
            continue
        res = subprocess.run(
            [str(py), "-c", "import capstone"],
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        if res.returncode == 0:
            return py

    raise RuntimeError(
        "当前 Python 环境缺少 capstone 库，无法执行静态重编译。\n"
        "请先运行：pip install -r requirements.txt（或在 .venv 中安装 capstone）。"
    )


def run_cmd(cmd: list[str], cwd: Path = ROOT, env: dict[str, str] | None = None, quiet: bool = False) -> None:
    """执行子进程命令并在失败时抛出明确异常。"""
    if not quiet:
        print(f"  > {' '.join(cmd)}")
    res = subprocess.run(
        cmd,
        cwd=str(cwd),
        env=env,
        stdout=subprocess.DEVNULL if quiet else None,
        stderr=subprocess.STDOUT if quiet else None,
    )
    if res.returncode != 0:
        raise RuntimeError(f"命令执行失败（退出码 {res.returncode}）：{' '.join(cmd)}")


def locate_game_dir(user_game_dir: str | None) -> tuple[Path, Path]:
    """定位用户游戏目录及主程序（SILENT HILL 4.exe 或 sh4.exe）。"""
    search_dirs: list[Path] = []
    if user_game_dir:
        search_dirs.append(Path(user_game_dir).expanduser())
    else:
        search_dirs.extend([ROOT / "game", ROOT / "gog_extracted"])

    for d in search_dirs:
        if not d.is_dir():
            continue
        for exe_name in ("sh4.exe", "SILENT HILL 4.exe"):
            p = d / exe_name
            if p.is_file():
                return d.resolve(), p.resolve()

    if not user_game_dir:
        raise FileNotFoundError(
            "未指定 --game-dir，且在 ./game 或 ./gog_extracted 中未找到游戏文件。\n"
            "请传入游戏目录：python build_pkg.py --game-dir \"/path/to/Silent Hill 4\""
        )
    raise FileNotFoundError(f"在目录 {user_game_dir} 中未找到 SILENT HILL 4.exe 或 sh4.exe。")


def run_regen_pipeline(py: Path, game_exe: Path) -> None:
    """跨平台执行静态重编译管线（等价于 tools/regen.sh）。"""
    print("\n[1/4] 正在将 sh4.exe 静态重编译为 C 代码（首次运行约需 5~8 分钟）...")
    game_dir = ROOT / "game"
    game_dir.mkdir(parents=True, exist_ok=True)
    local_exe = game_dir / "sh4.exe"
    if local_exe.resolve() != game_exe.resolve():
        shutil.copy2(game_exe, local_exe)

    b = ROOT / "build"
    b.mkdir(parents=True, exist_ok=True)
    x_dir = ROOT / "third_party" / "xboxrecomp"
    py_str = str(py)

    # 1. PE 节对齐、宽屏常量修补与 XBE 转换
    run_cmd([py_str, str(ROOT / "tools/realign_pe.py"), str(local_exe), str(b / "sh4a.exe")])
    run_cmd([py_str, str(ROOT / "tools/patch_exe.py"), str(b / "sh4a.exe"), str(b / "sh4_ws.exe")])
    run_cmd([py_str, str(ROOT / "tools/pe2xbe.py"), str(b / "sh4_ws.exe"), str(b / "sh4.xbe"), "--imports", str(b / "imports.json")])

    # 2. 两轮反汇编与函数种子识别
    run_cmd([py_str, "-m", "tools.xbe_parser", str(b / "sh4.xbe"), "--json", str(b / "sh4_analysis.json"), "--quiet"], cwd=x_dir)
    run_cmd([py_str, "-m", "tools.disasm", str(b / "sh4.xbe"), "--text-only", "-o", str(b / "disasm"), "--force"], cwd=x_dir, quiet=True)
    run_cmd([py_str, str(ROOT / "tools/seeds.py")], cwd=ROOT)
    run_cmd([py_str, "-m", "tools.disasm", str(b / "sh4.xbe"), "--text-only", "-o", str(b / "disasm"), "--force", "--seed-functions", str(b / "seeds.json")], cwd=x_dir, quiet=True)
    run_cmd([py_str, str(ROOT / "tools/fix_functions.py"), str(b / "sh4_ws.exe"), str(b / "disasm/functions.json")], cwd=ROOT)

    # 3. ABI 分析与 C 代码生成
    run_cmd([
        py_str, "-m", "tools.func_id", str(b / "sh4.xbe"),
        "--functions", str(b / "disasm/functions.json"),
        "--strings", str(b / "disasm/strings.json"),
        "--xrefs", str(b / "disasm/xrefs.json"),
        "-o", str(b / "func_id"),
    ], cwd=x_dir, quiet=True)
    run_cmd([
        py_str, "-m", "tools.abi_analysis", str(b / "sh4.xbe"),
        "--disasm-dir", str(b / "disasm"),
        "--func-id-dir", str(b / "func_id"),
        "--output-dir", str(b / "abi"),
    ], cwd=x_dir, quiet=True)
    run_cmd([
        py_str, "-m", "tools.recomp", str(b / "sh4.xbe"),
        "--all", "--split", "250", "--game-name", "sh4",
        "--gen-dir", str(ROOT / "src/recomp/gen"),
        "--setjmp", "0x5B56B8", "--longjmp", "0x5B563C",
        "--exclude-manual", str(ROOT / "src/game/sh4.c"),
        "--disasm-dir", str(b / "disasm"),
        "--func-id-dir", str(b / "func_id"),
        "--abi-dir", str(b / "abi"),
        "-o", str(b / "recomp"),
    ], cwd=x_dir, quiet=True)
    print("  [完成] 重编译 C 代码已生成到 src/recomp/gen/")


def build_elf_with_python(ps3dev: Path, jobs: int, clean: bool) -> Path:
    """不依赖 GNU Make 的纯 Python 并行编译实现（保证原生 Windows 也能直接编译）。"""
    build_dir = ROOT / "build_ps3"
    elf_path = ROOT / "sh4-ps3.elf"
    if clean:
        shutil.rmtree(build_dir, ignore_errors=True)
        if elf_path.exists():
            elf_path.unlink()
    build_dir.mkdir(parents=True, exist_ok=True)

    cc = str(find_exe(ps3dev / "ppu/bin", "ppu-gcc"))
    as_bin = str(find_exe(ps3dev / "ppu/bin", "ppu-as"))
    cgcomp = str(find_exe(ps3dev / "bin", "cgcomp"))
    bin2s = str(find_exe(ps3dev / "bin", "bin2s"))
    sprx = str(find_exe(ps3dev / "bin", "sprxlinker"))

    incs = [
        "-Isrc/recomp/gen",
        f"-I{ps3dev / 'ppu/include'}",
        f"-I{ps3dev / 'portlibs/ppu/include'}",
    ]
    base_flags = ["-mcpu=cell", "-D__PS3__", "-fwrapv", "-fno-strict-aliasing"]
    rt_flags = [*base_flags, "-O2", "-Wno-nonnull", *incs, "-Wall"]
    d3d_flags = [*base_flags, "-O3", "-fno-math-errno", "-fno-trapping-math", "-funroll-loops", "-Wno-nonnull", *incs, "-Wall"]
    gen_flags = [*base_flags, "-O1", "-w", *incs]

    # 编译着色器为 NV40 微码再转汇编目标文件
    shaders = [
        ("shaders/sh4_vp.vpa", "sh4_vp", "-v"),
        ("shaders/sh4_fp.fpa", "sh4_fp", "-f"),
        ("shaders/sh4_fp2x.fpa", "sh4_fp2x", "-f"),
        ("shaders/sh4_fp4x.fpa", "sh4_fp4x", "-f"),
    ]
    shd_objs: list[Path] = []
    for src_rel, stem, flag in shaders:
        src = ROOT / src_rel
        ext = "vpo" if flag == "-v" else "fpo"
        bin_out = build_dir / f"{stem}.{ext}"
        s_out = build_dir / f"{stem}_{ext}.s"
        o_out = build_dir / f"{stem}_{ext}.o"
        shd_objs.append(o_out)
        if not o_out.exists() or src.stat().st_mtime > o_out.stat().st_mtime:
            run_cmd([cgcomp, flag, "-a", str(src), str(bin_out)], quiet=True)
            res = subprocess.run([bin2s, "-a", "32", str(bin_out)], cwd=str(ROOT), capture_output=True, check=True)
            s_out.write_bytes(res.stdout)
            run_cmd([as_bin, str(s_out), "-o", str(o_out)], quiet=True)

    # 收集 C 源文件任务
    tasks: list[tuple[Path, Path, list[str]]] = []
    rt_srcs = [
        ROOT / "src/runtime/rt_core.c",
        ROOT / "src/runtime/host_ps3.c",
        *sorted((ROOT / "src/win32").glob("*.c")),
        ROOT / "src/d3d8/d3d8_ps3.c",
        ROOT / "src/game/sh4.c",
    ]
    rt_objs: list[Path] = []
    for src in rt_srcs:
        obj = build_dir / f"{src.stem}.o"
        rt_objs.append(obj)
        flags = d3d_flags if src.name == "d3d8_ps3.c" else rt_flags
        tasks.append((src, obj, flags))

    gen_srcs = sorted((ROOT / "src/recomp/gen").glob("*.c"))
    gen_objs: list[Path] = []
    for src in gen_srcs:
        obj = build_dir / f"gen_{src.stem}.o"
        gen_objs.append(obj)
        tasks.append((src, obj, gen_flags))

    # 增量判断是否需要重新编译
    pending = [
        (src, obj, flags)
        for src, obj, flags in tasks
        if not obj.exists() or src.stat().st_mtime > obj.stat().st_mtime
    ]
    if pending:
        print(f"  正在并行编译 {len(pending)} 个 C 源文件（线程数={jobs}）...")
        def compile_one(item: tuple[Path, Path, list[str]]) -> None:
            src, obj, flags = item
            run_cmd([cc, *flags, "-c", str(src), "-o", str(obj)], quiet=True)

        with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
            futs = [pool.submit(compile_one, t) for t in pending]
            for f in concurrent.futures.as_completed(futs):
                f.result()

    all_objs = [str(p) for p in (*rt_objs, *shd_objs, *gen_objs)]
    ldflags = [f"-L{ps3dev / 'ppu/lib'}", f"-L{ps3dev / 'portlibs/ppu/lib'}"]
    libs = ["-lrsx", "-lgcm_sys", "-laudio", "-lio", "-lsysutil", "-lrt", "-llv2", "-lsysmodule", "-lpthread", "-lm"]

    print("  正在链接 sh4-ps3.elf 并执行 sprxlinker...")
    run_cmd([cc, "-mcpu=cell", *ldflags, "-o", str(elf_path), *all_objs, *libs], quiet=True)
    run_cmd([sprx, str(elf_path)], quiet=True)
    return elf_path


def build_elf(ps3dev: Path, jobs: int, clean: bool) -> Path:
    """编译生成 sh4-ps3.elf（有 make 时优先调用 Makefile.ps3，否则回退纯 Python 编译）。"""
    print("\n[2/4] 正在编译 PS3 可执行文件 (sh4-ps3.elf)...")
    make_bin = shutil.which("make") or shutil.which("mingw32-make")
    if make_bin and not is_windows():
        env = os.environ.copy()
        env["PS3DEV"] = str(ps3dev)
        env["PSL1GHT"] = str(ps3dev)
        if clean:
            run_cmd([make_bin, "-f", "Makefile.ps3", "clean"], env=env)
        run_cmd([make_bin, "-f", "Makefile.ps3", f"-j{jobs}", "sh4-ps3.elf"], env=env)
        return ROOT / "sh4-ps3.elf"

    return build_elf_with_python(ps3dev, jobs, clean)


def copy_tree_progress(src: Path, dst: Path, label: str) -> None:
    """复制资源目录并显示文件数量提示。"""
    if not src.exists():
        print(f"  [跳过] 未找到 {label}（{src}）")
        return
    print(f"  正在复制 {label} ...")
    shutil.copytree(src, dst, dirs_exist_ok=True)


def build_pkg(
    ps3dev: Path,
    elf_path: Path,
    game_dir: Path,
    game_exe: Path,
    out_pkg: Path,
    lite: bool,
    no_movie: bool,
    resolution: str,
) -> None:
    """组装 PS3 标准目录并调用 sfo / make_self_npdrm / pkg / package_finalize 打包。"""
    print("\n[3/4] 正在组装 PKG 目录并签发 NPDRM EBOOT.BIN...")
    sfo_bin = find_exe(ps3dev / "bin", "sfo")
    npdrm_bin = find_exe(ps3dev / "bin", "make_self_npdrm")
    pkg_bin = find_exe(ps3dev / "bin", "pkg")
    finalize_bin = find_exe(ps3dev / "bin", "package_finalize")
    if not (sfo_bin and npdrm_bin and pkg_bin):
        raise FileNotFoundError("PS3DEV/bin 中缺少 sfo、make_self_npdrm 或 pkg 工具。")

    stage = ROOT / "build_pkg_stage"
    shutil.rmtree(stage, ignore_errors=True)
    usrdir = stage / "USRDIR"
    usrdir.mkdir(parents=True, exist_ok=True)
    (usrdir / "save").mkdir(exist_ok=True)

    # 1. 生成 PARAM.SFO
    sfo_xml = ROOT / "pkg/sfo.xml"
    if not sfo_xml.is_file():
        sfo_xml = ps3dev / "bin/sfo.xml"
    run_cmd([
        str(sfo_bin), "-f", str(sfo_xml), str(stage / "PARAM.SFO"),
        "--title=Silent Hill 4: The Room", f"--appid={TITLE_ID}",
    ])

    # 2. 复制 ICON0.PNG
    for icon_cand in (ROOT / "pkg/ICON0.PNG", ps3dev / "bin/ICON0.PNG"):
        if icon_cand.is_file():
            shutil.copy2(icon_cand, stage / "ICON0.PNG")
            break

    # 3. 生成 NPDRM EBOOT.BIN（注意 make_self_npdrm 必须直接输出名为 EBOOT.BIN 的文件）
    eboot_path = usrdir / "EBOOT.BIN"
    run_cmd([str(npdrm_bin), str(elf_path), str(eboot_path), CONTENT_ID])

    # 4. 复制 sh4.exe 与配置文件
    shutil.copy2(game_exe, usrdir / "sh4.exe")
    ini_src = game_dir / "sh4.ini"
    if ini_src.is_file():
        shutil.copy2(ini_src, usrdir / "sh4.ini")
    else:
        (usrdir / "sh4.ini").write_text(f"resolution={resolution}\ntrace=0\n", encoding="utf-8")

    # 5. 完整模式时打包游戏资源
    if not lite:
        for fname in ("input.ini", "sh4_caps.dat"):
            fpath = game_dir / fname
            if fpath.is_file():
                shutil.copy2(fpath, usrdir / fname)
        for dname in ("data", "demo", "sound"):
            copy_tree_progress(game_dir / dname, usrdir / dname, dname + "/")
        if not no_movie:
            copy_tree_progress(game_dir / "movie", usrdir / "movie", "movie/")
    else:
        print("  [轻量模式] 已跳过 data/ demo/ sound/ movie/，安装后请将资源上传至 /dev_hdd0/game/SH4PS3001/USRDIR/")

    # 6. 打包并签名 .pkg（先写入临时文件，避免中途被误用）
    print(f"\n[4/4] 正在生成 PS3 安装包：{out_pkg.name} ...")
    out_pkg.parent.mkdir(parents=True, exist_ok=True)
    tmp_pkg = out_pkg.with_suffix(".pkg.tmp")
    if tmp_pkg.exists():
        tmp_pkg.unlink()
    if out_pkg.exists():
        out_pkg.unlink()
    # 传给 pkg 的目录路径末尾必须带斜杠，否则内部条目会带前导 '/' 导致 RPCS3/PS3 报路径逃逸错误
    stage_arg = f"{stage}{os.sep}"
    run_cmd([str(pkg_bin), f"--contentid={CONTENT_ID}", stage_arg, str(tmp_pkg)])
    finalized = False
    if finalize_bin:
        print(f"  > {finalize_bin} {tmp_pkg}")
        res = subprocess.run([str(finalize_bin), str(tmp_pkg)], cwd=str(ROOT))
        if res.returncode == 0:
            finalized = True
        else:
            print(
                f"  [警告] package_finalize 失败（退出码 {res.returncode}），"
                "PSL1GHT 的 package_finalize 通常不支持 >2 GB 的 PKG。"
            )
            print("  [提示] 已保留完整的 Debug PKG（RPCS3 与支持 Debug PKG 的 CFW 可直接安装）；")
            print("         若目标 PS3（如 HEN）要求 Retail PKG，请使用 --lite 生成轻量包后通过 FTP 上传游戏资源。")

    tmp_pkg.replace(out_pkg)
    shutil.rmtree(stage, ignore_errors=True)
    size_mb = out_pkg.stat().st_size / (1024 * 1024)
    kind = "Retail" if finalized else "Debug"
    print(f"\n[成功] {kind} PKG 已生成：{out_pkg}（{size_mb:.1f} MB）")
    if size_mb > 4095:
        print("  [提示] 文件超过 4 GB（FAT32 单文件上限），请通过 NTFS/exFAT、FTP 或拆分工具传至 PS3。")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Silent Hill 4: The Room (PS3) 一键编译与 PKG 打包工具（支持 macOS / Windows）"
    )
    parser.add_argument("--game-dir", help="GOG 版 Silent Hill 4 游戏目录（含 SILENT HILL 4.exe 与 data/）")
    parser.add_argument("--out", default=DEFAULT_OUT, help=f"输出 PKG 路径（默认：{DEFAULT_OUT}）")
    parser.add_argument("--ps3dev", help="PS3DEV 工具链目录（默认自动探测 PS3DEV 环境变量或 ~/ps3dev）")
    parser.add_argument("--lite", action="store_true", help="仅打包轻量启动器 PKG（不含 data/demo/sound/movie）")
    parser.add_argument("--no-movie", action="store_true", help="完整打包时跳过 movie/（节省约 620 MB）")
    parser.add_argument("--resolution", default="1280x720", help="默认分辨率（写入 sh4.ini，默认 1280x720）")
    parser.add_argument("--regen", action="store_true", help="强制重新生成 src/recomp/gen 重编译代码")
    parser.add_argument("--clean", action="store_true", help="清理 build_ps3 后重新全量编译")
    parser.add_argument("-j", "--jobs", type=int, default=os.cpu_count() or 4, help="并行编译线程数")
    args = parser.parse_args()

    try:
        ps3dev = find_ps3dev(args.ps3dev)
        game_dir, game_exe = locate_game_dir(args.game_dir)
        print(f"PS3DEV   : {ps3dev}")
        print(f"游戏目录 : {game_dir}")

        gen_dispatch = ROOT / "src/recomp/gen/recomp_dispatch.c"
        if args.regen or not gen_dispatch.is_file():
            py = find_python_with_capstone()
            run_regen_pipeline(py, game_exe)
        else:
            print("\n[1/4] 检测到 src/recomp/gen/ 已存在，跳过重编译（如需强制重编译请加 --regen）。")

        elf_path = build_elf(ps3dev, args.jobs, args.clean)
        out_pkg = Path(args.out).expanduser()
        if not out_pkg.is_absolute():
            out_pkg = ROOT / out_pkg
        build_pkg(ps3dev, elf_path, game_dir, game_exe, out_pkg, args.lite, args.no_movie, args.resolution)
        return 0
    except Exception as exc:
        print(f"\n[错误] {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
