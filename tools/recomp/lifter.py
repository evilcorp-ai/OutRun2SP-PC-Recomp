"""x86-32 -> Portable C11 static lifter for OutRun 2 SP SDX (Jennifer).

Translates every instruction of a FunctionDef into C statements operating on
RecompContext* ctx and the 4 GiB flat guest memory arena.
"""

from __future__ import annotations

from typing import Dict, List, Optional, Set, Tuple
import capstone
from capstone import x86 as cs_x86

from .elf_loader import ElfImage, FunctionDef


_GPR32 = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"}
_GPR16 = {"ax": "eax", "cx": "ecx", "dx": "edx", "bx": "ebx", "sp": "esp", "bp": "ebp", "si": "esi", "di": "edi"}
_GPR8L = {"al": "eax", "cl": "ecx", "dl": "edx", "bl": "ebx"}
_GPR8H = {"ah": "eax", "ch": "ecx", "dh": "edx", "bh": "ebx"}

_COND_MAP = {
    "o": "o", "no": "no",
    "b": "b", "c": "b", "nae": "b",
    "ae": "ae", "nb": "ae", "nc": "ae",
    "e": "e", "z": "e",
    "ne": "ne", "nz": "ne",
    "be": "be", "na": "be",
    "a": "a", "nbe": "a",
    "s": "s", "ns": "ns",
    "p": "p", "pe": "p",
    "np": "np", "po": "np",
    "l": "l", "nge": "l",
    "ge": "ge", "nl": "ge",
    "le": "le", "ng": "le",
    "g": "g", "nle": "g",
}


def _uint_type(bits: int) -> str:
    return {8: "uint8_t", 16: "uint16_t", 32: "uint32_t", 64: "uint64_t"}[bits]


def _sint_type(bits: int) -> str:
    return {8: "int8_t", 16: "int16_t", 32: "int32_t", 64: "int64_t"}[bits]


