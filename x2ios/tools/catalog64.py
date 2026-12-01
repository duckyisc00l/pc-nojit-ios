"""Adaptation of pcrecomp's function recovery: static indirect calls, code targets whose address is taken, and data pointer candidates in images without relocations.

A PE without a relocation table can still prove from concrete call/jmp instructions that a slot is a function pointer.
Only initial values that recovered instructions actually refer to, and that point into an executable section of this image, are followed.
The upstream source stays unchanged; the output is compatible with disasm64 / generate64.
"""
import argparse
import bisect
import json
import struct
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "build/upstream/pcrecomp/tools/disasm"))
from capstone.x86 import X86_OP_IMM, X86_OP_MEM, X86_OP_REG, X86_REG_RIP

MAX_PATH_TABLE = 1024   # most jump table entries recovered by path backtracking
from disasm64 import Disassembler64, _canon, looks_like_string


class StaticIndirectDisassembler(Disassembler64):
    def __init__(self, data):
        super().__init__(data)
        self.static_indirect = set()
        self.data_pointers = set()
        self.detached_blocks = set()
        self.address_taken = set()

    def seeds(self):
        seeds, names = super().seeds()
        if self.pe.dd[5] == (0, 0):
            # Without DIR64 information, the absolute VAs in CRT initializer tables and vtables are still in the file.
            # This is candidate recovery (like upstream's relocated-pointer heuristic); it cannot prove every candidate is a function.
            # Only aligned whole qwords in non-executable sections are scanned, excluding strings and known unwind chunks.
            executable_raw = {r[2] for r in self.pe.exec}
            for _, rva, _, raw, size in self.pe.secs:
                if raw in executable_raw:
                    continue
                for delta in range((-rva) % 8, min(size, len(self.pe.data) - raw) - 7, 8):
                    target = struct.unpack_from("<Q", self.pe.data, raw + delta)[0]
                    if self.pe.exec_range(target) and target not in self.chunks and \
                            not looks_like_string(self.pe.read(target, 256)):
                        self.data_pointers.add(target)
            seeds["data_pointer"] = self.data_pointers
        return seeds, names

    def jump_table(self, fn, jmp):
        return self._hoisted_jump_table(fn, jmp) or self._path_jump_table(fn, jmp)

    def _hoisted_jump_table(self, fn, jmp):
        targets = super().jump_table(fn, jmp)
        if targets:
            return targets
        # Upstream looks for lea rB,[__ImageBase] only in the 16 instructions before the jump; MSVC hoists it out of loops.
        # Find the base register the table read uses, and in earlier instructions the last one writing it; if that is
        # the ImageBase lea with no other write in between, put it into the window upstream looks at and compute again.
        prior = sorted(a for a in fn if a < jmp.address)
        window = prior[-16:]
        load = next((fn[a] for a in reversed(window) if fn[a].mnemonic in ("mov", "movsxd")
                     and len(fn[a].operands) == 2 and fn[a].operands[1].type == X86_OP_MEM
                     and fn[a].operands[1].mem.scale == 4 and fn[a].operands[1].mem.base
                     and fn[a].operands[1].mem.index), None)
        if load is None or len(window) < 16:
            return targets
        base_reg = load.operands[1].mem.base
        for a in reversed(prior[:-16]):
            ins = fn[a]
            try:
                written = ins.regs_access()[1]
            except Exception:
                return targets
            if not any(self._same_reg(ins, r, base_reg) for r in written):
                continue
            op = ins.operands[1] if ins.mnemonic == "lea" and len(ins.operands) == 2 else None
            if op is None or op.type != X86_OP_MEM or op.mem.base != X86_REG_RIP or op.mem.index or \
                    ins.address + ins.size + op.mem.disp != self.pe.base:
                return targets
            if any(any(self._same_reg(fn[w], r, base_reg) for r in fn[w].regs_access()[1])
                   for w in window):
                return targets
            moved = {k: v for k, v in fn.items() if k != a}
            moved[window[0] + 0.5] = ins           # squeezed into the window; upstream computes the target from the instruction's own address only
            return super().jump_table(moved, jmp)
        return targets

    def _path_jump_table(self, fn, jmp, depth=48, max_paths=64):
        """Jump table recovery by backtracking the control flow.

        Upstream looks at the 16 instructions before the jump in address order; in hand-optimized code (a video decoder's bitstream dispatch)
        `lea rB,[__ImageBase]` and `jmp reg` have other branches between them in address order, and the index is bounded with
        `and idx, 2^n-1` rather than `cmp/ja`. Here the actual execution path is traced back along predecessors (fall-through or jump source),
        and the base, the byte index table, the offset table and the index bound are found on that path.
        """
        sources, by_end = {}, {}
        for a, ins in fn.items():
            if not isinstance(a, int):
                continue
            by_end[a + ins.size] = ins
            if ins.mnemonic.startswith("j") and ins.operands and ins.operands[0].type == X86_OP_IMM:
                sources.setdefault(ins.operands[0].imm, []).append(ins)
        stack, tried = [(jmp.address, [])], 0
        while stack and tried < max_paths:
            addr, path = stack.pop()
            cands = []
            if len(path) < depth:
                prev = by_end.get(addr)
                if prev is not None and prev.mnemonic not in ("jmp", "ret", "int3"):
                    cands.append(prev)
                cands += sources.get(addr, [])
            if not cands:
                tried += 1
                targets = self._table_on_path(path[::-1])
                if targets:
                    return targets
                continue
            for ins in cands:
                stack.append((ins.address, path + [ins]))
        return []

    def _table_on_path(self, path):
        canon = lambda ins, r: _canon(ins.reg_name(r))
        bases, bounds, byte, load = set(), {}, None, None
        for n, ins in enumerate(path):
            ops = ins.operands
            if ins.mnemonic == "lea" and len(ops) == 2 and ops[1].type == X86_OP_MEM and \
                    ops[1].mem.base == X86_REG_RIP and not ops[1].mem.index and \
                    ins.address + ins.size + ops[1].mem.disp == self.pe.base:
                bases.add(canon(ins, ops[0].reg))
                continue
            if len(ops) == 2 and ops[0].type == X86_OP_REG and ops[1].type == X86_OP_MEM and \
                    ops[1].mem.base and ops[1].mem.index and canon(ins, ops[1].mem.base) in bases:
                m = ops[1].mem
                if ins.mnemonic == "movzx" and ops[1].size == 1 and m.scale == 1:
                    byte = (self.pe.base + m.disp, canon(ins, m.index), canon(ins, ops[0].reg), n)
                elif ins.mnemonic in ("mov", "movsxd") and m.scale == 4:
                    load = (self.pe.base + m.disp, canon(ins, m.index), n)
            if ins.mnemonic == "cmp" and len(ops) == 2 and ops[0].type == X86_OP_REG and \
                    ops[1].type == X86_OP_IMM and n + 1 < len(path) and path[n + 1].mnemonic in ("ja", "jae"):
                bounds[canon(ins, ops[0].reg)] = (ops[1].imm + (path[n + 1].mnemonic == "ja"), n)
            if ins.mnemonic == "and" and len(ops) == 2 and ops[0].type == X86_OP_REG and \
                    ops[1].type == X86_OP_IMM and ops[1].imm > 0 and not (ops[1].imm & (ops[1].imm + 1)):
                bounds[canon(ins, ops[0].reg)] = (ops[1].imm + 1, n)
            if ins.mnemonic in ("mov", "movsxd", "movzx") and len(ops) == 2 and ops[0].type == X86_OP_REG and \
                    ops[1].type == X86_OP_REG and canon(ins, ops[1].reg) in bounds:
                # The bound carries over register copies: after `cmp r13d, N; ja; movsxd rax, r13d` the table is read with rax
                bounds[canon(ins, ops[0].reg)] = (bounds[canon(ins, ops[1].reg)][0], n)
            try:
                written = ins.regs_access()[1]
            except Exception:
                return []
            bases -= {canon(ins, r) for r in written}
        if load is None or len(path) - load[2] > 4:
            return []
        table, idx, at = load

        def bound_for(reg, before):
            b = bounds.get(reg)
            return b[0] if b and b[1] < before and before - b[1] <= 6 else None

        if byte is not None and byte[2] == idx and byte[3] < at:
            limit = bound_for(byte[1], byte[3])
            if not limit or limit > MAX_PATH_TABLE:
                return []
            raw = self._read_any(byte[0], limit)
            if len(raw) < limit:
                return []
            count = max(raw) + 1
        else:
            count = bound_for(idx, at)
            if not count or count > MAX_PATH_TABLE:
                return []
        out = []
        for i in range(count):
            rva = self.pe.u32_rva(table - self.pe.base + 4 * i)
            if rva is None or not self.pe.exec_range(self.pe.base + rva):
                return []
            out.append(self.pe.base + rva)
        return out

    @staticmethod
    def _same_reg(ins, a, b):
        return _canon(ins.reg_name(a)) == _canon(ins.reg_name(b))

    def walk(self, va, starts):
        instructions, calls, tails = super().walk(va, starts)
        # The size upstream exports covers contiguous code only (allowing at most 32 bytes of padding).
        # Cases after an embedded jump table have been found by the CFG but do not fall inside that byte range.
        end, later = va, sorted(a for a in instructions if a > va)
        while True:
            while end in instructions:
                end += instructions[end].size
            i = bisect.bisect_left(later, end)
            if i == len(later) or later[i] - end > 32 or not self._padding(end, later[i]):
                break
            end = later[i]
        for ins in instructions.values():
            if ins.mnemonic == "jmp" and ins.operands and ins.operands[0].type == X86_OP_REG:
                for target in self.jump_table(instructions, ins):
                    if target in instructions and not va <= target < end:
                        self.detached_blocks.add(target)
                        calls.add(target)
            if ins.mnemonic == "lea" and len(ins.operands) == 2:
                # lea r, [rip+X] pointing into an executable section and outside this function's bytes: a function address being taken (callback tables,
                # function pointer assignments). Leaf functions without .pdata can only be found from here.
                op = ins.operands[1]
                if op.type == X86_OP_MEM and op.mem.base == X86_REG_RIP and not op.mem.index:
                    target = ins.address + ins.size + op.mem.disp
                    if self.pe.exec_range(target) and not va <= target < end and target not in self.chunks \
                            and not looks_like_string(self.pe.read(target, 256)):
                        self.address_taken.add(target)
                        calls.add(target)
                continue
            if ins.mnemonic not in ("call", "jmp") or len(ins.operands) != 1:
                continue
            op = ins.operands[0]
            if op.type != X86_OP_MEM or op.size != 8 or op.mem.base != X86_REG_RIP or op.mem.index:
                continue
            slot = ins.address + ins.size + op.mem.disp
            # PE64.read only reads executable sections; pointer slots are usually in .data / .rdata.
            offset = next((raw + slot - self.pe.base - rva
                           for _, rva, _, raw, size in self.pe.secs
                           if 0 <= slot - self.pe.base - rva <= size - 8), None)
            if offset is None or offset + 8 > len(self.pe.data):
                continue
            target = struct.unpack_from("<Q", self.pe.data, offset)[0]
            if not self.pe.exec_range(target):
                continue
            self.static_indirect.add((ins.address, slot, target))
            # The target needs its own entry, even if upstream marked the address as a chunk of another function.
            calls.add(target)
        return instructions, calls, tails


