#!/usr/bin/env python3
"""
从 game/sh4.exe 提取全部 D3D8 vs_1_1 顶点着色器，离线翻译为 NVIDIA VP2.0 (!!VP2.0) 汇编，
调用 PSL1GHT cgcomp 编译为 RSX 硬件微码 (.vpo)，并生成 C 查表文件供 d3d8_ps3.c 直接绑定运行。

用法:
  python3 tools/gen_ps3_vs.py game/sh4.exe /path/to/cgcomp build_ps3/sh4_hw_vs.c [--dry-run]
"""
import os
import struct
import subprocess
import sys

N_PARAMS = {
    0: 0, 1: 2, 2: 3, 3: 3, 4: 4, 5: 3, 6: 2, 7: 2, 8: 3, 9: 3,
    10: 3, 11: 3, 12: 3, 13: 3, 14: 2, 15: 2, 16: 2, 17: 3, 18: 4,
    19: 2, 20: 3, 21: 3, 22: 3, 23: 3, 24: 3, 78: 2, 79: 2,
}
SUPPORTED_OPS = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 20, 21, 23}
SWZ_CH = "xyzw"


def extract_shaders(exe_path):
    data = open(exe_path, "rb").read()
    pe_off = struct.unpack_from("<I", data, 0x3C)[0]
    nsec = struct.unpack_from("<H", data, pe_off + 6)[0]
    opt_sz = struct.unpack_from("<H", data, pe_off + 20)[0]
    img_base = struct.unpack_from("<I", data, pe_off + 24 + 28)[0]
    sec_off = pe_off + 24 + opt_sz
    secs = []
    for i in range(nsec):
        s = sec_off + i * 40
        vsz, va, rsz, roff = struct.unpack_from("<IIII", data, s + 8)
        secs.append((roff, roff + rsz, img_base + va))

    def off_to_va(off):
        for a, b, va in secs:
            if a <= off < b:
                return va + (off - a)
        return 0

    sig = struct.pack("<I", 0xFFFE0101)
    pos = 0
    shaders = []
    while True:
        idx = data.find(sig, pos)
        if idx < 0:
            break
        pos = idx + 4
        p = idx + 4
        insts = []
        ok = False
        while p + 4 <= len(data) and len(insts) < 256:
            t = struct.unpack_from("<I", data, p)[0]
            if t == 0x0000FFFF:
                ok = len(insts) > 0
                break
            op = t & 0xFFFF
            if op == 0xFFFE:
                p += 4 + 4 * ((t >> 16) & 0x7FFF)
                continue
            if op not in N_PARAMS:
                break
            np = N_PARAMS[op]
            if op:
                toks = [struct.unpack_from("<I", data, p + 4 + 4 * k)[0] for k in range(np)]
                insts.append((op, toks))
            p += 4 + 4 * np
        if ok:
            va = off_to_va(idx)
            shaders.append((va, insts))
            pos = p + 4
    return shaders


def fmt_mask(mask):
    if mask == 0 or mask == 0xF:
        return ""
    return "." + "".join(SWZ_CH[i] for i in range(4) if mask & (1 << i))


def fmt_swz(sw):
    if sw == 0xE4:
        return ""
    c0 = SWZ_CH[sw & 3]
    c1 = SWZ_CH[(sw >> 2) & 3]
    c2 = SWZ_CH[(sw >> 4) & 3]
    c3 = SWZ_CH[(sw >> 6) & 3]
    if c0 == c1 == c2 == c3:
        return "." + c0
    return "." + c0 + c1 + c2 + c3


