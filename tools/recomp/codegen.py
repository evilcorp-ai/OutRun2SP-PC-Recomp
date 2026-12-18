"""Generates sharded C11 sources, dispatch tables, PLT thunks, and image metadata."""

from __future__ import annotations

import argparse
import sys
import tomllib
from pathlib import Path
from typing import Dict, List

import capstone

# Ensure project root is importable when invoked as python tools/recomp/codegen.py
PROJECT_ROOT = Path(__file__).resolve().parent.parent.parent
if str(PROJECT_ROOT) not in sys.path:
    sys.path.insert(0, str(PROJECT_ROOT))

from tools.recomp.elf_loader import ElfImage, FunctionDef, load_elf_image
from tools.recomp.lifter import FunctionLifter


def load_manifest(path: Path) -> dict:
    with path.open("rb") as f:
        return tomllib.load(f)


def write_if_changed(path: Path, content: str) -> bool:
    if path.is_file():
        try:
            if path.read_text(encoding="utf-8") == content:
                return False
        except OSError:
            pass
    path.write_text(content, encoding="utf-8")
    return True


def write_recomp_decls(out_dir: Path, image: ElfImage, hook_names: List[str]) -> None:
    decls_path = out_dir / "recomp_decls.h"
    if decls_path.is_file():
        try:
            existing = decls_path.read_text(encoding="utf-8")
            last_fn = f"void fn_{image.functions[-1].va:08x}(RecompContext* ctx);" if image.functions else ""
            if (not last_fn or last_fn in existing) and f"void {image.plt_imports[-1].c_name}(RecompContext* ctx);" in existing:
                return
        except OSError:
            pass
    lines = [
        "#pragma once",
        '#include "recomp/cpu_state.h"',
        "",
        "#ifdef __cplusplus",
        'extern "C" {',
        "#endif",
        "",
        "/* Recompiled guest functions */",
    ]
    for fn in image.functions:
        lines.append(f"void fn_{fn.va:08x}(RecompContext* ctx);")
    lines.append("")
    lines.append("/* PLT dynamic import thunks */")
    for imp in image.plt_imports:
        lines.append(f"void {imp.c_name}(RecompContext* ctx);")
    lines.extend(["", "#ifdef __cplusplus", "}", "#endif", ""])
    write_if_changed(decls_path, "\n".join(lines))


def write_image_meta(out_dir: Path, image: ElfImage) -> None:
    lines = [
        "#pragma once",
        "#include <stdint.h>",
        "",
        f"#define JENNIFER_ENTRY_VA 0x{image.entry:08x}u",
        f"#define JENNIFER_MAIN_VA  0x{(image.main_va or image.entry):08x}u",
        f"#define JENNIFER_SEG_COUNT {len(image.segments)}",
        f"#define JENNIFER_CTOR_COUNT {len(image.ctors)}",
        f"#define JENNIFER_RELOC_COUNT {len(image.dyn_relocs)}",
        "",
        "typedef struct JenniferSegmentDesc {",
        "    uint32_t vaddr;",
        "    uint32_t filesz;",
        "    uint32_t memsz;",
        "    uint32_t offset;",
        "    uint32_t flags;",
        "} JenniferSegmentDesc;",
        "",
        "typedef struct JenniferDynRelocDesc {",
        "    uint32_t offset;",
        "    uint32_t type;",
        "    uint32_t sym_size;",
        "    const char* name;",
        "} JenniferDynRelocDesc;",
        "",
        "static const JenniferSegmentDesc kJenniferSegments[JENNIFER_SEG_COUNT] = {",
    ]
    for seg in image.segments:
        lines.append(
            f"    {{ 0x{seg.vaddr:08x}u, 0x{seg.filesz:08x}u, 0x{seg.memsz:08x}u, 0x{seg.offset:08x}u, 0x{seg.flags:x}u }},"
        )
    lines.append("};")
    lines.append("")
    lines.append(f"static const uint32_t kJenniferCtors[{max(1, len(image.ctors))}] = {{")
    if image.ctors:
        for va in image.ctors:
            lines.append(f"    0x{va:08x}u,")
    else:
        lines.append("    0u,")
    lines.append("};")
    lines.append("")
    lines.append(f"static const JenniferDynRelocDesc kJenniferDynRelocs[{max(1, len(image.dyn_relocs))}] = {{")
    for rel in image.dyn_relocs:
        escaped = rel.name.replace("\\", "\\\\").replace('"', '\\"')
        lines.append(f'    {{ 0x{rel.offset:08x}u, {rel.rel_type}u, {rel.sym_size}u, "{escaped}" }},')
    lines.append("};")
    lines.append("")
    write_if_changed(out_dir / "image_meta.h", "\n".join(lines))


def write_plt_thunks(out_dir: Path, image: ElfImage) -> None:
    lines = [
        '#include "recomp_decls.h"',
        '#include "runtime/plt_dispatch.h"',
        "",
    ]
    for imp in image.plt_imports:
        escaped = imp.name.replace("\\", "\\\\").replace('"', '\\"')
        lines.append(f"void {imp.c_name}(RecompContext* ctx) {{")
        lines.append(f'    recomp_plt_call(ctx, "{escaped}");')
        lines.append("}")
        lines.append("")
    write_if_changed(out_dir / "plt_thunks.c", "\n".join(lines))