def switch_arm_entries(d, funcs):
    """Switch arms whose local label dispatch cannot reach them.

    MSVC splits a switch's cold arms into a separate .pdata chunk.  The chunk's
    `mov r32,[r14+rax*4+disp]; add rcx,r14; jmp rcx` table points back into the
    enclosing body, but the chunk was lifted as its own function and its local
    `_ljump` switch only covers its own byte range.  Give each such arm a
    dispatch entry of its own; entering it with the current CPU state is exactly
    what the table jump would have done.  The `cmp eax, imm; ja` guard bounds
    the table, so this is a precise read rather than a scan of unrelated data.
    """
    import capstone
    base = d.pe.base
    starts = sorted(funcs)
    md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    md.detail = True
    X = capstone.x86
    arms = set()

    def in_exec(va):
        return d.pe.exec_range(va) is not None

    for va in starts:
        size = funcs[va]["size"]
        if size <= 0 or size > 0x40000:
            continue
        code = d.pe.read(va, size)
        if not code:
            continue
        insns = list(md.disasm(code, va))
        for idx in range(2, len(insns)):
            ins = insns[idx]
            if ins.mnemonic != "jmp" or len(ins.operands) != 1 or \
                    ins.operands[0].type != X.X86_OP_REG:
                continue
            reg = ins.operands[0].reg
            add = insns[idx - 1]
            if add.mnemonic != "add" or len(add.operands) != 2 or \
                    add.operands[0].type != X.X86_OP_REG or add.operands[0].reg != reg or \
                    add.operands[1].type != X.X86_OP_REG:
                continue
            base_reg = add.operands[1].reg
            mv = insns[idx - 2]
            if mv.mnemonic != "mov" or len(mv.operands) != 2 or \
                    mv.operands[1].type != X.X86_OP_MEM:
                continue
            mem = mv.operands[1].mem
            if not mem.index or mem.scale != 4 or mem.base != base_reg:
                continue
            table = base + mem.disp
            if not in_exec(table):
                continue
            count = None
            for k in range(idx - 3, max(idx - 11, -1), -1):
                g = insns[k]
                if g.mnemonic == "cmp" and len(g.operands) == 2 and \
                        g.operands[0].type == X.X86_OP_REG and g.operands[1].type == X.X86_OP_IMM and \
                        g.operands[0].reg in (X.X86_REG_EAX, X.X86_REG_ECX, X.X86_REG_EDX,
                                              X.X86_REG_EBX, X.X86_REG_ESI, X.X86_REG_EDI, X.X86_REG_R8D):
                    count = g.operands[1].imm + 1
                    break
            if count is None or not 2 <= count <= 256:
                continue
            targets, ok = [], True
            for i in range(count):
                raw = d.pe.read(table + 4 * i, 4)
                if len(raw) < 4:
                    ok = False
                    break
                target = (base + struct.unpack("<i", raw)[0]) & 0xFFFFFFFFFFFFFFFF
                if not in_exec(target):
                    ok = False
                    break
                targets.append(target)
            if not ok or len(targets) < 2:
                continue
            for t in targets:
                if not va <= t < va + size:
                    arms.add(t)
    return arms


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("image", type=Path)
    ap.add_argument("-o", required=True, type=Path)
    ap.add_argument("--funcs-txt", required=True, type=Path)
    args = ap.parse_args()
    d = StaticIndirectDisassembler(args.image.read_bytes())
    funcs = d.find_functions()
    arms = switch_arm_entries(d, funcs)
    added = 0
    if arms:
        bounds = sorted(set(funcs) | arms | d.pe.pdata()[0])
        text_hi = max(e[1] for e in d.pe.exec)
        for a in sorted(arms):
            if a in funcs:
                continue
            i = bisect.bisect_right(bounds, a)
            end = bounds[i] if i < len(bounds) else text_hi
            size = min(end - a, 0x400)
            if size > 0:
                funcs[a] = {"address": a, "size": size, "name": "sub_%X_arm" % a}
                added += 1
    print(f"[catalog] switch arms outside their function: {len(arms)} ({added} new entries)")
    rows = sorted(funcs.values(), key=lambda f: f["address"])
    args.o.write_text(json.dumps({"exe": args.image.name, "image_base": d.pe.base,
                                 "functions": rows, "static_indirect": sorted(d.static_indirect),
                                 "data_pointer_candidates": sorted(d.data_pointers),
                                 "detached_blocks": sorted(d.detached_blocks),
                                 "address_taken": sorted(d.address_taken)}, indent=0),
                      encoding="utf-8")
    args.funcs_txt.write_text("".join("0x%X %x %s\n" % (f["address"], f["size"], f["name"])
                                       for f in rows if f["size"]), encoding="utf-8")
    print(f"[catalog] {len(rows)} functions; {len(d.static_indirect)} static indirect references; "
          f"{len(d.data_pointers)} data pointer candidates; "
          f"{len(d.detached_blocks)} detached switch blocks; {len(d.address_taken)} address-taken code targets")


if __name__ == "__main__":
    main()