def fmt_src(tok, scalar_comp=None, rel_out=None):
    rt = (tok >> 28) & 7
    idx = tok & 0x7FF
    rel = (tok >> 13) & 1
    sw = (tok >> 16) & 0xFF
    neg = ((tok >> 24) & 0xF) == 1
    if rt == 0:
        name = f"R{idx}"
    elif rt == 1:
        name = f"v[{idx}]"
    elif rt == 2:
        # cgcomp 的 VP2.0 解析器不识别 c[A0.x + N]，先输出 c[N] 让 cgcomp 正确编码源槽与偏移，
        # 再在 .vpo 微码后处理中置位 NV40_VP_INST_INDEX_CONST (w3 |= 2)
        if rel and rel_out is not None:
            rel_out[0] = True
        name = f"c[{idx}]"
    else:
        return None
    if scalar_comp is not None:
        comp = SWZ_CH[(sw >> (2 * scalar_comp)) & 3]
        return f"{'-' if neg else ''}{name}.{comp}"
    return f"{'-' if neg else ''}{name}{fmt_swz(sw)}"


def dst_reg_name(dtok):
    dt = (dtok >> 28) & 7
    di = dtok & 0x7FF
    if dt == 0 and di < 12:
        return f"R{di}"
    if dt == 4 and di == 0:
        return "R12"  # oPos
    if dt == 5 and di == 0:
        return "R13"  # oD0
    if dt == 6 and di == 0:
        return "R14"  # oT0
    if dt == 3:
        return "A0"
    return None  # oPts / oFog / oD1 / oT1..7 -> 跳过


