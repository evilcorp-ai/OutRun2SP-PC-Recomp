"""VP2.0 / ARBfp1.0 / FP2.0 -> GLSL 330 core shader transpiler for OutRun 2 SP SDX."""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple


PROJECT_ROOT = Path(__file__).resolve().parent.parent.parent
SRC_SHADERS = PROJECT_ROOT / "private" / "assets" / "shader"
OUT_SHADERS = PROJECT_ROOT / "generated" / "shaders"


_VS_ATTRIB_MAP = {
    "OPOS": ("a_pos", 0),
    "WGHT": ("a_weight", 1),
    "NRML": ("a_normal", 2),
    "COL0": ("a_col0", 3),
    "COL1": ("a_col1", 4),
    "FOGC": ("a_fogc", 5),
    "TEX0": ("a_tex0", 8),
    "TEX1": ("a_tex1", 9),
    "TEX2": ("a_tex2", 10),
    "TEX3": ("a_tex3", 11),
    "TEX4": ("a_tex4", 12),
    "TEX5": ("a_tex5", 13),
    "TEX6": ("a_tex6", 14),
    "TEX7": ("a_tex7", 15),
    "0": ("a_pos", 0),
    "1": ("a_weight", 1),
    "2": ("a_normal", 2),
    "3": ("a_col0", 3),
    "4": ("a_col1", 4),
    "5": ("a_fogc", 5),
    "8": ("a_tex0", 8),
    "9": ("a_tex1", 9),
    "10": ("a_tex2", 10),
    "11": ("a_tex3", 11),
    "12": ("a_tex4", 12),
    "13": ("a_tex5", 13),
    "14": ("a_tex6", 14),
    "15": ("a_tex7", 15),
}


def _decode_shader_text(path: Path) -> str:
    raw = path.read_bytes()
    try:
        return raw.decode("cp932")
    except UnicodeDecodeError:
        return raw.decode("latin-1")


def _strip_comments(text: str) -> List[str]:
    out: List[str] = []
    for raw in text.splitlines():
        line = raw.split("#", 1)[0].strip()
        if not line:
            continue
        # Handle any stray non-ASCII comment line left by Shift-JIS wrapping
        if any(ord(ch) > 127 for ch in line):
            continue
        out.append(line)
    return out


def _split_mask_and_swizzle(expr: str) -> Tuple[str, Optional[str]]:
    # Separates trailing .xyzw / .rgb / .x etc. from register name
    m = re.match(r"^(.+?)\.([xyzwrgba]+)$", expr)
    if m:
        swiz = m.group(2).replace("r", "x").replace("g", "y").replace("b", "z").replace("a", "w")
        return m.group(1), swiz
    return expr, None


def _translate_vs_src(token: str, temps: set[str], used_attrs: set[str]) -> str:
    token = token.strip()
    neg = False
    abs_val = False
    if token.startswith("-"):
        neg = True
        token = token[1:].strip()
    if token.startswith("|") and token.endswith("|"):
        abs_val = True
        token = token[1:-1].strip()

    base, swiz = _split_mask_and_swizzle(token)

    if base.startswith("v[") and base.endswith("]"):
        key = base[2:-1].strip()
        attr, _ = _VS_ATTRIB_MAP.get(key, (f"a_v{key}", 0))
        used_attrs.add(key)
        expr = attr
    elif base.startswith("c[") and base.endswith("]"):
        idx = base[2:-1].strip()
        # Handle A0.x relative addressing if present
        idx = re.sub(r"A0\.x", "int(A0.x)", idx)
        expr = f"u_vs_const[{idx}]"
    elif re.match(r"^R\d+$", base):
        temps.add(base)
        expr = base
    elif base == "A0":
        expr = "A0"
    else:
        expr = base

    if swiz:
        expr = f"({expr}).{swiz}"
    else:
        expr = f"({expr})"
    if abs_val:
        expr = f"abs{expr}"
    if neg:
        expr = f"(-{expr})"
    return expr


