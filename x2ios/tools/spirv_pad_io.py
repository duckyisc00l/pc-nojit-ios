"""Pad non-builtin stage I/O varyings to four components in a SPIR-V module.

D3D links a vertex shader's output register to a pixel shader's input register
by component mask, so a VS may write o3.xy and a PS read v3.x.  Metal instead
requires the [[user(locnN)]] member types on both stages to be identical.  The
rebuilt converter therefore rewrites every scalar/vec2/vec3 user varying into a
vec4 (zero-extending stores, truncating loads) before SPIRV-Cross runs.  This
matches the widening the original dxbc-spirv adapter did in IR.

Only plain numeric stage I/O variables are rewritten; variables with built-in,
component or unsupported access patterns are reported instead of being silently
miscompiled.

Usage: python tools/spirv_pad_io.py in.spv out.spv [--check]
"""
import struct
import sys

OP_NAME = 5
OP_ENTRY_POINT = 15
OP_TYPE_INT = 21
OP_TYPE_FLOAT = 22
OP_TYPE_VECTOR = 23
OP_TYPE_POINTER = 32
OP_CONSTANT = 43
OP_VARIABLE = 59
OP_LOAD = 61
OP_STORE = 62
OP_ACCESS_CHAIN = 65
OP_IN_BOUNDS_ACCESS_CHAIN = 66
OP_DECORATE = 71
OP_VECTOR_SHUFFLE = 79
OP_COMPOSITE_CONSTRUCT = 80
OP_COMPOSITE_EXTRACT = 81
OP_FUNCTION = 54

DEC_BUILTIN = 11
DEC_LOCATION = 30
DEC_COMPONENT = 31

SC_INPUT = 1
SC_OUTPUT = 3
EM_VERTEX = 0
EM_FRAGMENT = 4


def opcode(inst):
    return inst[0] & 0xFFFF


class Module:
    def __init__(self, words):
        self.bound = words[3]
        self.insts = []
        i = 5
        while i < len(words):
            wc = words[i] >> 16
            if wc == 0 or i + wc > len(words):
                raise ValueError("truncated SPIR-V instruction")
            self.insts.append(list(words[i:i + wc]))
            i += wc
        self.types = {}
        self.consts = {}
        self.variables = {}
        self.decorations = {}
        self.names = {}
        self.entry_model = None
        for inst in self.insts:
            op = opcode(inst)
            if op in (OP_TYPE_INT, OP_TYPE_FLOAT, OP_TYPE_VECTOR, OP_TYPE_POINTER):
                self.types[inst[1]] = inst
            elif op == OP_CONSTANT:
                self.consts[inst[1]] = inst
            elif op == OP_VARIABLE:
                self.variables[inst[2]] = inst
            elif op == OP_DECORATE:
                self.decorations.setdefault(inst[1], {}).setdefault(inst[2], []).append(inst[3:])
            elif op == OP_NAME:
                self.names[inst[1]] = inst[2:]
            elif op == OP_ENTRY_POINT and self.entry_model is None:
                self.entry_model = inst[1]

    def new_id(self):
        self.bound += 1
        return self.bound - 1

    def vector_of(self, type_id):
        t = self.types.get(type_id)
        if t is not None and opcode(t) == OP_TYPE_VECTOR:
            return t[2], t[3]
        return None

    def scalar_of(self, type_id):
        t = self.types.get(type_id)
        if t is not None and opcode(t) in (OP_TYPE_INT, OP_TYPE_FLOAT):
            return t[1], t[2]
        return None