def translate_to_vpa(va, insts):
    lines = [
        "!!VP2.0",
        f"# Auto-translated from sh4.exe vs_1_1 @ 0x{va:08X}",
        "# c[0..95]=D3D8 vsc, c[96]=col_scale, c[97]=col_bias, c[98]=(0,0.5,0,1), c[99]=(1,1,1,1)",
    ]
    asm = []
    rel_inst_indices = []

    def emit(stmt, is_rel=False):
        if is_rel:
            rel_inst_indices.append(len(asm))
        asm.append(stmt)

    emit("MOV R12, c[98].xxxw;")
    emit("MOV R13, c[99];")
    emit("MOV R14, c[98].xxxw;")

    for op, toks in insts:
        if op not in SUPPORTED_OPS:
            return None, []
        dtok = toks[0]
        dname = dst_reg_name(dtok)
        if dname is None:
            continue
        dmask = (dtok >> 16) & 0xF
        if dmask == 0:
            dmask = 0xF
        ms = fmt_mask(dmask)

        if dname == "A0":
            # D3D8 mov a0.x, src 按四舍五入取整，VP2.0 ARL 向下取整 -> 先加 c[98].y (0.5)
            if op != 1:
                return None, []
            rel_f = [False]
            s0 = fmt_src(toks[1], scalar_comp=0, rel_out=rel_f)
            if s0 is None:
                return None, []
            if ((toks[1] >> 28) & 7) == 2:
                # 避免 ADD 同时访问两个不同常量槽
                emit(f"MOV R15.x, {s0};", is_rel=rel_f[0])
                emit("ADD R15.x, R15.x, c[98].y;")
            else:
                emit(f"ADD R15.x, {s0}, c[98].y;")
            emit("ARL A0.x, R15.x;")
            continue

        rel_f = [False]
        if op == 1:  # mov
            s0 = fmt_src(toks[1], rel_out=rel_f)
            emit(f"MOV {dname}{ms}, {s0};", is_rel=rel_f[0])
        elif op == 2:  # add
            s0, s1 = fmt_src(toks[1], rel_out=rel_f), fmt_src(toks[2], rel_out=rel_f)
            emit(f"ADD {dname}{ms}, {s0}, {s1};", is_rel=rel_f[0])
        elif op == 3:  # sub
            s0, s1 = fmt_src(toks[1], rel_out=rel_f), fmt_src(toks[2], rel_out=rel_f)
            s1_neg = s1[1:] if s1.startswith("-") else ("-" + s1)
            emit(f"ADD {dname}{ms}, {s0}, {s1_neg};", is_rel=rel_f[0])
        elif op == 4:  # mad
            s0 = fmt_src(toks[1], rel_out=rel_f)
            s1 = fmt_src(toks[2], rel_out=rel_f)
            s2 = fmt_src(toks[3], rel_out=rel_f)
            emit(f"MAD {dname}{ms}, {s0}, {s1}, {s2};", is_rel=rel_f[0])
        elif op == 5:  # mul
            s0, s1 = fmt_src(toks[1], rel_out=rel_f), fmt_src(toks[2], rel_out=rel_f)
            emit(f"MUL {dname}{ms}, {s0}, {s1};", is_rel=rel_f[0])
        elif op == 6:  # rcp
            s0 = fmt_src(toks[1], scalar_comp=3, rel_out=rel_f)
            emit(f"RCP {dname}{ms}, {s0};", is_rel=rel_f[0])
        elif op == 7:  # rsq
            s0 = fmt_src(toks[1], scalar_comp=3, rel_out=rel_f)
            if s0.startswith("-"):
                s0 = s0[1:]
            emit(f"RSQ {dname}{ms}, |{s0}|;", is_rel=rel_f[0])
        elif op == 8:  # dp3
            s0, s1 = fmt_src(toks[1], rel_out=rel_f), fmt_src(toks[2], rel_out=rel_f)
            emit(f"DP3 {dname}{ms}, {s0}, {s1};", is_rel=rel_f[0])
        elif op == 9:  # dp4
            s0, s1 = fmt_src(toks[1], rel_out=rel_f), fmt_src(toks[2], rel_out=rel_f)
            emit(f"DP4 {dname}{ms}, {s0}, {s1};", is_rel=rel_f[0])
        elif op == 10:  # min
            s0, s1 = fmt_src(toks[1], rel_out=rel_f), fmt_src(toks[2], rel_out=rel_f)
            emit(f"MIN {dname}{ms}, {s0}, {s1};", is_rel=rel_f[0])
        elif op == 11:  # max
            s0, s1 = fmt_src(toks[1], rel_out=rel_f), fmt_src(toks[2], rel_out=rel_f)
            emit(f"MAX {dname}{ms}, {s0}, {s1};", is_rel=rel_f[0])
        elif op in (20, 21, 23):  # m4x4, m4x3, m3x3
            s0 = fmt_src(toks[1])
            mtok = toks[2]
            mtype = (mtok >> 28) & 7
            midx = mtok & 0x7FF
            mrel = (mtok >> 13) & 1
            dp = "DP3" if op == 23 else "DP4"
            nr = 4 if op == 20 else 3
            rmask = dmask & (0xF if nr == 4 else 0x7)
            for row in range(nr):
                if not (rmask & (1 << row)):
                    continue
                if mtype == 2:
                    mreg = f"c[{midx + row}]"
                    emit(f"{dp} R15.{SWZ_CH[row]}, {s0}, {mreg};", is_rel=bool(mrel))
                elif mtype == 0:
                    emit(f"{dp} R15.{SWZ_CH[row]}, {s0}, R{midx + row};")
                else:
                    return None, []
            if rmask:
                emit(f"MOV {dname}{fmt_mask(rmask)}, R15;")
        else:
            return None, []

    # 钳位漫反射颜色到 [0,1] 并应用 TSS/PS 颜色缩放偏置（NV40 单指令仅支持读取 1 个常量槽，必须拆成 MUL + ADD）
    emit("MAX R13, R13, c[98].x;")
    emit("MIN R13, R13, c[99];")
    emit("MUL R13, R13, c[96];")
    emit("ADD R13, R13, c[97];")
    emit("MOV o[HPOS], R12;")
    emit("MOV o[COL0], R13;")
    emit("MOV o[TEX0], R14;")
    lines.extend(asm)
    lines.append("END")
    return "\n".join(lines) + "\n", rel_inst_indices