class FunctionLifter:
    def __init__(self, image: ElfImage, md: capstone.Cs) -> None:
        self.image = image
        self.md = md
        self.unsupported: Set[str] = set()
        self.total_insns = 0

    def _reg_read(self, name: str) -> str:
        if name in _GPR32:
            return f"ctx->{name}"
        if name in _GPR16:
            return f"((uint16_t)(ctx->{_GPR16[name]}))"
        if name in _GPR8L:
            return f"((uint8_t)(ctx->{_GPR8L[name]}))"
        if name in _GPR8H:
            return f"((uint8_t)(ctx->{_GPR8H[name]} >> 8))"
        raise ValueError(f"Unsupported reg read: {name}")

    def _reg_write(self, name: str, val_expr: str) -> str:
        if name in _GPR32:
            return f"ctx->{name} = (uint32_t)({val_expr});"
        if name in _GPR16:
            r32 = _GPR16[name]
            return f"ctx->{r32} = (ctx->{r32} & 0xFFFF0000u) | ((uint32_t)({val_expr}) & 0xFFFFu);"
        if name in _GPR8L:
            r32 = _GPR8L[name]
            return f"ctx->{r32} = (ctx->{r32} & 0xFFFFFF00u) | ((uint32_t)({val_expr}) & 0xFFu);"
        if name in _GPR8H:
            r32 = _GPR8H[name]
            return f"ctx->{r32} = (ctx->{r32} & 0xFFFF00FFu) | (((uint32_t)({val_expr}) & 0xFFu) << 8);"
        raise ValueError(f"Unsupported reg write: {name}")

    def _mem_ea(self, ins: capstone.CsInsn, op) -> str:
        parts: List[str] = []
        if op.mem.base != 0:
            bname = ins.reg_name(op.mem.base)
            parts.append(f"ctx->{bname}")
        if op.mem.index != 0:
            iname = ins.reg_name(op.mem.index)
            if op.mem.scale != 1:
                parts.append(f"(ctx->{iname} * {op.mem.scale}u)")
            else:
                parts.append(f"ctx->{iname}")
        disp = op.mem.disp & 0xFFFFFFFF
        if disp != 0 or not parts:
            parts.append(f"0x{disp:08x}u")
        return "(" + " + ".join(parts) + ")"

    def _op_bits(self, ins: capstone.CsInsn, op) -> int:
        return op.size * 8

    def _read_op(self, ins: capstone.CsInsn, op, bits: Optional[int] = None) -> str:
        b = bits or (op.size * 8)
        if op.type == cs_x86.X86_OP_REG:
            return self._reg_read(ins.reg_name(op.reg))
        if op.type == cs_x86.X86_OP_IMM:
            mask = (1 << b) - 1
            return f"0x{(op.imm & mask):x}u"
        if op.type == cs_x86.X86_OP_MEM:
            ea = self._mem_ea(ins, op)
            return f"MEM_R{b}(ctx, {ea})"
        raise ValueError(f"Unsupported operand type {op.type}")

    def _write_op(self, ins: capstone.CsInsn, op, val_expr: str, bits: Optional[int] = None) -> str:
        b = bits or (op.size * 8)
        if op.type == cs_x86.X86_OP_REG:
            return self._reg_write(ins.reg_name(op.reg), val_expr)
        if op.type == cs_x86.X86_OP_MEM:
            ea = self._mem_ea(ins, op)
            return f"MEM_W{b}(ctx, {ea}, ({_uint_type(b)})({val_expr}));"
        raise ValueError(f"Unsupported dest operand type {op.type}")

    def _read_fpu_src(self, ins: capstone.CsInsn, op) -> str:
        if op.type == cs_x86.X86_OP_REG:
            rname = ins.reg_name(op.reg)
            idx = int(rname[3:-1])  # st(i)
            return f"FPU_ST(ctx, {idx})"
        if op.type == cs_x86.X86_OP_MEM:
            ea = self._mem_ea(ins, op)
            if op.size == 4:
                return f"(double)MEM_RF32(ctx, {ea})"
            if op.size == 8:
                return f"MEM_RF64(ctx, {ea})"
            if op.size == 10:
                return f"recomp_load_f80(ctx, {ea})"
        raise ValueError(f"Unsupported FPU src operand in {ins.mnemonic} {ins.op_str}")

    def _st_idx(self, ins: capstone.CsInsn, op) -> int:
        rname = ins.reg_name(op.reg)
        return int(rname[3:-1])

    def _xmm_idx(self, ins: capstone.CsInsn, op) -> int:
        rname = ins.reg_name(op.reg)
        return int(rname[3:])

    def _mm_idx(self, ins: capstone.CsInsn, op) -> int:
        rname = ins.reg_name(op.reg)
        return int(rname[2:])

    def _read_xmm_f32(self, ins: capstone.CsInsn, op) -> str:
        if op.type == cs_x86.X86_OP_REG:
            return f"ctx->xmm[{self._xmm_idx(ins, op)}].f32[0]"
        ea = self._mem_ea(ins, op)
        return f"MEM_RF32(ctx, {ea})"

    def _read_xmm_f64(self, ins: capstone.CsInsn, op) -> str:
        if op.type == cs_x86.X86_OP_REG:
            return f"ctx->xmm[{self._xmm_idx(ins, op)}].f64[0]"
        ea = self._mem_ea(ins, op)
        return f"MEM_RF64(ctx, {ea})"

    def _read_xmm_128(self, ins: capstone.CsInsn, op) -> str:
        if op.type == cs_x86.X86_OP_REG:
            return f"ctx->xmm[{self._xmm_idx(ins, op)}]"
        ea = self._mem_ea(ins, op)
        return f"recomp_load_xmm(ctx, {ea})"

    def _read_mm_64(self, ins: capstone.CsInsn, op) -> str:
        if op.type == cs_x86.X86_OP_REG:
            return f"ctx->mm[{self._mm_idx(ins, op)}]"
        ea = self._mem_ea(ins, op)
        return f"MEM_R64(ctx, {ea})"

    def _emit_call_target(self, target_va: int, next_va: int, fn: FunctionDef) -> List[str]:
        if target_va == next_va:
            # Classic x86 PIC get_pc: call next_va; pop reg
            return [f"RECOMP_PUSH32(ctx, 0x{next_va:08x}u);"]
        if target_va in self.image.plt_by_va:
            imp = self.image.plt_by_va[target_va]
            return [
                f"RECOMP_PUSH32(ctx, 0x{next_va:08x}u);",
                f"{imp.c_name}(ctx);",
            ]
        if target_va in self.image.func_by_va:
            return [
                f"RECOMP_PUSH32(ctx, 0x{next_va:08x}u);",
                f"fn_{target_va:08x}(ctx);",
            ]
        return [
            f"RECOMP_PUSH32(ctx, 0x{next_va:08x}u);",
            f"recomp_call_indirect(ctx, 0x{target_va:08x}u);",
        ]

    def _emit_tail_target(self, target_va: int) -> List[str]:
        if target_va in self.image.plt_by_va:
            imp = self.image.plt_by_va[target_va]
            return [f"{imp.c_name}(ctx);", "return;"]
        if target_va in self.image.func_by_va:
            return [f"fn_{target_va:08x}(ctx);", "return;"]
        return [f"recomp_tail_indirect(ctx, 0x{target_va:08x}u);", "return;"]

    def lift_function(self, fn: FunctionDef, hook_name: Optional[str] = None) -> str:
        safe_comment = fn.name.replace("*/", "* /")
        if hook_name:
            return (
                f"/* 0x{fn.va:08x} {safe_comment} (manifest hook) */\n"
                f"void fn_{fn.va:08x}(RecompContext* ctx) {{\n"
                f"    {hook_name}(ctx);\n"
                f"}}\n"
            )

        insns = list(self.md.disasm(fn.data, fn.va))
        self.total_insns += len(insns)

        fn_lo = fn.va
        fn_hi = fn.va + fn.size
        branch_targets: Set[int] = set()
        has_indirect_jmp = False
        for ins in insns:
            if ins.mnemonic == "jmp" or (ins.mnemonic.startswith("j") and ins.mnemonic != "jmp"):
                if ins.operands and ins.operands[0].type == cs_x86.X86_OP_IMM:
                    tgt = ins.operands[0].imm & 0xFFFFFFFF
                    if fn_lo <= tgt < fn_hi:
                        branch_targets.add(tgt)
                elif ins.mnemonic == "jmp":
                    has_indirect_jmp = True

        all_insn_vas = [ins.address for ins in insns]

        lines: List[str] = []
        lines.append(f"/* 0x{fn.va:08x} {safe_comment} ({fn.section}, {fn.size} bytes) */")
        lines.append(f"void fn_{fn.va:08x}(RecompContext* ctx) {{")
        lines.append(f"    RECOMP_TRACE_ENTER(ctx, 0x{fn.va:08x}u);")

        for ins in insns:
            if has_indirect_jmp or ins.address in branch_targets:
                lines.append(f"L_{ins.address:08x}:;")
            stmt_list = self._lift_insn(ins, fn, all_insn_vas)
            for s in stmt_list:
                lines.append(f"    {s}")

        # Safety return if control falls off end of synthetic/non-ret block
        if not insns or insns[-1].mnemonic not in ("ret", "jmp"):
            lines.append("    RECOMP_POP32_RET(ctx);")
        lines.append("}")
        return "\n".join(lines) + "\n"

    def _lift_insn(self, ins: capstone.CsInsn, fn: FunctionDef, all_insn_vas: List[int]) -> List[str]:
        m = ins.mnemonic
        ops = ins.operands
        next_va = ins.address + ins.size
        fn_lo, fn_hi = fn.va, fn.va + fn.size

        # --- NOP / PREFETCH ---
        if m in ("nop", "prefetchnta", "prefetcht0", "prefetcht2"):
            return []
        if m == "hlt":
            return [f'recomp_fatal(ctx, 0x{ins.address:08x}u, "hlt"); return;']
        if m == "cld":
            return ["ctx->df = 0;"]

        # --- DATA MOVEMENT ---
        if m == "mov":
            b = self._op_bits(ins, ops[0])
            src = self._read_op(ins, ops[1], b)
            return [self._write_op(ins, ops[0], src, b)]

        if m == "movzx":
            bd = self._op_bits(ins, ops[0])
            bs = self._op_bits(ins, ops[1])
            src = self._read_op(ins, ops[1], bs)
            return [self._write_op(ins, ops[0], f"({_uint_type(bd)})({_uint_type(bs)})({src})", bd)]

        if m == "movsx":
            bd = self._op_bits(ins, ops[0])
            bs = self._op_bits(ins, ops[1])
            src = self._read_op(ins, ops[1], bs)
            return [self._write_op(ins, ops[0], f"({_uint_type(bd)})({_sint_type(bd)})({_sint_type(bs)})({_uint_type(bs)})({src})", bd)]

        if m == "lea":
            ea = self._mem_ea(ins, ops[1])
            return [self._write_op(ins, ops[0], ea, 32)]

        if m == "push":
            b = self._op_bits(ins, ops[0])
            val = self._read_op(ins, ops[0], b)
            if b == 16:
                return [f"RECOMP_PUSH16(ctx, {val});"]
            return [f"RECOMP_PUSH32(ctx, {val});"]

        if m == "pop":
            b = self._op_bits(ins, ops[0])
            if b == 16:
                return ["{ uint16_t _v = RECOMP_POP16(ctx); " + self._write_op(ins, ops[0], "_v", 16) + " }"]
            return ["{ uint32_t _v = RECOMP_POP32(ctx); " + self._write_op(ins, ops[0], "_v", 32) + " }"]

        if m == "leave":
            return ["ctx->esp = ctx->ebp;", "ctx->ebp = RECOMP_POP32(ctx);"]

        if m == "cbw":
            return ["ctx->eax = (ctx->eax & 0xFFFF0000u) | ((uint16_t)(int16_t)(int8_t)(uint8_t)ctx->eax);"]
        if m == "cwde":
            return ["ctx->eax = (uint32_t)(int32_t)(int16_t)(uint16_t)ctx->eax;"]
        if m == "cdq":
            return ["ctx->edx = ((int32_t)ctx->eax < 0) ? 0xFFFFFFFFu : 0u;"]
        if m == "sahf":
            return [
                "{ uint8_t _ah = (uint8_t)(ctx->eax >> 8); "
                "ctx->sf = (_ah >> 7) & 1u; ctx->zf = (_ah >> 6) & 1u; "
                "ctx->af = (_ah >> 4) & 1u; ctx->pf = (_ah >> 2) & 1u; ctx->cf = _ah & 1u; }"
            ]

        if m == "lock xadd":
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            dst_r = self._read_op(ins, ops[0], b)
            src_r = self._read_op(ins, ops[1], b)
            dst_w = self._write_op(ins, ops[0], "_sum", b)
            src_w = self._write_op(ins, ops[1], "_old", b)
            return [
                f"{{ {ut} _old = ({ut})({dst_r}); {ut} _src = ({ut})({src_r}); "
                f"{ut} _sum = ({ut})(_old + _src); "
                f"recomp_set_flags_add{b}(ctx, _old, _src, _sum); "
                f"{dst_w} {src_w} }}"
            ]

        # --- ARITHMETIC ---
        if m in ("add", "adc", "sub", "sbb"):
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            a = self._read_op(ins, ops[0], b)
            bv = self._read_op(ins, ops[1], b)
            if m == "add":
                expr = f"({ut})(_a + _b)"
                fcall = f"recomp_set_flags_add{b}(ctx, _a, _b, _r);"
            elif m == "adc":
                expr = f"({ut})(_a + _b + ctx->cf)"
                fcall = f"recomp_set_flags_adc{b}(ctx, _a, _b, ctx->cf, _r);"
            elif m == "sub":
                expr = f"({ut})(_a - _b)"
                fcall = f"recomp_set_flags_sub{b}(ctx, _a, _b, _r);"
            else:
                expr = f"({ut})(_a - _b - ctx->cf)"
                fcall = f"recomp_set_flags_sbb{b}(ctx, _a, _b, ctx->cf, _r);"
            wr = self._write_op(ins, ops[0], "_r", b)
            return [f"{{ {ut} _a = ({ut})({a}); {ut} _b = ({ut})({bv}); {ut} _r = {expr}; {fcall} {wr} }}"]

        if m == "cmp":
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            a = self._read_op(ins, ops[0], b)
            bv = self._read_op(ins, ops[1], b)
            return [f"{{ {ut} _a = ({ut})({a}); {ut} _b = ({ut})({bv}); {ut} _r = ({ut})(_a - _b); recomp_set_flags_sub{b}(ctx, _a, _b, _r); }}"]

        if m in ("and", "or", "xor", "test"):
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            a = self._read_op(ins, ops[0], b)
            bv = self._read_op(ins, ops[1], b)
            op_sym = {"and": "&", "test": "&", "or": "|", "xor": "^"}[m]
            if m == "test":
                return [f"{{ {ut} _r = ({ut})(({a}) & ({bv})); recomp_set_flags_logic{b}(ctx, _r); }}"]
            wr = self._write_op(ins, ops[0], "_r", b)
            return [f"{{ {ut} _r = ({ut})(({a}) {op_sym} ({bv})); recomp_set_flags_logic{b}(ctx, _r); {wr} }}"]

        if m == "not":
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            a = self._read_op(ins, ops[0], b)
            return [self._write_op(ins, ops[0], f"({ut})(~({a}))", b)]

        if m == "neg":
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            a = self._read_op(ins, ops[0], b)
            wr = self._write_op(ins, ops[0], "_r", b)
            return [f"{{ {ut} _a = ({ut})({a}); {ut} _r = ({ut})(0 - _a); recomp_set_flags_sub{b}(ctx, 0, _a, _r); {wr} }}"]

        if m == "inc":
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            a = self._read_op(ins, ops[0], b)
            wr = self._write_op(ins, ops[0], "_r", b)
            return [f"{{ {ut} _a = ({ut})({a}); {ut} _r = ({ut})(_a + 1); recomp_set_flags_inc{b}(ctx, _a, _r); {wr} }}"]

        if m == "dec":
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            a = self._read_op(ins, ops[0], b)
            wr = self._write_op(ins, ops[0], "_r", b)
            return [f"{{ {ut} _a = ({ut})({a}); {ut} _r = ({ut})(_a - 1); recomp_set_flags_dec{b}(ctx, _a, _r); {wr} }}"]

        if m == "mul":
            b = self._op_bits(ins, ops[0])
            s = self._read_op(ins, ops[0], b)
            if b == 8:
                return [f"{{ uint16_t _p = (uint16_t)(uint8_t)ctx->eax * (uint16_t)(uint8_t)({s}); ctx->eax = (ctx->eax & 0xFFFF0000u) | _p; ctx->cf = ctx->of = ((_p >> 8) != 0); }}"]
            if b == 16:
                return [f"{{ uint32_t _p = (uint32_t)(uint16_t)ctx->eax * (uint32_t)(uint16_t)({s}); ctx->eax = (ctx->eax & 0xFFFF0000u) | (_p & 0xFFFFu); ctx->edx = (ctx->edx & 0xFFFF0000u) | ((_p >> 16) & 0xFFFFu); ctx->cf = ctx->of = ((_p >> 16) != 0); }}"]
            return [f"{{ uint64_t _p = (uint64_t)ctx->eax * (uint64_t)(uint32_t)({s}); ctx->eax = (uint32_t)_p; ctx->edx = (uint32_t)(_p >> 32); ctx->cf = ctx->of = (ctx->edx != 0); }}"]

        if m == "imul":
            if len(ops) == 1:
                b = self._op_bits(ins, ops[0])
                s = self._read_op(ins, ops[0], b)
                if b == 8:
                    return [f"{{ int16_t _p = (int16_t)(int8_t)(uint8_t)ctx->eax * (int16_t)(int8_t)(uint8_t)({s}); ctx->eax = (ctx->eax & 0xFFFF0000u) | (uint16_t)_p; ctx->cf = ctx->of = (_p != (int16_t)(int8_t)_p); }}"]
                if b == 16:
                    return [f"{{ int32_t _p = (int32_t)(int16_t)(uint16_t)ctx->eax * (int32_t)(int16_t)(uint16_t)({s}); ctx->eax = (ctx->eax & 0xFFFF0000u) | ((uint32_t)_p & 0xFFFFu); ctx->edx = (ctx->edx & 0xFFFF0000u) | (((uint32_t)_p >> 16) & 0xFFFFu); ctx->cf = ctx->of = (_p != (int32_t)(int16_t)_p); }}"]
                return [f"{{ int64_t _p = (int64_t)(int32_t)ctx->eax * (int64_t)(int32_t)({s}); ctx->eax = (uint32_t)_p; ctx->edx = (uint32_t)((uint64_t)_p >> 32); ctx->cf = ctx->of = (_p != (int64_t)(int32_t)_p); }}"]
            elif len(ops) == 2:
                b = self._op_bits(ins, ops[0])
                st = _sint_type(b)
                ut = _uint_type(b)
                a = self._read_op(ins, ops[0], b)
                bv = self._read_op(ins, ops[1], b)
                wr = self._write_op(ins, ops[0], f"({ut})_p", b)
                return [f"{{ int64_t _p = (int64_t)({st})({ut})({a}) * (int64_t)({st})({ut})({bv}); {wr} ctx->cf = ctx->of = (_p != (int64_t)({st})_p); }}"]
            else:
                b = self._op_bits(ins, ops[0])
                st = _sint_type(b)
                ut = _uint_type(b)
                a = self._read_op(ins, ops[1], b)
                bv = self._read_op(ins, ops[2], b)
                wr = self._write_op(ins, ops[0], f"({ut})_p", b)
                return [f"{{ int64_t _p = (int64_t)({st})({ut})({a}) * (int64_t)({st})({ut})({bv}); {wr} ctx->cf = ctx->of = (_p != (int64_t)({st})_p); }}"]

        if m == "div":
            b = self._op_bits(ins, ops[0])
            s = self._read_op(ins, ops[0], b)
            if b == 8:
                return [f"{{ uint16_t _num = (uint16_t)ctx->eax; uint8_t _den = (uint8_t)({s}); uint8_t _q = (uint8_t)(_num / _den); uint8_t _rem = (uint8_t)(_num % _den); ctx->eax = (ctx->eax & 0xFFFF0000u) | ((uint16_t)_rem << 8) | _q; }}"]
            if b == 16:
                return [f"{{ uint32_t _num = ((uint32_t)(uint16_t)ctx->edx << 16) | (uint16_t)ctx->eax; uint16_t _den = (uint16_t)({s}); ctx->eax = (ctx->eax & 0xFFFF0000u) | (uint16_t)(_num / _den); ctx->edx = (ctx->edx & 0xFFFF0000u) | (uint16_t)(_num % _den); }}"]
            return [f"{{ uint64_t _num = ((uint64_t)ctx->edx << 32) | ctx->eax; uint32_t _den = (uint32_t)({s}); ctx->eax = (uint32_t)(_num / _den); ctx->edx = (uint32_t)(_num % _den); }}"]

        if m == "idiv":
            b = self._op_bits(ins, ops[0])
            s = self._read_op(ins, ops[0], b)
            if b == 8:
                return [f"{{ int16_t _num = (int16_t)(uint16_t)ctx->eax; int8_t _den = (int8_t)(uint8_t)({s}); uint8_t _q = (uint8_t)(int8_t)(_num / _den); uint8_t _rem = (uint8_t)(int8_t)(_num % _den); ctx->eax = (ctx->eax & 0xFFFF0000u) | ((uint16_t)_rem << 8) | _q; }}"]
            if b == 16:
                return [f"{{ int32_t _num = (int32_t)(((uint32_t)(uint16_t)ctx->edx << 16) | (uint16_t)ctx->eax); int16_t _den = (int16_t)(uint16_t)({s}); ctx->eax = (ctx->eax & 0xFFFF0000u) | (uint16_t)(int16_t)(_num / _den); ctx->edx = (ctx->edx & 0xFFFF0000u) | (uint16_t)(int16_t)(_num % _den); }}"]
            return [f"{{ int64_t _num = (int64_t)(((uint64_t)ctx->edx << 32) | ctx->eax); int32_t _den = (int32_t)(uint32_t)({s}); ctx->eax = (uint32_t)(int32_t)(_num / _den); ctx->edx = (uint32_t)(int32_t)(_num % _den); }}"]

        # --- SHIFTS / ROTATES / BIT TESTS ---
        if m in ("shl", "shr", "sar", "rol", "ror"):
            b = self._op_bits(ins, ops[0])
            ut = _uint_type(b)
            a = self._read_op(ins, ops[0], b)
            cnt = self._read_op(ins, ops[1], 8) if len(ops) > 1 else "1u"
            wr = self._write_op(ins, ops[0], "_r", b)
            return [f"{{ {ut} _r = recomp_{m}{b}(ctx, ({ut})({a}), (uint8_t)({cnt})); {wr} }}"]

        if m in ("shld", "shrd"):
            b = self._op_bits(ins, ops[0])
            a = self._read_op(ins, ops[0], b)
            src = self._read_op(ins, ops[1], b)
            cnt = self._read_op(ins, ops[2], 8)
            wr = self._write_op(ins, ops[0], "_r", b)
            return [f"{{ {_uint_type(b)} _r = recomp_{m}{b}(ctx, ({_uint_type(b)})({a}), ({_uint_type(b)})({src}), (uint8_t)({cnt})); {wr} }}"]

        if m in ("bt", "bts"):
            b = self._op_bits(ins, ops[0])
            bit = self._read_op(ins, ops[1], b)
            if ops[0].type == cs_x86.X86_OP_REG:
                a = self._read_op(ins, ops[0], b)
                if m == "bt":
                    return [f"ctx->cf = (({a}) >> ((uint32_t)({bit}) & {b - 1}u)) & 1u;"]
                wr = self._write_op(ins, ops[0], f"(({a}) | (1u << ((uint32_t)({bit}) & {b - 1}u)))", b)
                return [f"{{ uint32_t _bit = (uint32_t)({bit}) & {b - 1}u; ctx->cf = (({a}) >> _bit) & 1u; {wr} }}"]
            else:
                ea = self._mem_ea(ins, ops[0])
                set_bit = "MEM_W32(ctx, _ea, _v | (1u << _b));" if m == "bts" else ""
                return [
                    f"{{ int32_t _bit = (int32_t)(uint32_t)({bit}); "
                    f"int32_t _byte_off = (_bit >> 5) * 4; uint32_t _b = (uint32_t)(_bit & 31); "
                    f"uint32_t _ea = (uint32_t)({ea} + (uint32_t)_byte_off); "
                    f"uint32_t _v = MEM_R32(ctx, _ea); ctx->cf = (_v >> _b) & 1u; {set_bit} }}"
                ]

        # --- SETcc / CMOVcc ---
        if m.startswith("set") and m[3:] in _COND_MAP:
            cc = _COND_MAP[m[3:]]
            return [self._write_op(ins, ops[0], f"recomp_cond_{cc}(ctx) ? 1u : 0u", 8)]

        if m.startswith("cmov") and m[4:] in _COND_MAP:
            cc = _COND_MAP[m[4:]]
            b = self._op_bits(ins, ops[0])
            src = self._read_op(ins, ops[1], b)
            return [f"if (recomp_cond_{cc}(ctx)) {{ {self._write_op(ins, ops[0], src, b)} }}"]

        # --- CONTROL FLOW ---
        if m == "call":
            if ops[0].type == cs_x86.X86_OP_IMM:
                tgt = ops[0].imm & 0xFFFFFFFF
                return self._emit_call_target(tgt, next_va, fn)
            tgt_expr = self._read_op(ins, ops[0], 32)
            return [
                f"{{ uint32_t _tgt = ({tgt_expr}); RECOMP_PUSH32(ctx, 0x{next_va:08x}u); recomp_call_indirect(ctx, _tgt); }}"
            ]

        if m == "jmp":
            if ops[0].type == cs_x86.X86_OP_IMM:
                tgt = ops[0].imm & 0xFFFFFFFF
                if fn_lo <= tgt < fn_hi:
                    return [f"goto L_{tgt:08x};"]
                return self._emit_tail_target(tgt)
            tgt_expr = self._read_op(ins, ops[0], 32)
            cases = " ".join(f"case 0x{va:08x}u: goto L_{va:08x};" for va in all_insn_vas)
            return [
                f"{{ uint32_t _tgt = ({tgt_expr}); "
                f"switch (_tgt) {{ {cases} default: recomp_tail_indirect(ctx, _tgt); return; }} }}"
            ]

        if m.startswith("j") and m[1:] in _COND_MAP:
            cc = _COND_MAP[m[1:]]
            tgt = ops[0].imm & 0xFFFFFFFF
            if fn_lo <= tgt < fn_hi:
                return [f"if (recomp_cond_{cc}(ctx)) goto L_{tgt:08x};"]
            tail = " ".join(self._emit_tail_target(tgt))
            return [f"if (recomp_cond_{cc}(ctx)) {{ {tail} }}"]

        if m == "ret":
            if ops and ops[0].type == cs_x86.X86_OP_IMM:
                imm = ops[0].imm & 0xFFFF
                return [f"ctx->esp += {4 + imm}u;", "return;"]
            return ["RECOMP_POP32_RET(ctx);"]

        # --- STRING OPS ---
        if m == "movsb":
            return ["{ int32_t _d = ctx->df ? -1 : 1; MEM_W8(ctx, ctx->edi, MEM_R8(ctx, ctx->esi)); ctx->esi += (uint32_t)_d; ctx->edi += (uint32_t)_d; }"]
        if m == "movsw":
            return ["{ int32_t _d = ctx->df ? -2 : 2; MEM_W16(ctx, ctx->edi, MEM_R16(ctx, ctx->esi)); ctx->esi += (uint32_t)_d; ctx->edi += (uint32_t)_d; }"]
        if m == "rep movsd":
            return ["recomp_rep_movsd(ctx);"]
        if m == "stosb":
            return ["{ int32_t _d = ctx->df ? -1 : 1; MEM_W8(ctx, ctx->edi, (uint8_t)ctx->eax); ctx->edi += (uint32_t)_d; }"]
        if m == "stosw":
            return ["{ int32_t _d = ctx->df ? -2 : 2; MEM_W16(ctx, ctx->edi, (uint16_t)ctx->eax); ctx->edi += (uint32_t)_d; }"]
        if m == "rep stosd":
            return ["recomp_rep_stosd(ctx);"]
        if m == "repe cmpsb":
            return ["recomp_repe_cmpsb(ctx);"]
        if m == "repne scasb":
            return ["recomp_repne_scasb(ctx);"]

        # --- x87 FPU ---
        if m == "fld":
            return [f"fpu_push(ctx, {self._read_fpu_src(ins, ops[0])});"]
        if m == "fld1":
            return ["fpu_push(ctx, 1.0);"]
        if m == "fldz":
            return ["fpu_push(ctx, 0.0);"]
        if m == "fild":
            ea = self._mem_ea(ins, ops[0])
            if ops[0].size == 2:
                return [f"fpu_push(ctx, (double)(int16_t)MEM_R16(ctx, {ea}));"]
            if ops[0].size == 4:
                return [f"fpu_push(ctx, (double)(int32_t)MEM_R32(ctx, {ea}));"]
            return [f"fpu_push(ctx, (double)(int64_t)MEM_R64(ctx, {ea}));"]

        if m in ("fst", "fstp"):
            if ops[0].type == cs_x86.X86_OP_REG:
                idx = self._st_idx(ins, ops[0])
                if m == "fst":
                    return [f"FPU_ST(ctx, {idx}) = FPU_ST(ctx, 0);"]
                return [f"{{ double _v = FPU_ST(ctx, 0); FPU_ST(ctx, {idx}) = _v; fpu_pop(ctx); }}"]
            ea = self._mem_ea(ins, ops[0])
            val = "fpu_pop(ctx)" if m == "fstp" else "FPU_ST(ctx, 0)"
            if ops[0].size == 4:
                return [f"MEM_WF32(ctx, {ea}, (float){val});"]
            if ops[0].size == 8:
                return [f"MEM_WF64(ctx, {ea}, {val});"]
            return [f"recomp_store_f80(ctx, {ea}, {val});"]

        if m in ("fist", "fistp"):
            ea = self._mem_ea(ins, ops[0])
            val = "fpu_pop(ctx)" if m == "fistp" else "FPU_ST(ctx, 0)"
            if ops[0].size == 2:
                return [f"MEM_W16(ctx, {ea}, (uint16_t)(int16_t)recomp_fpu_to_i64(ctx, {val}));"]
            if ops[0].size == 4:
                return [f"MEM_W32(ctx, {ea}, (uint32_t)(int32_t)recomp_fpu_to_i64(ctx, {val}));"]
            return [f"MEM_W64(ctx, {ea}, (uint64_t)recomp_fpu_to_i64(ctx, {val}));"]

        if m in ("fadd", "fsub", "fsubr", "fmul", "fdiv", "fdivr",
                 "faddp", "fsubp", "fsubrp", "fmulp", "fdivp", "fdivrp"):
            pop = m.endswith("p")
            base_op = m[:-1] if pop else m
            if len(ops) == 0:
                # e.g. faddp -> st(1), st(0)
                dst_idx, src_expr = 1, "FPU_ST(ctx, 0)"
            elif len(ops) == 1:
                if ops[0].type == cs_x86.X86_OP_MEM:
                    dst_idx = 0
                    src_expr = self._read_fpu_src(ins, ops[0])
                else:
                    # 1-operand register form: for *p it's st(i) op= st(0); otherwise st(0) op= st(i)
                    idx = self._st_idx(ins, ops[0])
                    if pop:
                        dst_idx, src_expr = idx, "FPU_ST(ctx, 0)"
                    else:
                        dst_idx, src_expr = 0, f"FPU_ST(ctx, {idx})"
            else:
                dst_idx = self._st_idx(ins, ops[0])
                src_expr = f"FPU_ST(ctx, {self._st_idx(ins, ops[1])})"

            if base_op == "fadd":
                calc = f"FPU_ST(ctx, {dst_idx}) += ({src_expr});"
            elif base_op == "fsub":
                calc = f"FPU_ST(ctx, {dst_idx}) -= ({src_expr});"
            elif base_op == "fsubr":
                calc = f"FPU_ST(ctx, {dst_idx}) = ({src_expr}) - FPU_ST(ctx, {dst_idx});"
            elif base_op == "fmul":
                calc = f"FPU_ST(ctx, {dst_idx}) *= ({src_expr});"
            elif base_op == "fdiv":
                calc = f"FPU_ST(ctx, {dst_idx}) /= ({src_expr});"
            else:
                calc = f"FPU_ST(ctx, {dst_idx}) = ({src_expr}) / FPU_ST(ctx, {dst_idx});"
            if pop:
                return [calc, "fpu_pop(ctx);"]
            return [calc]

        if m in ("fiadd", "fimul", "fidiv", "fidivr"):
            ea = self._mem_ea(ins, ops[0])
            sz = ops[0].size * 8
            cast = f"(double)(int{sz}_t)MEM_R{sz}(ctx, {ea})"
            if m == "fiadd":
                return [f"FPU_ST(ctx, 0) += {cast};"]
            if m == "fimul":
                return [f"FPU_ST(ctx, 0) *= {cast};"]
            if m == "fidiv":
                return [f"FPU_ST(ctx, 0) /= {cast};"]
            return [f"FPU_ST(ctx, 0) = {cast} / FPU_ST(ctx, 0);"]

        if m == "fabs":
            return ["FPU_ST(ctx, 0) = fabs(FPU_ST(ctx, 0));"]
        if m == "fchs":
            return ["FPU_ST(ctx, 0) = -FPU_ST(ctx, 0);"]
        if m == "fsqrt":
            return ["FPU_ST(ctx, 0) = sqrt(FPU_ST(ctx, 0));"]
        if m == "fsincos":
            return ["{ double _a = FPU_ST(ctx, 0); FPU_ST(ctx, 0) = sin(_a); fpu_push(ctx, cos(_a)); }"]
        if m == "fpatan":
            return ["{ double _x = fpu_pop(ctx); FPU_ST(ctx, 0) = atan2(FPU_ST(ctx, 0), _x); }"]
        if m == "fprem":
            return ["FPU_ST(ctx, 0) = fmod(FPU_ST(ctx, 0), FPU_ST(ctx, 1)); ctx->fpu_sw &= ~0x0400u;"]
        if m == "fxch":
            idx = self._st_idx(ins, ops[1]) if len(ops) >= 2 else (self._st_idx(ins, ops[0]) if len(ops) == 1 else 1)
            return [f"{{ double _t = FPU_ST(ctx, 0); FPU_ST(ctx, 0) = FPU_ST(ctx, {idx}); FPU_ST(ctx, {idx}) = _t; }}"]

        if m in ("fcomi", "fucomi", "fcomip", "fucompi"):
            idx = self._st_idx(ins, ops[0]) if ops else 1
            pop_s = " fpu_pop(ctx);" if m.endswith("p") or m == "fucompi" else ""
            return [f"recomp_fcomi(ctx, FPU_ST(ctx, 0), FPU_ST(ctx, {idx}));{pop_s}"]

        if m in ("fucom", "fucomp", "fucompp"):
            idx = self._st_idx(ins, ops[0]) if ops else 1
            pops = 2 if m == "fucompp" else (1 if m == "fucomp" else 0)
            pop_s = "".join(" fpu_pop(ctx);" for _ in range(pops))
            return [f"recomp_fucom(ctx, FPU_ST(ctx, 0), FPU_ST(ctx, {idx}));{pop_s}"]

        if m in ("fcmove", "fcmovne", "fcmovbe", "fcmovnbe"):
            cc = {"fcmove": "e", "fcmovne": "ne", "fcmovbe": "be", "fcmovnbe": "a"}[m]
            idx = self._st_idx(ins, ops[1]) if len(ops) >= 2 else self._st_idx(ins, ops[0])
            return [f"if (recomp_cond_{cc}(ctx)) FPU_ST(ctx, 0) = FPU_ST(ctx, {idx});"]

        if m == "fldcw":
            ea = self._mem_ea(ins, ops[0])
            return [f"ctx->fpu_cw = MEM_R16(ctx, {ea});"]
        if m == "fnstcw":
            ea = self._mem_ea(ins, ops[0])
            return [f"MEM_W16(ctx, {ea}, ctx->fpu_cw);"]
        if m == "fnstsw":
            sw = "(uint16_t)((ctx->fpu_sw & ~0x3800u) | (((uint16_t)ctx->fpu_top & 7u) << 11))"
            return [self._write_op(ins, ops[0], sw, 16)]

        # --- SSE / SSE2 ---
        if m == "movss":
            if ops[0].type == cs_x86.X86_OP_REG:
                d = self._xmm_idx(ins, ops[0])
                if ops[1].type == cs_x86.X86_OP_REG:
                    s = self._xmm_idx(ins, ops[1])
                    return [f"ctx->xmm[{d}].u32[0] = ctx->xmm[{s}].u32[0];"]
                ea = self._mem_ea(ins, ops[1])
                return [f"ctx->xmm[{d}].u32[0] = MEM_R32(ctx, {ea}); ctx->xmm[{d}].u32[1] = 0; ctx->xmm[{d}].u64[1] = 0;"]
            ea = self._mem_ea(ins, ops[0])
            s = self._xmm_idx(ins, ops[1])
            return [f"MEM_W32(ctx, {ea}, ctx->xmm[{s}].u32[0]);"]

        if m == "movsd":
            # Disambiguate SSE2 movsd vs string movsd
            if ops and (ops[0].type == cs_x86.X86_OP_REG or (len(ops) == 2 and ops[1].type == cs_x86.X86_OP_REG)):
                if ops[0].type == cs_x86.X86_OP_REG:
                    d = self._xmm_idx(ins, ops[0])
                    if ops[1].type == cs_x86.X86_OP_REG:
                        s = self._xmm_idx(ins, ops[1])
                        return [f"ctx->xmm[{d}].u64[0] = ctx->xmm[{s}].u64[0];"]
                    ea = self._mem_ea(ins, ops[1])
                    return [f"ctx->xmm[{d}].u64[0] = MEM_R64(ctx, {ea}); ctx->xmm[{d}].u64[1] = 0;"]
                ea = self._mem_ea(ins, ops[0])
                s = self._xmm_idx(ins, ops[1])
                return [f"MEM_W64(ctx, {ea}, ctx->xmm[{s}].u64[0]);"]
            return ["{ int32_t _d = ctx->df ? -4 : 4; MEM_W32(ctx, ctx->edi, MEM_R32(ctx, ctx->esi)); ctx->esi += (uint32_t)_d; ctx->edi += (uint32_t)_d; }"]

        if m in ("movaps", "movapd"):
            if ops[0].type == cs_x86.X86_OP_REG:
                d = self._xmm_idx(ins, ops[0])
                return [f"ctx->xmm[{d}] = {self._read_xmm_128(ins, ops[1])};"]
            ea = self._mem_ea(ins, ops[0])
            s = self._xmm_idx(ins, ops[1])
            return [f"recomp_store_xmm(ctx, {ea}, ctx->xmm[{s}]);"]

        if m in ("addss", "subss", "mulss", "divss", "maxss"):
            d = self._xmm_idx(ins, ops[0])
            rhs = self._read_xmm_f32(ins, ops[1])
            if m == "maxss":
                return [f"ctx->xmm[{d}].f32[0] = (ctx->xmm[{d}].f32[0] > ({rhs})) ? ctx->xmm[{d}].f32[0] : ({rhs});"]
            op_c = {"addss": "+", "subss": "-", "mulss": "*", "divss": "/"}[m]
            return [f"ctx->xmm[{d}].f32[0] {op_c}= ({rhs});"]

        if m in ("addsd", "subsd", "mulsd", "divsd"):
            d = self._xmm_idx(ins, ops[0])
            rhs = self._read_xmm_f64(ins, ops[1])
            op_c = {"addsd": "+", "subsd": "-", "mulsd": "*", "divsd": "/"}[m]
            return [f"ctx->xmm[{d}].f64[0] {op_c}= ({rhs});"]

        if m in ("addps", "subps", "mulps", "divps"):
            d = self._xmm_idx(ins, ops[0])
            rhs = self._read_xmm_128(ins, ops[1])
            op_c = {"addps": "+", "subps": "-", "mulps": "*", "divps": "/"}[m]
            return [f"{{ RecompXmm _s = {rhs}; for (int _i = 0; _i < 4; _i++) ctx->xmm[{d}].f32[_i] {op_c}= _s.f32[_i]; }}"]

        if m in ("andps", "andnps", "andnpd", "orps", "xorps"):
            d = self._xmm_idx(ins, ops[0])
            rhs = self._read_xmm_128(ins, ops[1])
            if m in ("andnps", "andnpd"):
                expr = f"(~ctx->xmm[{d}].u64[_i]) & _s.u64[_i]"
            elif m == "andps":
                expr = f"ctx->xmm[{d}].u64[_i] & _s.u64[_i]"
            elif m == "orps":
                expr = f"ctx->xmm[{d}].u64[_i] | _s.u64[_i]"
            else:
                expr = f"ctx->xmm[{d}].u64[_i] ^ _s.u64[_i]"
            return [f"{{ RecompXmm _s = {rhs}; for (int _i = 0; _i < 2; _i++) ctx->xmm[{d}].u64[_i] = {expr}; }}"]

        if m == "shufps":
            d = self._xmm_idx(ins, ops[0])
            rhs = self._read_xmm_128(ins, ops[1])
            imm = ops[2].imm & 0xFF
            return [
                f"{{ RecompXmm _a = ctx->xmm[{d}]; RecompXmm _b = {rhs}; "
                f"ctx->xmm[{d}].u32[0] = _a.u32[{imm & 3}]; "
                f"ctx->xmm[{d}].u32[1] = _a.u32[{(imm >> 2) & 3}]; "
                f"ctx->xmm[{d}].u32[2] = _b.u32[{(imm >> 4) & 3}]; "
                f"ctx->xmm[{d}].u32[3] = _b.u32[{(imm >> 6) & 3}]; }}"
            ]

        if m == "ucomiss":
            return [f"recomp_fcomi(ctx, (double)ctx->xmm[{self._xmm_idx(ins, ops[0])}].f32[0], (double)({self._read_xmm_f32(ins, ops[1])}));"]
        if m == "ucomisd":
            return [f"recomp_fcomi(ctx, ctx->xmm[{self._xmm_idx(ins, ops[0])}].f64[0], {self._read_xmm_f64(ins, ops[1])});"]

        if m in ("cmpeqss", "cmpnless", "cmpnltss"):
            d = self._xmm_idx(ins, ops[0])
            rhs = self._read_xmm_f32(ins, ops[1])
            if m == "cmpeqss":
                cond = f"(ctx->xmm[{d}].f32[0] == ({rhs}))"
            elif m == "cmpnless":
                cond = f"(!(ctx->xmm[{d}].f32[0] <= ({rhs})))"
            else:
                cond = f"(!(ctx->xmm[{d}].f32[0] < ({rhs})))"
            return [f"ctx->xmm[{d}].u32[0] = {cond} ? 0xFFFFFFFFu : 0u;"]

        if m == "cvtsi2ss":
            d = self._xmm_idx(ins, ops[0])
            src = self._read_op(ins, ops[1], 32)
            return [f"ctx->xmm[{d}].f32[0] = (float)(int32_t)({src});"]
        if m == "cvtsi2sd":
            d = self._xmm_idx(ins, ops[0])
            src = self._read_op(ins, ops[1], 32)
            return [f"ctx->xmm[{d}].f64[0] = (double)(int32_t)({src});"]
        if m == "cvtss2sd":
            d = self._xmm_idx(ins, ops[0])
            return [f"ctx->xmm[{d}].f64[0] = (double)({self._read_xmm_f32(ins, ops[1])});"]
        if m == "cvtsd2ss":
            d = self._xmm_idx(ins, ops[0])
            return [f"ctx->xmm[{d}].f32[0] = (float)({self._read_xmm_f64(ins, ops[1])});"]
        if m == "cvttss2si":
            src = self._read_xmm_f32(ins, ops[1])
            return [self._write_op(ins, ops[0], f"(uint32_t)(int32_t)({src})", 32)]
        if m == "cvttsd2si":
            src = self._read_xmm_f64(ins, ops[1])
            return [self._write_op(ins, ops[0], f"(uint32_t)(int32_t)({src})", 32)]

        # --- MMX (used in PSFD00 CRI Sofdec) ---
        if m == "emms":
            return ["ctx->fpu_top = 0;"]
        if m == "movq":
            if ops[0].type == cs_x86.X86_OP_REG:
                rname = ins.reg_name(ops[0].reg)
                if rname.startswith("xmm"):
                    d = int(rname[3:])
                    if ops[1].type == cs_x86.X86_OP_REG and ins.reg_name(ops[1].reg).startswith("xmm"):
                        s = int(ins.reg_name(ops[1].reg)[3:])
                        return [f"ctx->xmm[{d}].u64[0] = ctx->xmm[{s}].u64[0]; ctx->xmm[{d}].u64[1] = 0;"]
                    ea = self._mem_ea(ins, ops[1])
                    return [f"ctx->xmm[{d}].u64[0] = MEM_R64(ctx, {ea}); ctx->xmm[{d}].u64[1] = 0;"]
                d = self._mm_idx(ins, ops[0])
                return [f"ctx->mm[{d}] = {self._read_mm_64(ins, ops[1])};"]
            if ins.reg_name(ops[1].reg).startswith("xmm"):
                s = int(ins.reg_name(ops[1].reg)[3:])
                ea = self._mem_ea(ins, ops[0])
                return [f"MEM_W64(ctx, {ea}, ctx->xmm[{s}].u64[0]);"]
            ea = self._mem_ea(ins, ops[0])
            s = self._mm_idx(ins, ops[1])
            return [f"MEM_W64(ctx, {ea}, ctx->mm[{s}]);"]
        if m in ("pxor", "por"):
            op_c = "^=" if m == "pxor" else "|="
            if ins.reg_name(ops[0].reg).startswith("xmm"):
                d = self._xmm_idx(ins, ops[0])
                rhs = self._read_xmm_128(ins, ops[1])
                return [f"{{ RecompXmm _s = {rhs}; ctx->xmm[{d}].u64[0] {op_c} _s.u64[0]; ctx->xmm[{d}].u64[1] {op_c} _s.u64[1]; }}"]
            d = self._mm_idx(ins, ops[0])
            return [f"ctx->mm[{d}] {op_c} {self._read_mm_64(ins, ops[1])};"]
        if m in ("paddd", "paddsw", "psubd", "psubsw", "pmulhw", "pmaddwd", "packssdw"):
            d = self._mm_idx(ins, ops[0])
            return [f"ctx->mm[{d}] = recomp_{m}(ctx->mm[{d}], {self._read_mm_64(ins, ops[1])});"]
        if m in ("psrad", "psraw"):
            d = self._mm_idx(ins, ops[0])
            cnt = self._read_op(ins, ops[1], 8) if ops[1].type == cs_x86.X86_OP_IMM else self._read_mm_64(ins, ops[1])
            return [f"ctx->mm[{d}] = recomp_{m}(ctx->mm[{d}], (uint64_t)({cnt}));"]
        if m == "pinsrw":
            d = self._mm_idx(ins, ops[0])
            src = self._read_op(ins, ops[1], 16) if ops[1].type == cs_x86.X86_OP_MEM else self._read_op(ins, ops[1], 32)
            imm = ops[2].imm & 3
            return [f"ctx->mm[{d}] = (ctx->mm[{d}] & ~(0xFFFFULL << {imm * 16})) | ((uint64_t)(uint16_t)({src}) << {imm * 16});"]
        if m == "pshufw":
            d = self._mm_idx(ins, ops[0])
            src = self._read_mm_64(ins, ops[1])
            imm = ops[2].imm & 0xFF
            return [f"ctx->mm[{d}] = recomp_pshufw({src}, 0x{imm:02x}u);"]

        # --- HARDWARE PORT I/O (fallback if unhooked) ---
        if m == "in":
            b = self._op_bits(ins, ops[0])
            port = self._read_op(ins, ops[1], 16)
            return [self._write_op(ins, ops[0], f"recomp_port_in{b}(ctx, (uint16_t)({port}))", b)]
        if m == "out":
            b = self._op_bits(ins, ops[1])
            port = self._read_op(ins, ops[0], 16)
            val = self._read_op(ins, ops[1], b)
            return [f"recomp_port_out{b}(ctx, (uint16_t)({port}), ({_uint_type(b)})({val}));"]

        # Unhandled mnemonic — track and fail verification
        self.unsupported.add(f"{m} {ins.op_str}")
        return [f"/* UNSUPPORTED: {m} {ins.op_str} */ recomp_fatal(ctx, 0x{ins.address:08x}u, \"{m}\");"]