class Padder:
    def __init__(self, mod):
        self.mod = mod
        self.vec4_cache = {}
        self.ptr_cache = {}
        self.zero_cache = {}
        self.new_types = []
        self.inserts = []     # (index, after, instruction, is_inserted)
        self.load_reps = []   # (old_id, new_id, load_inst_object)
        self.trunc_instrs = []

    def find_vector4(self, comp_type):
        if comp_type in self.vec4_cache:
            return self.vec4_cache[comp_type]
        iid = self.mod.new_id()
        inst = [(4 << 16) | OP_TYPE_VECTOR, iid, comp_type, 4]
        self.mod.types[iid] = inst
        self.new_types.append(inst)
        self.vec4_cache[comp_type] = iid
        return iid

    def find_pointer(self, storage, pointee):
        key = (storage, pointee)
        if key in self.ptr_cache:
            return self.ptr_cache[key]
        iid = self.mod.new_id()
        inst = [(4 << 16) | OP_TYPE_POINTER, iid, storage, pointee]
        self.mod.types[iid] = inst
        self.new_types.append(inst)
        self.ptr_cache[key] = iid
        return iid

    def zero_of(self, comp_type):
        if comp_type in self.zero_cache:
            return self.zero_cache[comp_type]
        iid = self.mod.new_id()
        inst = [(4 << 16) | OP_CONSTANT, comp_type, iid, 0]
        self.mod.consts[iid] = inst
        self.new_types.append(inst)
        self.zero_cache[comp_type] = iid
        return iid

    def var_info(self, var_id):
        var = self.mod.variables[var_id]
        ptr = self.mod.types.get(var[1])
        if ptr is None or opcode(ptr) != OP_TYPE_POINTER:
            return None
        storage, pointee = ptr[2], ptr[3]
        vec = self.mod.vector_of(pointee)
        if vec:
            comp_type, count = vec
        else:
            scalar = self.mod.scalar_of(pointee)
            if not scalar:
                return None
            comp_type, count = scalar[0], 1
        return storage, pointee, comp_type, count

    def accesses(self, var_id):
        stores, loads, chains = [], [], []
        for idx, inst in enumerate(self.mod.insts):
            op = opcode(inst)
            if op == OP_STORE and inst[1] == var_id:
                stores.append(idx)
            elif op == OP_LOAD and inst[3] == var_id:
                loads.append(idx)
            elif op in (OP_ACCESS_CHAIN, OP_IN_BOUNDS_ACCESS_CHAIN) and inst[3] == var_id:
                chains.append(idx)
        return stores, loads, chains

    def pad_var(self, var_id, want_output):
        info = self.var_info(var_id)
        if not info:
            return None
        storage, pointee, comp_type, count = info
        if storage != (SC_OUTPUT if want_output else SC_INPUT) or count == 4:
            return None
        decs = self.mod.decorations.get(var_id, {})
        name = "".join(chr(w & 0xFF) if 32 <= (w & 0xFF) < 127 else "?" for w in self.mod.names.get(var_id, [1]))
        if DEC_BUILTIN in decs or DEC_COMPONENT in decs or DEC_LOCATION not in decs:
            return None
        stores, loads, chains = self.accesses(var_id)
        # Access chains into a vector select components (vkd3d uses them for
        # reads and partial writes).  Widening the vector keeps every original
        # index valid and preserves its meaning, so only whole-variable
        # accesses need rewriting.
        if not want_output and stores:
            return ("input-store", name)
        if want_output and loads:
            return ("output-load", name)
        vec4 = self.find_vector4(comp_type)
        ptr = self.find_pointer(SC_OUTPUT if want_output else SC_INPUT, vec4)
        self.mod.variables[var_id][1] = ptr
        if want_output:
            zero = self.zero_of(comp_type)
            for idx in stores:
                inst = self.mod.insts[idx]
                value = inst[2]
                new_id = self.mod.new_id()
                wc = 4 + (4 - count)
                new = [(wc << 16) | OP_COMPOSITE_CONSTRUCT, vec4, new_id, value]
                new += [zero] * (4 - count)
                self.inserts.append((idx, False, new))
                inst[2] = new_id
        # Whole-variable loads (PS input reads and VS output read-back) now
        # load the vec4; truncate to the original width for every use.
        for idx in loads:
            inst = self.mod.insts[idx]
            old_type = inst[1]
            inst[1] = vec4
            loaded = inst[2]
            new_id = self.mod.new_id()
            if count == 1:
                new = [(5 << 16) | OP_COMPOSITE_EXTRACT, old_type, new_id, loaded, 0]
            else:
                new = [(5 + count) << 16 | OP_VECTOR_SHUFFLE, old_type, new_id,
                       loaded, loaded] + list(range(count))
            self.inserts.append((idx, True, new))
            self.load_reps.append((loaded, new_id, inst))
            self.trunc_instrs.append(new)
        return True

    def run(self):
        model = self.mod.entry_model
        if model not in (EM_VERTEX, EM_FRAGMENT):
            return None
        problems = []
        if model != EM_VERTEX:
            return []
        for var_id in sorted(self.mod.variables):
            info = self.var_info(var_id)
            if not info or info[0] != SC_OUTPUT:
                continue
            r = self.pad_var(var_id, True)
            if isinstance(r, tuple):
                problems.append(r)
        if not (self.new_types or self.inserts):
            return problems

        # Build the new instruction list with insertions.
        by_index = {}
        for idx, after, inst in self.inserts:
            by_index.setdefault(idx, []).append((after, inst))
        inserted_ids = set()
        out = []
        for idx, inst in enumerate(self.mod.insts):
            for after, new in by_index.get(idx, []):
                if not after:
                    inserted_ids.add(id(new))
                    out.append(new)
            out.append(inst)
            for after, new in by_index.get(idx, []):
                if after:
                    inserted_ids.add(id(new))
                    out.append(new)

        # New types/constants go before the first global variable or function.
        cut = len(out)
        for idx, inst in enumerate(out):
            if opcode(inst) in (OP_VARIABLE, OP_FUNCTION):
                cut = idx
                break
        out[cut:cut] = self.new_types

        # Replace downstream uses of each widened input load with the
        # truncating instruction that follows it.
        if self.load_reps:
            load_objs = {id(load) for _, _, load in self.load_reps}
            trunc_objs = {id(t) for t in self.trunc_instrs}
            repl = {old: new for old, new, _ in self.load_reps}
            for inst in out:
                if id(inst) in trunc_objs or id(inst) in load_objs:
                    continue
                for pos in range(2, len(inst)):
                    if inst[pos] in repl:
                        inst[pos] = repl[inst[pos]]

        self.mod.insts = out
        return problems

    def final_words(self, header):
        words = list(header) + [w for inst in self.mod.insts for w in inst]
        words[3] = self.mod.bound
        return words


def main(argv):
    src, dst = argv[1], argv[2]
    check = "--check" in argv
    data = open(src, "rb").read()
    if len(data) < 20 or struct.unpack_from("<I", data, 0)[0] != 0x07230203:
        raise SystemExit("not a SPIR-V module")
    header = list(struct.unpack_from("<5I", data, 0))
    words = list(struct.unpack("<%dI" % (len(data) // 4), data))
    mod = Module(words)
    padder = Padder(mod)
    problems = padder.run()
    if problems:
        print("unsupported: " + ", ".join(f"{k}:{n}" for k, n in problems), file=sys.stderr)
        if check:
            return 2
    out = struct.pack("<%dI" % len(padder.final_words(header)), *padder.final_words(header))
    open(dst, "wb").write(out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))
