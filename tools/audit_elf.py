"""Audit the imported Jennifer ELF binary and emit generated/audit_report.json."""

from __future__ import annotations

import json
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile
import capstone


PROJECT_ROOT = Path(__file__).resolve().parent.parent
DEFAULT_ELF = PROJECT_ROOT / "private" / "assets" / "Jennifer" / "Jennifer"
OUT_REPORT = PROJECT_ROOT / "generated" / "audit_report.json"


def audit_elf(elf_path: Path) -> dict:
    with elf_path.open("rb") as f:
        elf = ELFFile(f)

        segments = []
        for seg in elf.iter_segments():
            if seg["p_type"] == "PT_LOAD":
                segments.append({
                    "vaddr": hex(seg["p_vaddr"]),
                    "filesz": seg["p_filesz"],
                    "memsz": seg["p_memsz"],
                    "offset": hex(seg["p_offset"]),
                    "flags": seg["p_flags"],
                })

        sections = {}
        for sec in elf.iter_sections():
            if sec.name:
                sections[sec.name] = {
                    "type": sec["sh_type"],
                    "addr": hex(sec["sh_addr"]),
                    "size": sec["sh_size"],
                    "offset": hex(sec["sh_offset"]),
                }

        dynsym = elf.get_section_by_name(".dynsym")
        rel_plt = elf.get_section_by_name(".rel.plt")
        plt_sec = elf.get_section_by_name(".plt")
        plt_base = plt_sec["sh_addr"] if plt_sec else 0

        plt_imports = []
        for idx, rel in enumerate(rel_plt.iter_relocations()):
            sym = dynsym.get_symbol(rel["r_info_sym"])
            plt_imports.append({
                "index": idx,
                "plt_va": hex(plt_base + 16 * (idx + 1)),
                "got_va": hex(rel["r_offset"]),
                "name": sym.name,
            })

        rel_dyn = elf.get_section_by_name(".rel.dyn")
        dyn_relocs = []
        for rel in rel_dyn.iter_relocations():
            sym = dynsym.get_symbol(rel["r_info_sym"])
            dyn_relocs.append({
                "offset": hex(rel["r_offset"]),
                "type": rel["r_info_type"],
                "name": sym.name,
                "sym_size": sym["st_size"],
            })

        symtab = elf.get_section_by_name(".symtab")
        text_sec = elf.get_section_by_name(".text")
        psfd_sec = elf.get_section_by_name("PSFD00")
        text_lo, text_hi = text_sec["sh_addr"], text_sec["sh_addr"] + text_sec["sh_size"]
        psfd_lo, psfd_hi = psfd_sec["sh_addr"], psfd_sec["sh_addr"] + psfd_sec["sh_size"]

        all_funcs = []
        zero_size_syms = []
        for sym in symtab.iter_symbols():
            st_type = sym["st_info"]["type"]
            val = sym["st_value"]
            sz = sym["st_size"]
            if not (text_lo <= val < text_hi or psfd_lo <= val < psfd_hi):
                continue
            if st_type == "STT_FUNC" and sz > 0:
                all_funcs.append((val, sz, sym.name))
            elif st_type in ("STT_FUNC", "STT_NOTYPE") and sz == 0 and sym.name:
                zero_size_syms.append((val, sym.name, st_type))

        # Check .plt disassembly stride to verify plt_va formula
        md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
        plt_sample = []
        if plt_sec:
            for ins in md.disasm(plt_sec.data()[:48], plt_base):
                plt_sample.append(f"{hex(ins.address)}: {ins.mnemonic} {ins.op_str}")

        # Inspect .ctors
        ctors_sec = elf.get_section_by_name(".ctors")
        ctors = []
        if ctors_sec:
            cdata = ctors_sec.data()
            for off in range(0, len(cdata), 4):
                ptr = int.from_bytes(cdata[off:off+4], "little")
                if ptr not in (0, 0xFFFFFFFF):
                    ctors.append(hex(ptr))

        # Inspect .dtors
        dtors_sec = elf.get_section_by_name(".dtors")
        dtors = []
        if dtors_sec:
            ddata = dtors_sec.data()
            for off in range(0, len(ddata), 4):
                ptr = int.from_bytes(ddata[off:off+4], "little")
                if ptr not in (0, 0xFFFFFFFF):
                    dtors.append(hex(ptr))

        am_funcs = sorted(
            [{"va": hex(v), "size": s, "name": n} for v, s, n in all_funcs if n.startswith("am")],
            key=lambda x: x["name"],
        )

        return {
            "entry": hex(elf.header["e_entry"]),
            "segments": segments,
            "sections": sections,
            "plt_sample": plt_sample,
            "plt_imports_count": len(plt_imports),
            "plt_imports": plt_imports,
            "dyn_relocs": dyn_relocs,
            "stt_func_count": len(all_funcs),
            "zero_size_code_syms": [{"va": hex(v), "name": n, "type": t} for v, n, t in zero_size_syms],
            "ctors": ctors,
            "dtors": dtors,
            "am_funcs_count": len(am_funcs),
            "am_funcs": am_funcs,
        }


def main() -> int:
    elf_path = Path(sys.argv[1]) if len(sys.argv) > 1 else DEFAULT_ELF
    if not elf_path.is_file():
        print(f"ERROR: ELF not found at {elf_path}", file=sys.stderr)
        return 1

    report = audit_elf(elf_path)
    OUT_REPORT.parent.mkdir(parents=True, exist_ok=True)
    OUT_REPORT.write_text(json.dumps(report, indent=2), encoding="utf-8")

    print(f"ELF Audit written to {OUT_REPORT}")
    print(f"  Entry      : {report['entry']}")
    print(f"  STT_FUNC   : {report['stt_func_count']} (zero-size code syms: {len(report['zero_size_code_syms'])})")
    print(f"  PLT imports: {report['plt_imports_count']}")
    print(f"  Dyn relocs : {len(report['dyn_relocs'])}")
    print(f"  .ctors     : {len(report['ctors'])} entries")
    print(f"  am* funcs  : {report['am_funcs_count']}")
    print("  .plt head  :")
    for line in report["plt_sample"][:8]:
        print("   ", line)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
