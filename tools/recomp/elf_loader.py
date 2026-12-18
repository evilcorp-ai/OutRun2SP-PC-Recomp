"""ELF32 loader, symbol/function collector, PLT resolver, and metadata extractor for Jennifer."""

from __future__ import annotations

from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from elftools.elf.elffile import ELFFile


@dataclass
class FunctionDef:
    va: int
    size: int
    name: str
    section: str
    data: bytes
    aliases: List[str] = field(default_factory=list)
    is_synthetic: bool = False


@dataclass
class PltImport:
    index: int
    plt_va: int
    got_va: int
    name: str
    c_name: str


@dataclass
class DynReloc:
    offset: int
    rel_type: int
    name: str
    sym_size: int


@dataclass
class LoadSegment:
    vaddr: int
    filesz: int
    memsz: int
    offset: int
    flags: int


@dataclass
class ElfImage:
    path: Path
    entry: int
    segments: List[LoadSegment]
    functions: List[FunctionDef]
    func_by_va: Dict[int, FunctionDef]
    plt_imports: List[PltImport]
    plt_by_va: Dict[int, PltImport]
    dyn_relocs: List[DynReloc]
    ctors: List[int]
    dtors: List[int]
    main_va: Optional[int]
    rodata_range: Tuple[int, int]
    rodata_bytes: bytes


def sanitize_c_ident(name: str) -> str:
    out = []
    for ch in name:
        if ch.isalnum() or ch == "_":
            out.append(ch)
        else:
            out.append("_")
    s = "".join(out)
    if not s or s[0].isdigit():
        s = "_" + s
    return s


def _is_padding_bytes(chunk: bytes) -> bool:
    return all(b in (0x90, 0x00, 0xCC) for b in chunk)