def _translate_vs_dst(token: str, temps: set[str], used_outs: set[str]) -> Tuple[str, str]:
    token = token.strip()
    base, mask = _split_mask_and_swizzle(token)
    if base.startswith("o[") and base.endswith("]"):
        key = base[2:-1].strip()
        used_outs.add(key)
        if key == "HPOS":
            dst = "gl_Position"
        else:
            dst = f"v_{key.lower()}"
    elif re.match(r"^R\d+$", base):
        temps.add(base)
        dst = base
    elif base == "A0":
        dst = "A0"
    else:
        dst = base
    return dst, (mask or "xyzw")


def _coerce_vec(expr: str, swiz_len: int) -> str:
    if swiz_len == 1:
        return f"vec4({expr}).x"
    if swiz_len == 2:
        return f"vec2({expr})"
    if swiz_len == 3:
        return f"vec3({expr})"
    return f"vec4({expr})"


def _assign(dst: str, mask: str, rhs: str) -> str:
    if mask == "xyzw":
        return f"    {dst} = vec4({rhs});"
    n = len(mask)
    if n == 1:
        return f"    {dst}.{mask} = ({rhs}).x;"
    return f"    {dst}.{mask} = vec4({rhs}).{mask};"


def transpile_vp(path: Path) -> Tuple[str, List[str]]:
    lines = _strip_comments(_decode_shader_text(path))
    temps: set[str] = set()
    used_attrs: set[str] = set()
    used_outs: set[str] = set()
    body: List[str] = []
    unsupported: List[str] = []

    for line in lines:
        if line.startswith(("!!", "END", "OPTION")) or line.endswith(":"):
            continue
        stmt = line.rstrip(";").strip()
        if not stmt:
            continue
        parts = stmt.split(None, 1)
        op = parts[0]
        args = [a.strip() for a in parts[1].split(",")] if len(parts) > 1 else []

        if op == "MOV" and len(args) == 2:
            dst, mask = _translate_vs_dst(args[0], temps, used_outs)
            s0 = _translate_vs_src(args[1], temps, used_attrs)
            body.append(_assign(dst, mask, f"vec4({s0})" if mask != "xyzw" and len(mask) > 1 else s0) if len(mask) != 1 else f"    {dst}.{mask} = vec4({s0}).x;")
        elif op in ("ADD", "SUB", "MUL", "MIN", "MAX", "SGE", "SLT") and len(args) == 3:
            dst, mask = _translate_vs_dst(args[0], temps, used_outs)
            s0 = f"vec4({_translate_vs_src(args[1], temps, used_attrs)})"
            s1 = f"vec4({_translate_vs_src(args[2], temps, used_attrs)})"
            if op == "ADD":
                rhs = f"({s0} + {s1})"
            elif op == "SUB":
                rhs = f"({s0} - {s1})"
            elif op == "MUL":
                rhs = f"({s0} * {s1})"
            elif op == "MIN":
                rhs = f"min({s0}, {s1})"
            elif op == "MAX":
                rhs = f"max({s0}, {s1})"
            elif op == "SGE":
                rhs = f"vec4(greaterThanEqual({s0}, {s1}))"
            else:
                rhs = f"vec4(lessThan({s0}, {s1}))"
            body.append(_assign(dst, mask, rhs))
        elif op == "MAD" and len(args) == 4:
            dst, mask = _translate_vs_dst(args[0], temps, used_outs)
            s0 = f"vec4({_translate_vs_src(args[1], temps, used_attrs)})"
            s1 = f"vec4({_translate_vs_src(args[2], temps, used_attrs)})"
            s2 = f"vec4({_translate_vs_src(args[3], temps, used_attrs)})"
            body.append(_assign(dst, mask, f"({s0} * {s1} + {s2})"))
        elif op == "DP3" and len(args) == 3:
            dst, mask = _translate_vs_dst(args[0], temps, used_outs)
            s0 = f"vec4({_translate_vs_src(args[1], temps, used_attrs)}).xyz"
            s1 = f"vec4({_translate_vs_src(args[2], temps, used_attrs)}).xyz"
            body.append(_assign(dst, mask, f"vec4(dot({s0}, {s1}))"))
        elif op == "DP4" and len(args) == 3:
            dst, mask = _translate_vs_dst(args[0], temps, used_outs)
            s0 = f"vec4({_translate_vs_src(args[1], temps, used_attrs)})"
            s1 = f"vec4({_translate_vs_src(args[2], temps, used_attrs)})"
            body.append(_assign(dst, mask, f"vec4(dot({s0}, {s1}))"))
        elif op in ("RCP", "RSQ", "EXP") and len(args) == 2:
            dst, mask = _translate_vs_dst(args[0], temps, used_outs)
            s0 = f"vec4({_translate_vs_src(args[1], temps, used_attrs)}).x"
            if op == "RCP":
                rhs = f"vec4(1.0 / {s0})"
            elif op == "RSQ":
                rhs = f"vec4(inversesqrt(max({s0}, 1e-12)))"
            else:
                rhs = f"vec4(exp2({s0}))"
            body.append(_assign(dst, mask, rhs))
        elif op == "LIT" and len(args) == 2:
            dst, mask = _translate_vs_dst(args[0], temps, used_outs)
            s0 = f"vec4({_translate_vs_src(args[1], temps, used_attrs)})"
            body.append(f"    {{ vec4 _lit_in = {s0}; float _d = max(_lit_in.x, 0.0); float _s = (_lit_in.x > 0.0 && _lit_in.y > 0.0) ? pow(max(_lit_in.y, 0.0), clamp(_lit_in.w, -128.0, 128.0)) : 0.0; vec4 _lit = vec4(1.0, _d, _s, 1.0); {dst}.{mask} = _lit.{mask}; }}")
        else:
            unsupported.append(op)
            body.append(f"    // UNSUPPORTED VS OP: {stmt}")

    header = [
        "#version 330 core",
        f"// Transpiled from {path.name}",
        "uniform vec4 u_vs_const[256];",
    ]
    for key in sorted(used_attrs):
        attr, loc = _VS_ATTRIB_MAP.get(key, (f"a_v{key}", 0))
        header.append(f"layout(location = {loc}) in vec4 {attr};")
    for key in sorted(used_outs):
        if key != "HPOS":
            header.append(f"out vec4 v_{key.lower()};")
    header.append("void main() {")
    header.append("    vec4 A0 = vec4(0.0);")
    for t in sorted(temps):
        header.append(f"    vec4 {t} = vec4(0.0);")
    if "COL0" in used_outs:
        header.append("    v_col0 = vec4(1.0);")
    header.extend(body)
    header.append("}")
    return "\n".join(header) + "\n", unsupported