def patch_vpo_rel_consts(blob, rel_inst_indices):
    if not rel_inst_indices:
        return blob
    ba = bytearray(blob)
    n_inst = struct.unpack_from(">I", ba, 8)[0]
    ucode_off = struct.unpack_from(">I", ba, 20)[0]
    for idx in rel_inst_indices:
        if idx >= n_inst:
            raise ValueError(f"rel_inst_idx {idx} >= n_inst {n_inst}")
        off = ucode_off + idx * 16
        w0 = struct.unpack_from(">I", ba, off)[0]
        w3 = struct.unpack_from(">I", ba, off + 12)[0]
        # 选择 A0.x (ADDR_REG_SELECT_1=0, ADDR_SWZ=0) 并置位 NV40_VP_INST_INDEX_CONST (bit 1)
        w0 &= ~((1 << 24) | 3)
        w3 |= (1 << 1)
        struct.pack_into(">I", ba, off, w0)
        struct.pack_into(">I", ba, off + 12, w3)
    return bytes(ba)


def main():
    if len(sys.argv) < 4:
        print("Usage: gen_ps3_vs.py <sh4.exe> <cgcomp> <out.c> [--dry-run]", file=sys.stderr)
        sys.exit(1)
    exe_path, cgcomp, out_c = sys.argv[1], sys.argv[2], sys.argv[3]
    dry_run = "--dry-run" in sys.argv[4:]

    shaders = extract_shaders(exe_path)
    out_dir = os.path.dirname(os.path.abspath(out_c))
    vpa_dir = os.path.join(out_dir, "vs_vpa")
    os.makedirs(vpa_dir, exist_ok=True)

    compiled = []
    failed = 0
    patched_shaders = 0
    for va, insts in shaders:
        vpa, rel_indices = translate_to_vpa(va, insts)
        if vpa is None:
            failed += 1
            continue
        vpa_path = os.path.join(vpa_dir, f"vs_{va:08X}.vpa")
        vpo_path = os.path.join(vpa_dir, f"vs_{va:08X}.vpo")
        with open(vpa_path, "w") as f:
            f.write(vpa)
        if dry_run:
            compiled.append((va, b""))
            continue
        rc = subprocess.run([cgcomp, "-v", "-a", vpa_path, vpo_path],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if rc.returncode != 0 or not os.path.exists(vpo_path):
            print(f"[gen_ps3_vs] warn: cgcomp failed for 0x{va:08X}: {rc.stderr.decode(errors='ignore').strip()}",
                  file=sys.stderr)
            failed += 1
            continue
        blob = open(vpo_path, "rb").read()
        if rel_indices:
            blob = patch_vpo_rel_consts(blob, rel_indices)
            with open(vpo_path, "wb") as f:
                f.write(blob)
            patched_shaders += 1
        compiled.append((va, blob))

    print(f"[gen_ps3_vs] extracted={len(shaders)} compiled={len(compiled)} skipped={failed} rel_patched={patched_shaders}")
    if dry_run:
        return

    with open(out_c, "w") as f:
        f.write("/* Auto-generated by tools/gen_ps3_vs.py — do not edit */\n")
        f.write("#include <stdint.h>\n\n")
        f.write("typedef struct { uint32_t va; const uint8_t *vpo; uint32_t size; } Ps3HwVsEntry;\n\n")
        for va, blob in compiled:
            f.write(f"static const uint8_t hw_vs_{va:08X}[] __attribute__((aligned(32))) = {{\n")
            for i in range(0, len(blob), 16):
                chunk = blob[i:i + 16]
                f.write("    " + ", ".join(f"0x{b:02x}" for b in chunk) + ",\n")
            f.write("};\n")
        f.write("\nconst Ps3HwVsEntry ps3_hw_vs_table[] = {\n")
        for va, blob in compiled:
            f.write(f"    {{ 0x{va:08X}u, hw_vs_{va:08X}, {len(blob)}u }},\n")
        f.write("};\n")
        f.write(f"const int ps3_hw_vs_count = {len(compiled)};\n")


if __name__ == "__main__":
    main()
