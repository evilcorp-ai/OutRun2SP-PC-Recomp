"""Legal asset importer for OutRun 2 SP SDX (Sega Lindbergh Yellow).

Reads from a user-supplied local dump without modifying the source directory.
Validates the 32-bit x86 ELF binary 'Jennifer', copies small binaries/configs/shaders
into private/assets/, and records original data directory paths in private/game_paths.json.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile


PROJECT_ROOT = Path(__file__).resolve().parent.parent
PRIVATE_DIR = PROJECT_ROOT / "private"
ASSETS_DIR = PRIVATE_DIR / "assets" / "Jennifer"
SHADERS_DIR = PRIVATE_DIR / "assets" / "shader"


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def resolve_jennifer_root(source: Path) -> Path:
    """Locate the directory containing 'Jennifer' and 'shader/' inside source."""
    candidates = [
        source / "or2g" / "disk0" / "Jennifer",
        source / "disk0" / "Jennifer",
        source / "Jennifer",
        source,
    ]
    for cand in candidates:
        if (cand / "Jennifer").is_file():
            return cand
    raise FileNotFoundError(
        f"Could not find 'or2g/disk0/Jennifer/Jennifer' (or direct 'Jennifer') under: {source}"
    )


def validate_jennifer_elf(elf_path: Path) -> dict:
    with elf_path.open("rb") as f:
        elf = ELFFile(f)
        if elf.elfclass != 32 or elf.get_machine_arch() != "x86" or elf.header["e_type"] != "ET_EXEC":
            raise ValueError(
                f"Unexpected ELF format: class={elf.elfclass}, arch={elf.get_machine_arch()}, type={elf.header['e_type']}"
            )
        sections = [s.name for s in elf.iter_sections() if s.name]
        for required in (".text", ".symtab", ".dynsym", ".rel.plt", ".plt"):
            if required not in sections:
                raise ValueError(f"Expected section '{required}' missing from {elf_path}")
        return {
            "entry": hex(elf.header["e_entry"]),
            "sections": len(sections),
            "size_bytes": elf_path.stat().st_size,
            "sha256": sha256_file(elf_path),
        }


def copy_if_changed(src: Path, dst: Path) -> bool:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.is_file() and dst.stat().st_size == src.stat().st_size:
        return False
    shutil.copy2(src, dst)
    return True


def import_game(source: Path) -> None:
    jennifer_dir = resolve_jennifer_root(source)
    disk0_dir = jennifer_dir.parent
    elf_src = jennifer_dir / "Jennifer"
    elf_info = validate_jennifer_elf(elf_src)

    ASSETS_DIR.mkdir(parents=True, exist_ok=True)

    small_files = [
        "Jennifer",
        "Jennifer_patched",
        "Jenniferrc",
        "game",
        "frontend",
        "frontend.env",
        "vs_table.txt",
        "ppctf.asm",
        "ppctf.cg",
        "pppf.cg",
        "pppv.asm",
        "pppv.cg",
        "texcubef.cg",
        "texcubev.cg",
    ]
    copied = 0
    for name in small_files:
        p = jennifer_dir / name
        if p.is_file():
            if copy_if_changed(p, ASSETS_DIR / name):
                copied += 1

    cg_src = jennifer_dir / "Cg"
    if cg_src.is_dir():
        for p in cg_src.iterdir():
            if p.is_file():
                if copy_if_changed(p, ASSETS_DIR / "Cg" / p.name):
                    copied += 1

    shader_src = jennifer_dir / "shader"
    shader_count = 0
    if shader_src.is_dir():
        for sub in ("vs", "fs"):
            sub_dir = shader_src / sub
            if sub_dir.is_dir():
                for p in sub_dir.iterdir():
                    if p.is_file():
                        copy_if_changed(p, SHADERS_DIR / sub / p.name)
                        shader_count += 1

    paths_meta = {
        "source_root": str(source.resolve()),
        "disk0_root": str(disk0_dir.resolve()),
        "jennifer_root": str(jennifer_dir.resolve()),
        "elf_info": elf_info,
    }
    (PRIVATE_DIR / "game_paths.json").write_text(json.dumps(paths_meta, indent=2), encoding="utf-8")

    print(f"Imported OutRun 2 SP SDX from: {jennifer_dir}")
    print(f"  ELF SHA-256 : {elf_info['sha256']}")
    print(f"  ELF Entry   : {elf_info['entry']} ({elf_info['size_bytes']} bytes)")
    print(f"  Files copied: {copied} core files, {shader_count} shader files")
    print(f"  Metadata    : {PRIVATE_DIR / 'game_paths.json'}")


def main() -> int:
    parser = argparse.ArgumentParser(description="Import OutRun 2 SP SDX assets into private/assets/")
    parser.add_argument("--source", required=True, help="Path to user's OutRun 2 SP SDX dump directory")
    args = parser.parse_args()

    try:
        import_game(Path(args.source))
        return 0
    except Exception as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