def _translate_fs_src(token: str, params: Dict[str, str], temps: set[str], used_ins: set[str]) -> str:
    token = token.strip()
    neg = False
    if token.startswith("-"):
        neg = True
        token = token[1:].strip()
    base, swiz = _split_mask_and_swizzle(token)

    if base in params:
        expr = params[base]
    elif base.startswith("c[") and base.endswith("]"):
        expr = f"u_fs_const[{base[2:-1].strip()}]"
    elif base.startswith("program.local[") and base.endswith("]"):
        expr = f"u_fs_const[{base[14:-1].strip()}]"
    elif base.startswith("program.env[") and base.endswith("]"):
        expr = f"u_fs_env[{base[12:-1].strip()}]"
    elif base.startswith("fragment.texcoord[") and base.endswith("]"):
        idx = base[18:-1].strip()
        used_ins.add(f"TEX{idx}")
        expr = f"v_tex{idx}"
    elif base == "fragment.color" or base == "fragment.color.primary":
        used_ins.add("COL0")
        expr = "v_col0"
    elif base == "fragment.color.secondary":
        used_ins.add("COL1")
        expr = "v_col1"
    elif base.startswith("f[") and base.endswith("]"):
        key = base[2:-1].strip()
        used_ins.add(key)
        expr = f"v_{key.lower()}"
    elif re.match(r"^[RHC]\d+$", base):
        temps.add(base)
        expr = base
    else:
        expr = base

    if swiz:
        expr = f"({expr}).{swiz}"
    else:
        expr = f"({expr})"
    return f"(-{expr})" if neg else expr