def load_elf_image(elf_path: Path) -> ElfImage:
    raw = elf_path.read_bytes()
    with elf_path.open("rb") as f:
        elf = ELFFile(f)
        entry = int(elf.header["e_entry"])

        segments: List[LoadSegment] = []
        for seg in elf.iter_segments():
            if seg["p_type"] == "PT_LOAD":
                segments.append(
                    LoadSegment(
                        vaddr=int(seg["p_vaddr"]),
                        filesz=int(seg["p_filesz"]),
                        memsz=int(seg["p_memsz"]),
                        offset=int(seg["p_offset"]),
                        flags=int(seg["p_flags"]),
                    )
                )

        # Parse .plt and .rel.plt
        dynsym = elf.get_section_by_name(".dynsym")
        rel_plt = elf.get_section_by_name(".rel.plt")
        plt_sec = elf.get_section_by_name(".plt")
        plt_base = int(plt_sec["sh_addr"]) if plt_sec else 0

        plt_imports: List[PltImport] = []
        plt_by_va: Dict[int, PltImport] = {}
        seen_c_names: Dict[str, int] = {}
        for idx, rel in enumerate(rel_plt.iter_relocations()):
            sym = dynsym.get_symbol(rel["r_info_sym"])
            plt_va = plt_base + 16 * (idx + 1)
            base_c = sanitize_c_ident(sym.name)
            cnt = seen_c_names.get(base_c, 0)
            seen_c_names[base_c] = cnt + 1
            c_name = f"plt_{base_c}" if cnt == 0 else f"plt_{base_c}_{cnt}"
            imp = PltImport(
                index=idx,
                plt_va=plt_va,
                got_va=int(rel["r_offset"]),
                name=sym.name,
                c_name=c_name,
            )
            plt_imports.append(imp)
            plt_by_va[plt_va] = imp

        # Parse .rel.dyn
        rel_dyn = elf.get_section_by_name(".rel.dyn")
        dyn_relocs: List[DynReloc] = []
        for rel in rel_dyn.iter_relocations():
            sym = dynsym.get_symbol(rel["r_info_sym"])
            dyn_relocs.append(
                DynReloc(
                    offset=int(rel["r_offset"]),
                    rel_type=int(rel["r_info_type"]),
                    name=sym.name,
                    sym_size=int(sym["st_size"]),
                )
            )

        # Parse .ctors and .dtors
        ctors: List[int] = []
        ctors_sec = elf.get_section_by_name(".ctors")
        if ctors_sec:
            cdata = ctors_sec.data()
            for off in range(0, len(cdata), 4):
                ptr = int.from_bytes(cdata[off : off + 4], "little")
                if ptr not in (0, 0xFFFFFFFF):
                    ctors.append(ptr)

        dtors: List[int] = []
        dtors_sec = elf.get_section_by_name(".dtors")
        if dtors_sec:
            ddata = dtors_sec.data()
            for off in range(0, len(ddata), 4):
                ptr = int.from_bytes(ddata[off : off + 4], "little")
                if ptr not in (0, 0xFFFFFFFF):
                    dtors.append(ptr)

        # Code sections
        code_sections: List[Tuple[str, int, int, bytes]] = []
        for sec_name in (".init", ".text", "PSFD00", ".fini"):
            sec = elf.get_section_by_name(sec_name)
            if sec and sec["sh_size"] > 0:
                code_sections.append(
                    (sec_name, int(sec["sh_addr"]), int(sec["sh_size"]), sec.data())
                )

        def find_sec(va: int) -> Optional[Tuple[str, int, int, bytes]]:
            for item in code_sections:
                _, lo, sz, _ = item
                if lo <= va < lo + sz:
                    return item
            return None

        # Collect symbols from .symtab
        symtab = elf.get_section_by_name(".symtab")
        by_va: Dict[int, FunctionDef] = {}
        zero_size_by_va: Dict[int, List[str]] = {}
        main_va: Optional[int] = None

        for sym in symtab.iter_symbols():
            val = int(sym["st_value"])
            sz = int(sym["st_size"])
            st_type = sym["st_info"]["type"]
            name = sym.name or f"sub_{val:08x}"
            if name == "main":
                main_va = val

            sec_info = find_sec(val)
            if not sec_info:
                continue
            sec_name, sec_lo, sec_sz, sec_bytes = sec_info

            if st_type == "STT_FUNC" and sz > 0:
                off = val - sec_lo
                if val in by_va:
                    if name not in by_va[val].aliases and name != by_va[val].name:
                        by_va[val].aliases.append(name)
                    # Prefer global/non-compiler-internal name if longer/meaningful
                    if by_va[val].name.startswith("__tcf") and not name.startswith("__tcf"):
                        by_va[val].aliases.append(by_va[val].name)
                        by_va[val].name = name
                else:
                    by_va[val] = FunctionDef(
                        va=val,
                        size=sz,
                        name=name,
                        section=sec_name,
                        data=sec_bytes[off : off + sz],
                    )
            elif st_type in ("STT_FUNC", "STT_NOTYPE") and sz == 0 and sym.name:
                zero_size_by_va.setdefault(val, []).append(sym.name)

        # Register .init and .fini if not already in by_va
        for sec_name in (".init", ".fini"):
            sec = elf.get_section_by_name(sec_name)
            if sec and sec["sh_size"] > 0:
                va = int(sec["sh_addr"])
                if va not in by_va:
                    by_va[va] = FunctionDef(
                        va=va,
                        size=int(sec["sh_size"]),
                        name=f"_{sec_name[1:]}",
                        section=sec_name,
                        data=sec.data(),
                        is_synthetic=True,
                    )

        # Resolve zero-size code symbols (like _start, call_gmon_start, __do_global_dtors_aux, frame_dummy, __do_global_ctors_aux)
        # Sort all known boundary addresses per section
        for sec_name, sec_lo, sec_sz, sec_bytes in code_sections:
            sec_hi = sec_lo + sec_sz
            known_starts = sorted(
                [va for va, fn in by_va.items() if sec_lo <= va < sec_hi]
                + [va for va in zero_size_by_va if sec_lo <= va < sec_hi]
            )
            # Deduplicate
            known_starts = sorted(set(known_starts))
            for idx, va in enumerate(known_starts):
                if va in by_va:
                    continue
                next_va = known_starts[idx + 1] if idx + 1 < len(known_starts) else sec_hi
                span = max(0, next_va - va)
                if span == 0:
                    continue
                off = va - sec_lo
                chunk = sec_bytes[off : off + span]
                # Trim trailing padding bytes (0x90/0x00/0xCC)
                while len(chunk) > 0 and chunk[-1] in (0x90, 0x00, 0xCC):
                    # Keep single-byte NOP/CC only if empty? No, strip trailing alignment padding
                    if len(chunk) >= 1 and _is_padding_bytes(chunk[-1:]):
                        chunk = chunk[:-1]
                    else:
                        break
                if len(chunk) == 0 or _is_padding_bytes(chunk):
                    continue
                names = zero_size_by_va[va]
                by_va[va] = FunctionDef(
                    va=va,
                    size=len(chunk),
                    name=names[0],
                    section=sec_name,
                    data=chunk,
                    aliases=names[1:],
                    is_synthetic=True,
                )

            # Check for any remaining non-padding gaps
            covered = bytearray(sec_sz)
            for fn in by_va.values():
                if sec_lo <= fn.va < sec_hi:
                    rel_off = fn.va - sec_lo
                    for k in range(rel_off, min(sec_sz, rel_off + fn.size)):
                        covered[k] = 1
            i = 0
            while i < sec_sz:
                if covered[i] == 0:
                    j = i
                    while j < sec_sz and covered[j] == 0:
                        j += 1
                    chunk = sec_bytes[i:j]
                    if not _is_padding_bytes(chunk):
                        va = sec_lo + i
                        by_va[va] = FunctionDef(
                            va=va,
                            size=j - i,
                            name=f"sub_{va:08x}",
                            section=sec_name,
                            data=chunk,
                            is_synthetic=True,
                        )
                    i = j
                else:
                    i += 1

        functions = sorted(by_va.values(), key=lambda fn: fn.va)
        ro_sec = elf.get_section_by_name(".rodata")
        ro_range = (int(ro_sec["sh_addr"]), int(ro_sec["sh_addr"]) + int(ro_sec["sh_size"])) if ro_sec else (0, 0)
        ro_bytes = ro_sec.data() if ro_sec else b""

        return ElfImage(
            path=elf_path,
            entry=entry,
            segments=segments,
            functions=functions,
            func_by_va=by_va,
            plt_imports=plt_imports,
            plt_by_va=plt_by_va,
            dyn_relocs=dyn_relocs,
            ctors=ctors,
            dtors=dtors,
            main_va=main_va,
            rodata_range=ro_range,
            rodata_bytes=ro_bytes,
        )