def write_dispatch_table(out_dir: Path, image: ElfImage) -> None:
    entries: List[tuple[int, str, str]] = []
    for fn in image.functions:
        entries.append((fn.va, f"fn_{fn.va:08x}", fn.name))
    for imp in image.plt_imports:
        entries.append((imp.plt_va, imp.c_name, f"PLT:{imp.name}"))
    entries.sort(key=lambda x: x[0])

    lines = [
        '#include "recomp_decls.h"',
        '#include "recomp/dispatch.h"',
        "",
        "const RecompDispatchEntry kRecompDispatchTable[] = {",
    ]
    for va, cname, sym in entries:
        escaped = sym.replace("\\", "\\\\").replace('"', '\\"')
        lines.append(f'    {{ 0x{va:08x}u, {cname}, "{escaped}" }},')
    lines.append("};")
    lines.append(f"const size_t kRecompDispatchCount = {len(entries)}u;")
    lines.append("")
    write_if_changed(out_dir / "dispatch_table.c", "\n".join(lines))


def generate(manifest_path: Path, verify: bool = False) -> int:
    manifest = load_manifest(manifest_path)
    proj = manifest["project"]
    elf_path = PROJECT_ROOT / proj["elf_path"]
    out_dir = PROJECT_ROOT / proj["out_directory"]
    shard_size = int(proj.get("functions_per_shard", 90))
    hooks: Dict[str, str] = manifest.get("hooks", {}).get("override", {})

    if not elf_path.is_file():
        print(f"ERROR: ELF binary not found at {elf_path}", file=sys.stderr)
        return 1

    out_dir.mkdir(parents=True, exist_ok=True)

    image = load_elf_image(elf_path)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    md.detail = True
    lifter = FunctionLifter(image, md)

    shard_files: List[str] = ["generated/plt_thunks.c", "generated/dispatch_table.c"]
    hooked_count = 0
    shards_written = 0
    num_shards = (len(image.functions) + shard_size - 1) // shard_size

    # Remove only stale shard files beyond current num_shards
    for old in out_dir.glob("recomp_*.c"):
        stem = old.stem
        if stem.startswith("recomp_") and stem[7:].isdigit():
            if int(stem[7:]) >= num_shards:
                old.unlink()

    for shard_idx in range(0, len(image.functions), shard_size):
        chunk = image.functions[shard_idx : shard_idx + shard_size]
        shard_num = shard_idx // shard_size
        fname = f"recomp_{shard_num:03d}.c"
        shard_files.append(f"generated/{fname}")

        shard_hooks = sorted({hooks[fn.name] for fn in chunk if fn.name in hooks})
        parts = [
            '#include "recomp_decls.h"',
            '#include "recomp/mem.h"',
            "#include <math.h>",
        ]
        for h in shard_hooks:
            parts.append(f"extern void {h}(RecompContext* ctx);")
        parts.append("")
        for fn in chunk:
            hook_name = hooks.get(fn.name)
            if hook_name:
                hooked_count += 1
            parts.append(lifter.lift_function(fn, hook_name=hook_name))
        if write_if_changed(out_dir / fname, "\n".join(parts)):
            shards_written += 1

    write_recomp_decls(out_dir, image, list(hooks.values()))
    write_image_meta(out_dir, image)
    write_plt_thunks(out_dir, image)
    write_dispatch_table(out_dir, image)

    cmake_lines = ["set(RECOMP_GENERATED_SOURCES"]
    for sf in shard_files:
        cmake_lines.append(f'    "${{CMAKE_CURRENT_SOURCE_DIR}}/{sf}"')
    cmake_lines.append(")")
    write_if_changed(out_dir / "sources.cmake", "\n".join(cmake_lines) + "\n")

    print(f"Static Recompiler Codegen Summary:")
    print(f"  Functions lifted : {len(image.functions)} ({hooked_count} manifest-hooked)")
    print(f"  Instructions     : {lifter.total_insns}")
    print(f"  PLT thunks       : {len(image.plt_imports)}")
    print(f"  C shards total   : {len(shard_files) - 2} (updated: {shards_written})")
    print(f"  Unsupported ops  : {len(lifter.unsupported)}")
    if lifter.unsupported:
        print("  First unsupported:", sorted(lifter.unsupported)[:10], file=sys.stderr)
        if verify:
            return 2
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Generate static recomp C sources for OutRun 2 SP SDX")
    parser.add_argument("--manifest", default=str(PROJECT_ROOT / "outrun2sp_manifest.toml"))
    parser.add_argument("--verify", action="store_true", help="Fail if any unsupported x86 instructions remain")
    args = parser.parse_args()
    return generate(Path(args.manifest), verify=args.verify)


if __name__ == "__main__":
    raise SystemExit(main())