def _translate_fs_dst(token: str, temps: set[str]) -> Tuple[str, str]:
    token = token.strip()
    base, mask = _split_mask_and_swizzle(token)
    if base in ("result.color", "o[COLR]"):
        return "frag_color", (mask or "xyzw")
    temps.add(base)
    return base, (mask or "xyzw")


def transpile_fp(path: Path) -> Tuple[str, List[str]]:
    lines = _strip_comments(_decode_shader_text(path))
    params: Dict[str, str] = {}
    temps: set[str] = set()
    used_ins: set[str] = set()
    used_tex: set[str] = set()
    body: List[str] = []
    unsupported: List[str] = []

    for line in lines:
        if line.startswith(("!!", "OPTION", "END")):
            continue
        stmt = line.rstrip(";").strip()
        if not stmt:
            continue
        parts_kw = stmt.split(None, 1)
        kw = parts_kw[0]
        rest = parts_kw[1] if len(parts_kw) > 1 else ""
        if kw == "TEMP":
            for t in rest.split(","):
                t = t.strip()
                if t:
                    temps.add(t)
            continue
        if kw in ("PARAM", "DECLARE"):
            if "=" in rest:
                lhs, rhs = rest.split("=", 1)
                lhs = lhs.strip()
                rhs = rhs.strip().strip("{}").strip()
                if "[" in lhs and "program.local" in rhs:
                    # Array alias c[24] = program.local[0..23]
                    arr_name = lhs.split("[", 1)[0].strip()
                    params[arr_name] = "u_fs_const"
                elif "," in rhs:
                    vals = [v.strip() for v in rhs.split(",")]
                    while len(vals) < 4:
                        vals.append(vals[-1])
                    params[lhs] = f"vec4({', '.join(vals[:4])})"
                elif "program.local[" in rhs:
                    idx = rhs.split("[", 1)[1].rstrip("]")
                    params[lhs] = f"u_fs_const[{idx}]"
            continue

        parts = stmt.split(None, 1)
        op = parts[0]
        args = [a.strip() for a in parts[1].split(",")] if len(parts) > 1 else []
        sat = op.endswith("_SAT")
        base_op = op[:-4] if sat else op
        if base_op.endswith("R") and base_op in ("MOVR", "MULR", "ADDR", "SUBR", "MADR"):
            base_op = base_op[:-1]

        def maybe_sat(expr: str) -> str:
            return f"clamp({expr}, 0.0, 1.0)" if sat else expr

        if base_op == "MOV" and len(args) == 2:
            dst, mask = _translate_fs_dst(args[0], temps)
            s0 = _translate_fs_src(args[1], params, temps, used_ins)
            body.append(_assign(dst, mask, maybe_sat(f"vec4({s0})")))
        elif base_op in ("ADD", "SUB", "MUL") and len(args) == 3:
            dst, mask = _translate_fs_dst(args[0], temps)
            s0 = f"vec4({_translate_fs_src(args[1], params, temps, used_ins)})"
            s1 = f"vec4({_translate_fs_src(args[2], params, temps, used_ins)})"
            sym = {"ADD": "+", "SUB": "-", "MUL": "*"}[base_op]
            body.append(_assign(dst, mask, maybe_sat(f"({s0} {sym} {s1})")))
        elif base_op == "MAD" and len(args) == 4:
            dst, mask = _translate_fs_dst(args[0], temps)
            s0 = f"vec4({_translate_fs_src(args[1], params, temps, used_ins)})"
            s1 = f"vec4({_translate_fs_src(args[2], params, temps, used_ins)})"
            s2 = f"vec4({_translate_fs_src(args[3], params, temps, used_ins)})"
            body.append(_assign(dst, mask, maybe_sat(f"({s0} * {s1} + {s2})")))
        elif base_op == "DP3" and len(args) == 3:
            dst, mask = _translate_fs_dst(args[0], temps)
            s0 = f"vec4({_translate_fs_src(args[1], params, temps, used_ins)}).xyz"
            s1 = f"vec4({_translate_fs_src(args[2], params, temps, used_ins)}).xyz"
            body.append(_assign(dst, mask, maybe_sat(f"vec4(dot({s0}, {s1}))")))
        elif base_op == "CMP" and len(args) == 4:
            dst, mask = _translate_fs_dst(args[0], temps)
            s0 = f"vec4({_translate_fs_src(args[1], params, temps, used_ins)})"
            s1 = f"vec4({_translate_fs_src(args[2], params, temps, used_ins)})"
            s2 = f"vec4({_translate_fs_src(args[3], params, temps, used_ins)})"
            body.append(_assign(dst, mask, maybe_sat(f"mix({s2}, {s1}, greaterThanEqual({s0}, vec4(0.0)))")))
        elif base_op == "TEX" and len(args) >= 3:
            dst, mask = _translate_fs_dst(args[0], temps)
            coord = f"vec4({_translate_fs_src(args[1], params, temps, used_ins)}).xy"
            tex_tok = args[2]
            m_idx = re.search(r"(\d+)", tex_tok)
            tidx = m_idx.group(1) if m_idx else "0"
            used_tex.add(tidx)
            body.append(_assign(dst, mask, maybe_sat(f"texture(u_tex{tidx}, {coord})")))
        else:
            unsupported.append(op)
            body.append(f"    // UNSUPPORTED FS OP: {stmt}")

    header = [
        "#version 330 core",
        f"// Transpiled from {path.name}",
        "uniform vec4 u_fs_const[32];",
        "uniform vec4 u_fs_env[16];",
    ]
    for tidx in sorted(used_tex):
        header.append(f"uniform sampler2D u_tex{tidx};")
    for key in sorted(used_ins):
        header.append(f"in vec4 v_{key.lower()};")
    header.append("out vec4 frag_color;")
    header.append("void main() {")
    for t in sorted(temps):
        header.append(f"    vec4 {t} = vec4(0.0);")
    header.extend(body)
    header.append("}")
    return "\n".join(header) + "\n", unsupported


def main() -> int:
    parser = argparse.ArgumentParser(description="Transpile VP2.0/ARBfp1.0 shaders to GLSL 330")
    parser.add_argument("--verify", action="store_true")
    args = parser.parse_args()

    vs_out = OUT_SHADERS / "vs"
    fs_out = OUT_SHADERS / "fs"
    vs_out.mkdir(parents=True, exist_ok=True)
    fs_out.mkdir(parents=True, exist_ok=True)

    vp_files = sorted((SRC_SHADERS / "vs").glob("*.vp"))
    fp_files = sorted((SRC_SHADERS / "fs").glob("*.fp"))

    bad_vs: List[tuple[str, List[str]]] = []
    bad_fs: List[tuple[str, List[str]]] = []

    for p in vp_files:
        glsl, unsup = transpile_vp(p)
        (vs_out / f"{p.stem}.glsl").write_text(glsl, encoding="utf-8")
        if unsup:
            bad_vs.append((p.name, unsup))

    for p in fp_files:
        glsl, unsup = transpile_fp(p)
        (fs_out / f"{p.stem}.glsl").write_text(glsl, encoding="utf-8")
        if unsup:
            bad_fs.append((p.name, unsup))

    print(f"Shader Transpiler Summary:")
    print(f"  Vertex programs (.vp)   : {len(vp_files)} transpiled, {len(bad_vs)} with unsupported ops")
    print(f"  Fragment programs (.fp) : {len(fp_files)} transpiled, {len(bad_fs)} with unsupported ops")
    if bad_vs or bad_fs:
        print("  Errors:", bad_vs[:5], bad_fs[:5], file=sys.stderr)
        if args.verify:
            return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
