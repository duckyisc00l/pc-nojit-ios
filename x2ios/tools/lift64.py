"""Pinned pcrecomp generator adapter: C SEH metadata, setjmp callers and host landing pads.

The upstream checkout stays unchanged. Handler identification follows imported
names, or the static handler's dispatcher-field accesses and RtlUnwindEx call.
The scope table is validated before any address becomes a generated entry.
"""
import bisect
import os
import re
import struct
import sys
from pathlib import Path

import capstone
import pefile

ROOT = Path(__file__).resolve().parents[1]
UP = ROOT / "build/upstream/pcrecomp/tools/lift"
sys.path.insert(0, str(UP))
import generate64 as upstream
import lift64_cpu as upstream_cpu
sys.path.insert(0, str(ROOT / "tools"))
import lift_fixes

lift_fixes.apply(upstream_cpu)

X86 = capstone.x86
STATS = {"register switches": 0, "switch functions without local dispatch": 0,
         "functions with local dispatch": 0, "indirect tail jumps": 0,
         "flag stores restricted": 0, "flag computations removed": 0}
_FAMILIES = [("rax", "eax", "ax", "al", "ah"), ("rcx", "ecx", "cx", "cl", "ch"),
             ("rdx", "edx", "dx", "dl", "dh"), ("rbx", "ebx", "bx", "bl", "bh"),
             ("rsp", "esp", "sp", "spl"), ("rbp", "ebp", "bp", "bpl"),
             ("rsi", "esi", "si", "sil"), ("rdi", "edi", "di", "dil"),
             *[(f"r{i}", f"r{i}d", f"r{i}w", f"r{i}b") for i in range(8, 16)]]
FAMILY = {n: f for f in _FAMILIES for n in f}


# ---------------------------------------------------------------- flag liveness
# Arithmetic flags in their EFLAGS bit positions (x2_lifted.h X2F_*).
FL = {"CF": 0x1, "PF": 0x4, "AF": 0x10, "ZF": 0x40, "SF": 0x80, "OF": 0x800}
FL_ALL = sum(FL.values())
_FL_READ = [(getattr(X86, f"X86_EFLAGS_{k}_{f}"), b) for f, b in FL.items() for k in ("TEST", "PRIOR")]
_FL_WRITE = [(getattr(X86, f"X86_EFLAGS_{k}_{f}"), b) for f, b in FL.items()
             for k in ("MODIFY", "RESET", "SET", "UNDEFINED")]
# Flag helpers of cpu64.h whose stores x2_lifted.h can restrict to a mask, with
# the flags each one writes.
FLAG_HELPERS = {"flags_add": FL_ALL, "flags_sub": FL_ALL, "flags_logicz": FL_ALL & ~FL["AF"],
                "flags_incs": FL_ALL & ~FL["CF"], "flags_decs": FL_ALL & ~FL["CF"]}
_HELPER_RE = re.compile(r"\b(flags_(?:add|sub|logicz|incs|decs))\(c, ")
_FLAG_READ_RE = re.compile(r"c->(cf|pf|af|zf|sf|of)\b(?!\s*=[^=])")
_RETS = ("ret", "retn", "retf", "iret", "iretd", "iretq", "hlt", "ud2", "int3")


def flag_liveness(lf, insns, texts, known):
    """Arithmetic flags live after each instruction (address -> mask).

    Reads come from capstone (TEST/PRIOR) and from the lifted text itself;
    writes are only trusted where the lifted text calls one of FLAG_HELPERS
    unconditionally, so an instruction the analysis does not understand keeps
    every earlier flag store.  Function boundaries follow the Win64 ABI: flags
    are dead at ret, after a call returns and at a jump to another function's
    entry.  Any other exit (a branch out of the extent, an unrecovered
    indirect jump, falling off the end) keeps all flags live."""
    idx = {ins.address: k for k, ins in enumerate(insns)}
    n = len(insns)
    reads, kills, succ, exit_live = [0] * n, [0] * n, [()] * n, [0] * n
    for k, ins in enumerate(insns):
        m = ins.mnemonic.split()[-1] if ins.mnemonic else ""
        text = texts[k]
        try:
            e = ins.eflags
        except capstone.CsError:
            e = None
        r = FL_ALL if e is None else sum(b for bit, b in _FL_READ if e & bit)
        for f in _FLAG_READ_RE.findall(text):
            r |= FL[f.upper()]
        if "TODO" in text or "todo" in text or m in ("pushf", "pushfq", "pushfd", "lahf"):
            r = FL_ALL
        helpers = _HELPER_RE.findall(text)
        if (len(helpers) == 1 and not ins.mnemonic.startswith("rep")
                and not re.search(r"\b(?:if|while|for)\s*\(|\?", text)):
            kills[k] = FLAG_HELPERS[helpers[0]]
        reads[k] = r
        nxt = (k + 1,) if k + 1 < n else ()
        fall_off = k + 1 >= n
        if m in _RETS:
            succ[k] = ()
        elif m == "call":
            kills[k], reads[k] = FL_ALL, r      # the callee clobbers the flags
            succ[k] = nxt
            exit_live[k] = FL_ALL if fall_off else 0
        elif m == "jmp":
            op = ins.operands[0] if ins.operands else None
            if op is not None and op.type == X86.X86_OP_IMM:
                if op.imm in idx:
                    succ[k] = (idx[op.imm],)
                elif op.imm not in known:
                    exit_live[k] = FL_ALL
            elif ins.address in lf.jumptables or ins.address in lf.reg_switches:
                tg = lf.jumptables.get(ins.address) or lf.reg_switches.get(ins.address)
                succ[k] = tuple(idx[t] for t in set(tg) if t in idx)
                if any(t not in idx for t in tg):
                    exit_live[k] = FL_ALL
            elif ins.address not in lf.tail_jumps:
                exit_live[k] = FL_ALL           # unrecovered local jump
        elif m.startswith("j") or m.startswith("loop"):
            op = ins.operands[0] if ins.operands else None
            tgt = (idx[op.imm],) if op is not None and op.type == X86.X86_OP_IMM and op.imm in idx else ()
            if not tgt:
                exit_live[k] = FL_ALL
            succ[k] = nxt + tgt
            if fall_off:
                exit_live[k] = FL_ALL
        else:
            succ[k] = nxt
            if fall_off:
                exit_live[k] = FL_ALL
    live_in, live_out = [0] * n, [0] * n
    changed = True
    while changed:
        changed = False
        for k in range(n - 1, -1, -1):
            out = exit_live[k]
            for s in succ[k]:
                out |= live_in[s]
            inn = reads[k] | (out & ~kills[k])
            if out != live_out[k] or inn != live_in[k]:
                live_out[k], live_in[k], changed = out, inn, True
    return {ins.address: live_out[k] for k, ins in enumerate(insns)}, kills


def mask_flags(text_lines, live_out):
    """Restrict the flag helpers of one instruction to the flags still live
    after it (flags_X(c, ...) -> flags_X_m(mask, c, ...)).  Flags the
    instruction's own text reads stay stored: a rep scas/cmps loop tests ZF
    after each step."""
    own = 0
    for line in text_lines:
        for f in _FLAG_READ_RE.findall(line):
            own |= FL[f.upper()]

    def sub(m):
        mask = FLAG_HELPERS[m.group(1)] & (live_out | own)
        if mask == FLAG_HELPERS[m.group(1)]:
            return m.group(0)
        STATS["flag stores restricted"] += 1
        if not mask:
            STATS["flag computations removed"] += 1
        return f"{m.group(1)}_m(0x{mask:X}u, c, "
    return [_HELPER_RE.sub(sub, line) for line in text_lines]


# ---------------------------------------------------------- register localization
# A lifted function works on a CPU record that is a local of its own; the
# caller's record is read at entry and written back around the calls that can
# reach other code (dispatch, a direct call to another lifted function) and at
# return.  Guest loads are acquire atomics and stack accesses are byte copies,
# and the compiler must assume either can change any memory whose address
# escaped -- which the incoming CPU record has.  A local whose address only
# reaches inlined helpers cannot be changed by them, so register and flag
# values stay in host registers across guest memory accesses.  The SSE
# registers are not part of it (see localize).
#
# Each exit writes back only the fields that may have changed since the
# record was last in step with the caller's (entry, or the previous call):
# sync_marks() follows the function's control flow and tags every exit with
# that set, localize() turns the tags into stores.  Not done for functions
# with landing frames (setjmp): values set after the setjmp would be lost on
# the longjmp back.  X2_LIFT_LOCAL=0 turns it off.
GPRS = ("rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        *[f"r{i}" for i in range(8, 16)])
FIELDS = (*GPRS, "rip", "cf", "zf", "sf", "of", "pf", "af", "mxcsr", *[f"xmm[{i}]" for i in range(16)])
FIELD_BIT = {f: 1 << i for i, f in enumerate(FIELDS)}
LOCAL = os.environ.get("X2_LIFT_LOCAL", "1") != "0"
# X2_LIFT_FLAGS=0 keeps every flag store (no liveness masking); X2_LIFT_VECTOR=0
# keeps upstream's lane-wise SSE.  Both exist to bisect a wrong result down to
# one of our own passes.
FLAGS_MASK = os.environ.get("X2_LIFT_FLAGS", "1") != "0"
VECTOR = os.environ.get("X2_LIFT_VECTOR", "1") != "0"
# Calls that leave the function (X2_DIRECT is what main() makes of a literal
# dispatch target).
_ESCAPES = ("dispatch", "dispatch_jmp", "x2_bad_tail_jump", "X2_DIRECT")
_FIELD_RE = re.compile(r"\bc->(\w+)(?:\[(\d+)\])?")
_FIELD_WRITE_RES = (
    re.compile(r"\bc->(\w+)(?:\[(\d+)\])?(?:\.\w+(?:\[\d+\])?)?\s*(?:[-+*/%|&^]|<<|>>)?=(?!=)"),
    re.compile(r"\bSET\w+\(c->(\w+)()"),
    re.compile(r"&c->(\w+)(?:\[(\d+)\])?"),
    re.compile(r"\bc->(\w+)(?:\[(\d+)\])?\s*(?:\+\+|--)"),
    re.compile(r"(?:\+\+|--)c->(\w+)(?:\[(\d+)\])?"),
    re.compile(r"\bX2_P[SQ]_\w+\(c->(\w+)(?:\[(\d+)\])?"),   # vector macros write their first operand
)
_HELPER_CALL_RE = re.compile(r"\b(\w+)\((?:(0x[0-9A-Fa-f]+)u, )?c[,)]")
_EVENT_RE = re.compile(r"\b(?P<esc>dispatch|dispatch_jmp|x2_bad_tail_jump)\(|\b(?P<ret>return;)"
                       r"|\bgoto (?P<goto>L_[0-9A-F]+|_ljump);")
_FN_RE = re.compile(r"^void (\w+)\(CPU \*X2_RESTRICT c\)\n\{\n(.*?)^\}\n", re.S | re.M)
_MASKED = {"flags_logicz_m": 0, "flags_add_m": 0, "flags_sub_m": 0,
           "flags_incs_m": FL["CF"], "flags_decs_m": FL["CF"]}
_HELPERS = None


def helper_fields():
    """Fields of CPU each inline helper taking `CPU *c` may touch (cpu64.h,
    x2_lifted.h), followed through the helpers it calls with c."""
    global _HELPERS
    if _HELPERS is not None:
        return _HELPERS
    bodies = {}
    for h in (UP.parents[1] / "runtime/recomp64_cpu/cpu64.h", ROOT / "runtime/pcrecomp/x2_lifted.h"):
        text = Path(h).read_text()
        for m in re.finditer(r"static inline [^;{(]*?\b(\w+)\(CPU \*c\b[^)]*\)\s*\{", text):
            depth, i = 1, m.end()
            while depth:
                depth += {"{": 1, "}": -1}.get(text[i], 0)
                i += 1
            bodies[m.group(1)] = text[m.end():i]
    fields = {}

    def visit(name, seen):
        if name in fields:
            return fields[name]
        seen.add(name)
        out = {f for f, _ in _FIELD_RE.findall(bodies[name])}
        for callee, _ in _HELPER_CALL_RE.findall(bodies[name]):
            if callee in bodies and callee not in seen:
                out |= visit(callee, seen)
        fields[name] = out
        return out
    for n in bodies:
        visit(n, set())
    _HELPERS = fields
    return fields


def _bits(names):
    m = 0
    for n in names:
        if n not in FIELD_BIT:
            raise ValueError(f"CPU field {n!r} is not localized")
        m |= FIELD_BIT[n]
    return m


def _helper_bits(text):
    m = 0
    for callee, mask in _HELPER_CALL_RE.findall(text):
        if callee in _ESCAPES:
            continue
        if callee in _MASKED:
            k = int(mask, 16) & ~_MASKED[callee]
            m |= _bits(f.lower() for f, b in FL.items() if k & b)
            continue
        fs = helper_fields().get(callee)
        if fs is None:
            raise ValueError(f"{callee}(c, ...) is neither an inline helper nor a known exit")
        m |= _bits(fs)
    return m


def written_bits(text):
    """Fields a piece of lifted C may change."""
    names = set()
    for rx in _FIELD_WRITE_RES:
        for f, n in rx.findall(text):
            names.add(f"{f}[{n}]" if n else f)
    return _bits(names) | _helper_bits(text)


def touched_bits(text):
    return _bits(f"{f}[{n}]" if n else f for f, n in _FIELD_RE.findall(text)) | _helper_bits(text)


def _close(text, i):
    """Index just past the parenthesis closing the one before i."""
    depth = 1
    while depth:
        depth += {"(": 1, ")": -1}.get(text[i], 0)
        i += 1
    return i


def sync_marks(insns, texts, labels):
    """Tag each exit of one function with the fields to write back there:
    X2_SYNC(mask) before a call that leaves, X2_RET(mask) before return.
    Over-approximates (an extra store is harmless, a missing one is not):
    every goto and fall-through is an edge, a jump through _ljump reaches
    every label.  Returns (tagged texts, mask at a fall-through past the end,
    mask at the _ljump default exit)."""
    n = len(insns)
    index = {ins.address: k for k, ins in enumerate(insns)}
    LJ = n                          # the _ljump switch
    din = [0] * (n + 1)
    din[0] = FIELD_BIT["rip"]       # the entry's c->rip store
    no_fall = {"jmp", "ret", "retn", "retf", "iret", "iretd", "iretq", "hlt"}
    events = []
    for ins, text in zip(insns, texts):
        evs, pos = [], 0
        for m in _EVENT_RE.finditer(text):
            if m.start() < pos:
                continue
            end = _close(text, m.end()) if m.group("esc") else m.end()
            kind = "esc" if m.group("esc") else "ret" if m.group("ret") else m.group("goto")
            evs.append((m.start(), kind, written_bits(text[pos:end])))
            pos = end
        last = ins.mnemonic.split()[-1]
        events.append((evs, written_bits(text[pos:]), last == "call", last not in no_fall,
                       FIELD_BIT["rip"] if ins.address in labels else 0))
    sites = {}
    tail = 0
    work = list(range(n - 1, -1, -1))
    queued = set(work)

    def flow(j, m):
        if din[j] | m != din[j]:
            din[j] |= m
            if j not in queued:
                queued.add(j)
                work.append(j)
    while work:
        k = work.pop()
        queued.discard(k)
        if k == LJ:
            for a in labels:
                if a in index:
                    flow(index[a], din[LJ])
            continue
        evs, rest, call, fall, lab = events[k]
        cur = din[k] | lab
        for i, (s, kind, w) in enumerate(evs):
            cur |= w
            if kind in ("esc", "ret"):
                sites[(k, i)] = cur
                if kind == "esc" and call:
                    cur = 0         # the call returns with both records equal
            elif kind == "_ljump":
                flow(LJ, cur)
            elif int(kind[2:], 16) in index:
                flow(index[int(kind[2:], 16)], cur)
        cur |= rest
        if fall:
            if k + 1 < n:
                flow(k + 1, cur)
            else:
                tail |= cur
    out = []
    for k, text in enumerate(texts):
        parts, pos = [], 0
        for i, (s, kind, w) in enumerate(events[k][0]):
            if kind in ("esc", "ret"):
                parts.append(text[pos:s])
                parts.append("%s(0x%X) " % ("X2_SYNC" if kind == "esc" else "X2_RET", sites.get((k, i), 0)))
                pos = s
        parts.append(text[pos:])
        out.append("".join(parts))
    return out, tail, din[LJ]


_MARK_RE = re.compile(r"X2_(SYNC|RET)\(0x([0-9A-F]+)\) ")
_SYNC_RE = re.compile(r"X2_SYNC\(0x([0-9A-F]+)\) (X2_DIRECT|dispatch|dispatch_jmp|x2_bad_tail_jump)\(")
_RET_RE = re.compile(r"X2_RET\(0x([0-9A-F]+)\) return;")


LOCAL_FIELDS = tuple(f for f in FIELDS if not f.startswith("xmm"))


XMM_BITS = sum(FIELD_BIT[f] for f in FIELDS if f.startswith("xmm"))
# X2_LIFT_LEAF_XMM=0 keeps every function's SSE registers in the caller's record.
LEAF_XMM = os.environ.get("X2_LIFT_LEAF_XMM", "1") != "0"
LEAF_STATS = {"leaf functions with local SSE registers": 0}


def _stores(mask, fields=LOCAL_FIELDS):
    s = ", ".join(f"gc->{f} = _l.{f}" for f in fields if mask & FIELD_BIT[f])
    return "(%s)" % s if s else "(void)0"


def localize(text):
    """Rewrite the tagged functions of one translation unit to work on a
    local CPU record; untagged ones (landing frames) keep the caller's.
    Returns (text, functions rewritten)."""
    count = 0

    def one(m):
        nonlocal count
        name, body = m.group(1), m.group(2)
        if "X2_SYNC(" not in body and "X2_RET(" not in body:
            return m.group(0)       # landing frame, or not from _lift_body
        # SSE registers stay in the caller's record: as locals the sixteen of
        # them split into up to 64 float lanes, more than the host has
        # registers, and the spills cost more than the record accesses saved
        # (measured on recomp_funcs_0217.c: text +67% instead of -8%).
        #
        # A leaf -- no call or jump leaves it -- is the exception: with packed
        # SSE written as vector operations (vectorize_sse) its registers stay
        # whole NEON registers, and nothing but its returns has to see them.
        # Every SSE register it touches is loaded at entry and stored at every
        # return (touched, not only written: a store of an unchanged value is
        # harmless, a missed write is not).
        leaf = LEAF_XMM and not _SYNC_RE.search(body)
        xmm = touched_bits(body) & XMM_BITS if leaf else 0
        if xmm:
            LEAF_STATS["leaf functions with local SSE registers"] += 1
        else:
            body = re.sub(r"(?<!\w)c->xmm\[", "gc->xmm[", body)
        fields = FIELDS if xmm else LOCAL_FIELDS
        out, pos = [], 0
        for s in _SYNC_RE.finditer(body):
            if s.start() < pos:
                raise ValueError(f"{name}: nested exit")
            end = _close(body, s.end())
            args = body[s.end():end - 1]
            if s.group(2) == "X2_DIRECT":
                call = "X2_DIRECT_G(gc, %s)" % args
            else:
                if not args.startswith("c, "):
                    raise ValueError(f"{name}: {body[s.start():end]}")
                call = "%s(gc, %s)" % (s.group(2), args[3:])
            out.append(body[pos:s.start()])
            # A call followed by return leaves the caller's record as the
            # callee left it.
            r = re.match(r";\s*X2_RET\(0x[0-9A-F]+\) return;", body[end:])
            if r:
                out.append("(%s, %s); return;" % (_stores(int(s.group(1), 16)), call))
                pos = end + r.end()
            else:
                out.append("(%s, %s, X2_LIN)" % (_stores(int(s.group(1), 16)), call))
                pos = end
        out.append(body[pos:])
        body = _RET_RE.sub(lambda r: "{ %s; return; }" % _stores(int(r.group(1), 16) | xmm, fields), "".join(out))
        if _MARK_RE.search(body):
            raise ValueError(f"{name}: unresolved tag {_MARK_RE.search(body).group(0)}")
        # Every exit must now take the caller's record: one still passing c
        # would hand the callee this function's local.
        bad = re.search(r"\b(?:dispatch|dispatch_jmp|x2_bad_tail_jump)\(c\b|\bX2_DIRECT\(", body)
        if bad:
            raise ValueError(f"{name}: exit without write-back: {body[bad.start():bad.start() + 60]}")
        loads = touched_bits(body)
        lin = ", ".join(f"_l.{f} = gc->{f}" for f in fields if loads & FIELD_BIT[f]) or "(void)0"
        count += 1
        return ("#define X2_LIN (%s)\nvoid %s(CPU *X2_RESTRICT gc)\n{\n    CPU _l, *const c = &_l;\n"
                "    X2_LIN;\n%s}\n#undef X2_LIN\n") % (lin, name, body)
    text = _FN_RE.sub(one, text)
    if _MARK_RE.search(text):
        raise ValueError(f"write-back tag outside a recognised function: {_MARK_RE.search(text).group(0)}")
    return text, count


# Packed SSE lane patterns as upstream emits them, rewritten to the vector
# macros of x2_lifted.h.  Each pattern spells out all four lanes with the same
# operator, so the rewrite is exact; anything else is left alone.
_VX = r"(c->xmm\[\d+\])"
_V_ARITH = re.compile(r"\{ XMM _s = ([^;]+); " + _VX + r"\.f32\[0\] = \2\.f32\[0\] ([-+*/]) _s\.f32\[0\]; "
                      r"\2\.f32\[1\] = \2\.f32\[1\] \3 _s\.f32\[1\]; \2\.f32\[2\] = \2\.f32\[2\] \3 _s\.f32\[2\]; "
                      r"\2\.f32\[3\] = \2\.f32\[3\] \3 _s\.f32\[3\]; \}")
_V_SHUF = re.compile(r"\{ XMM _d = " + _VX + r", _s = ([^;]+?); \1\.u32\[0\] = _d\.u32\[(\d)\]; "
                     r"\1\.u32\[1\] = _d\.u32\[(\d)\]; \1\.u32\[2\] = _s\.u32\[(\d)\]; \1\.u32\[3\] = _s\.u32\[(\d)\]; \}")
_V_BIT = re.compile(r"\{ XMM _s = ([^;]+); " + _VX + r"\.u64\[0\] ([&|^])= _s\.u64\[0\]; \2\.u64\[1\] \3= _s\.u64\[1\]; \}")
_V_ANDN = re.compile(r"\{ XMM _s = ([^;]+); " + _VX + r"\.u64\[0\] = ~\2\.u64\[0\] & _s\.u64\[0\]; "
                     r"\2\.u64\[1\] = ~\2\.u64\[1\] & _s\.u64\[1\]; \}")
_V_CMP = re.compile(r"\{ XMM _s = ([^;]+); " + "".join(
    r"\{ float _a = %s\.f32\[%d\], _b = _s\.f32\[%d\]; %s\.u32\[%d\] = \(%s\) \? 0xFFFFFFFFu : 0u; \} "
    % ((_VX, 0, 0, r"\2", 0, r"([^?]*?)") if i == 0 else (r"\2", i, i, r"\2", i, r"\3")) for i in range(4)) + r"\}")
_V_REL = re.compile(r"_a (<|<=|==|!=) _b|!\(_a (<|<=) _b\)")
VECTOR_STATS = {"arith": 0, "shuf": 0, "bit": 0, "andn": 0, "cmp": 0}


def vectorize_sse(text):
    def arith(m):
        VECTOR_STATS["arith"] += 1
        return "{ XMM _s = %s; X2_PS_OP(%s, %s, _s); }" % (m.group(1), m.group(2), m.group(3))

    def shuf(m):
        VECTOR_STATS["shuf"] += 1
        d, s, a, b, c2, e = m.groups()
        return "{ XMM _d = %s, _s = %s; X2_PS_SHUF(%s, _d, _s, %s, %s, %s, %s); }" % (d, s, d, a, b, c2, e)

    def bit(m):
        VECTOR_STATS["bit"] += 1
        return "{ XMM _s = %s; X2_PQ_OP(%s, %s, _s); }" % (m.group(1), m.group(2), m.group(3))

    def andn(m):
        VECTOR_STATS["andn"] += 1
        return "{ XMM _s = %s; X2_PQ_ANDN(%s, _s); }" % (m.group(1), m.group(2))

    def cmp(m):
        r = _V_REL.fullmatch(m.group(3))
        if not r:
            return m.group(0)
        VECTOR_STATS["cmp"] += 1
        if r.group(1):
            return "{ XMM _s = %s; X2_PS_CMP(%s, %s, _s); }" % (m.group(1), m.group(2), r.group(1))
        return "{ XMM _s = %s; X2_PS_NCMP(%s, %s, _s); }" % (m.group(1), m.group(2), r.group(2))
    if "XMM _" not in text:
        return text
    for pat, fn in ((_V_ARITH, arith), (_V_SHUF, shuf), (_V_BIT, bit), (_V_ANDN, andn), (_V_CMP, cmp)):
        text = pat.sub(fn, text)
    return text


def _writes(lf, insn, family):
    try:
        _, written = insn.regs_access()
    except capstone.CsError:
        return True
    return any(lf.rname(r) in family for r in written)


def _reg(lf, op):
    return lf.rname(op.reg) if op.type == X86.X86_OP_REG else None


def reg_switch(lf, insns, k):
    """Targets of MSVC's x64 switch that computes the target in a register:

        lea   B, [rip + X]                       ; usually the image base
        mov   T32, dword ptr [B + I*4 + disp]    ; or movsxd T, dword ptr [...]
        add   T, B
        jmp   T

    The table holds 32-bit offsets from B.  The entry count comes from the
    `cmp I, n / ja default` bound when the index register can be followed back
    to it; otherwise entries are read until one points outside the image, as
    upstream does for the memory-operand form.  Returns None when the shape
    does not match exactly."""
    j = insns[k]
    t = _reg(lf, j.operands[0]) if j.operands else None
    if t not in FAMILY or FAMILY[t][0] != t:
        return None
    tf = FAMILY[t]
    lo = max(0, k - 12)
    i = k - 1
    while i >= lo:                                   # add T, B
        x = insns[i]
        if (x.mnemonic == "add" and len(x.operands) == 2 and _reg(lf, x.operands[0]) == t
                and _reg(lf, x.operands[1]) in FAMILY and FAMILY[_reg(lf, x.operands[1])][0] == _reg(lf, x.operands[1])):
            break
        if _writes(lf, x, tf):
            return None
        i -= 1
    else:
        return None
    add_i, b = i, _reg(lf, insns[i].operands[1])
    bf = FAMILY[b]
    i -= 1
    while i >= lo:                                   # mov T32 / movsxd T, [B + I*4 + disp]
        x = insns[i]
        if (x.mnemonic in ("mov", "movsxd") and len(x.operands) == 2 and x.operands[1].type == X86.X86_OP_MEM
                and _reg(lf, x.operands[0]) == (tf[1] if x.mnemonic == "mov" else t)):
            m = x.operands[1].mem
            if (m.base and lf.rname(m.base) == b and m.index and m.scale == 4 and m.segment == 0
                    and x.operands[1].size == 4):
                break
            return None
        if _writes(lf, x, tf) or _writes(lf, x, bf):
            return None
        i -= 1
    else:
        return None
    load_i, load = i, insns[i]
    disp, signed = load.operands[1].mem.disp, load.mnemonic == "movsxd"
    index = lf.rname(load.operands[1].mem.index)
    i -= 1
    base_va = None
    while i >= max(0, load_i - 16):                  # lea B, [rip + X]
        x = insns[i]
        if _writes(lf, x, bf):
            if (x.mnemonic == "lea" and _reg(lf, x.operands[0]) == b
                    and x.operands[1].mem.base == X86.X86_REG_RIP and not x.operands[1].mem.index):
                base_va = x.address + x.size + x.operands[1].mem.disp
            break
        i -= 1
    if base_va is None:
        return None
    count = None
    fam = FAMILY.get(index)
    i = load_i - 1
    while fam and i >= max(0, load_i - 16):          # follow the index back to `cmp I, n / ja`
        x = insns[i]
        if (x.mnemonic == "ja" and i > 0 and insns[i - 1].mnemonic == "cmp"
                and _reg(lf, insns[i - 1].operands[0]) in fam
                and insns[i - 1].operands[1].type == X86.X86_OP_IMM):
            count = insns[i - 1].operands[1].imm + 1
            break
        if _writes(lf, x, fam):
            src = x.operands[1] if len(x.operands) == 2 else None
            if x.mnemonic in ("mov", "movsxd", "movzx") and src is not None and src.type == X86.X86_OP_REG:
                fam = FAMILY.get(lf.rname(src.reg))
            else:
                fam = None                           # e.g. a byte index table: no direct bound
        i -= 1
    table = base_va + disp
    targets = []
    for n in range(count if count is not None and 0 < count <= 4096 else 512):
        try:
            raw = lf.read_va(table + 4 * n, 4)
        except Exception:
            break
        tv = (base_va + int.from_bytes(raw, "little", signed=signed)) & 0xFFFFFFFFFFFFFFFF
        if not lf.in_image(tv):
            if count is None:
                break
            return None                              # a bounded table must be all in-image
        targets.append(tv)
    return targets or None


def fh3_catching(path):
    """Starts of functions whose C++ FH3 FuncInfo has try blocks.

    Upstream gives a landing frame (setjmp on every entry, a label on every
    instruction) to every function with the C++ frame handler.  Most have
    only destructor unwind actions and no try block: a throw never resumes in
    them (eh64.c lands only in the function that catches), so they need
    neither."""
    pe = pefile.PE(str(path), fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    img = pe.get_memory_mapped_image()

    def u32(rva):
        return struct.unpack_from("<I", img, rva)[0] if 0 <= rva <= len(img) - 4 else 0

    d = pe.OPTIONAL_HEADER.DATA_DIRECTORY[3]
    out = set()
    for i in range(d.Size // 12):
        begin, _end, unwind = struct.unpack_from("<III", img, d.VirtualAddress + 12 * i)
        for _ in range(8):
            if not unwind or unwind >= len(img) - 4:
                break
            flags, ncodes = img[unwind], img[unwind + 2]
            tail = unwind + 4 + ((ncodes + 1) & ~1) * 2
            if flags & 0x20:                                  # chained
                unwind = u32(tail + 8)
                continue
            if flags & 0x08:                                  # exception handler
                fi = u32(tail + 4)
                if fi and fi <= len(img) - 20:
                    magic, _max, _umap, ntry, _tmap = struct.unpack_from("<IiiiI", img, fi)
                    if magic & 0xFFFFFFF0 == 0x19930520 and ntry > 0:
                        out.add(base + begin)
            break
    return out


BRANCHES = ("jmp", "ret", "call", "loop", "jrcxz", "jecxz")


def is_tail_jump(lf, insns, k, labels):
    """An indirect jmp that leaves the function (a tail call through a
    vtable, a function pointer or an import slot), as opposed to a computed
    jump to one of this function's own instructions.

    Memory operands without an index register read a pointer (vtable slot,
    import slot, global); a register loaded from memory, or not written
    in this block at all, holds a pointer from data or from the caller.  A
    register produced by arithmetic may be an unrecognized switch, so it
    stays a local jump.  The generated code checks the classification at run
    time (x2_bad_tail_jump)."""
    op = insns[k].operands[0]
    if op.type == X86.X86_OP_MEM:
        return not op.mem.index
    if op.type != X86.X86_OP_REG:
        return False
    fam = FAMILY.get(lf.rname(op.reg))
    if not fam:
        return False
    for i in range(k - 1, max(-1, k - 24), -1):
        x = insns[i]
        if x.address in labels or x.mnemonic.startswith(BRANCHES) or x.mnemonic.startswith("j"):
            return False                                   # value may come from another path
        if _writes(lf, x, fam):
            return (x.mnemonic in ("mov", "movsxd") and len(x.operands) == 2
                    and x.operands[1].type == X86.X86_OP_MEM and not x.operands[1].mem.index)
    return k < 24 and all(not _writes(lf, insns[i], fam) for i in range(k))


def c_scopes(path):
    pe = pefile.PE(str(path))
    base = pe.OPTIONAL_HEADER.ImageBase
    entries = getattr(pe, "DIRECTORY_ENTRY_EXCEPTION", [])
    funcs = {base + e.struct.BeginAddress: e.struct for e in entries}
    imports = {i.address: i.name.decode("ascii") for d in getattr(pe, "DIRECTORY_ENTRY_IMPORT", [])
               for i in d.imports if i.name}
    cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    cs.detail = True

    def u32(rva):
        return struct.unpack("<I", pe.get_data(rva, 4))[0]

    def executable(rva):
        return any(s.Characteristics & 0x20000000 and s.VirtualAddress <= rva <
                   s.VirtualAddress + s.Misc_VirtualSize for s in pe.sections)

    def imported(va, seen=None):
        seen = set() if seen is None else seen
        if va in seen or len(seen) > 8:
            return None
        seen.add(va)
        ins = next(cs.disasm(pe.get_data(va - base, 16), va, 1), None)
        if not ins or ins.mnemonic != "jmp":
            return None
        op = ins.operands[0]
        if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_RIP:
            return imports.get(ins.address + ins.size + op.mem.disp)
        if op.type == capstone.x86.X86_OP_IMM:
            return imported(op.imm, seen)
        return None

    recognized = {}

    def c_handler(va, visiting=None):
        if va in recognized:
            return recognized[va]
        visiting = set() if visiting is None else visiting
        if va in visiting or len(visiting) > 8:
            return False
        visiting.add(va)
        if imported(va) == "__C_specific_handler":
            recognized[va] = True
            return True
        rf = funcs.get(va)
        if not rf:
            return False
        calls, dispatcher_fields, unwind_mask = set(), set(), False
        for ins in cs.disasm(pe.get_data(rf.BeginAddress, rf.EndAddress - rf.BeginAddress), va):
            for op in ins.operands:
                if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_R9:
                    dispatcher_fields.add(op.mem.disp)
            if ins.mnemonic == "test" and len(ins.operands) == 2:
                op = ins.operands[1]
                if op.type == capstone.x86.X86_OP_IMM and op.imm == 0x66:
                    unwind_mask = True
            if ins.mnemonic not in ("call", "jmp") or not ins.operands:
                continue
            op = ins.operands[0]
            if op.type == capstone.x86.X86_OP_MEM and op.mem.base == capstone.x86.X86_REG_RIP:
                calls.add(imports.get(ins.address + ins.size + op.mem.disp))
            elif op.type == capstone.x86.X86_OP_IMM:
                calls.add(imported(op.imm))
                # Security-cookie wrappers delegate to the same personality.
                if rf.EndAddress - rf.BeginAddress <= 0x100 and op.imm != va and c_handler(op.imm, visiting.copy()):
                    recognized[va] = True
                    return True
        result = "RtlUnwindEx" in calls and {0, 8, 0x38, 0x48} <= dispatcher_fields and unwind_mask
        recognized[va] = result
        return result

    scopes, targets = {}, set()
    for e in entries:
        rf = e.struct
        unwind = rf.UnwindData
        for _ in range(8):
            head = pe.get_data(unwind, 4)
            if len(head) != 4:
                break
            tail = unwind + 4 + ((head[2] + 1) & ~1) * 2
            if head[0] & 0x20:
                unwind = u32(tail + 8)
                continue
            if not head[0] & 0x18 or not c_handler(base + u32(tail)):
                break
            data = tail + 4
            count = u32(data)
            rows = []
            if not 0 < count <= 4096:
                raise ValueError(f"invalid C SEH scope count at {base + data:#x}")
            for i in range(count):
                begin, end, handler, jump = struct.unpack("<IIII", pe.get_data(data + 4 + i * 16, 16))
                if not (begin < end and executable(begin) and executable(end - 1) and
                        (handler == 1 or executable(handler)) and (not jump or executable(jump))):
                    raise ValueError(f"invalid C SEH scope at {base + data + 4 + i * 16:#x}")
                rows.append((handler, jump))
            scopes[base + rf.BeginAddress] = base + data
            for handler, jump in rows:
                if handler != 1:
                    targets.add(base + handler)
                if jump:
                    targets.add(base + jump)
            break
    return scopes, targets


def setjmp_callers(path, funcs_txt):
    """Win64 CRT _JUMP_BUFFER: MxCsr at 0x58, FpCsr at 0x5C. A function that stores
    both through rcx is setjmp. Its direct callers get a host landing frame, so a
    later longjmp (registers restored, then jmp [buf.Rip]) can unwind the host
    stack back into them; see x2_eh_nonlocal_jump."""
    pe = pefile.PE(str(path), fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    image = pe.get_memory_mapped_image()
    rows = sorted((int(a, 16), int(n, 16)) for a, n, *_ in
                  (line.split() for line in Path(funcs_txt).read_text().splitlines() if line.strip()))
    cs = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    setjmps = set()
    for start, size in rows:
        code = image[start - base:start - base + size]
        if size > 0x200 or b"\x0f\xae\x59\x58" not in code or b"\xd9\x79\x5c" not in code:
            continue
        stores = {(i.mnemonic, i.op_str) for i in cs.disasm(code, start)}
        if ("stmxcsr", "dword ptr [rcx + 0x58]") in stores and ("fnstcw", "word ptr [rcx + 0x5c]") in stores:
            setjmps.add(start)
    starts = [r[0] for r in rows]
    callers = set()
    for sec in pe.sections:
        if not sec.Characteristics & 0x20000000:
            continue
        data, va = sec.get_data(), base + sec.VirtualAddress
        i = data.find(b"\xe8")
        while 0 <= i < len(data) - 4:
            site = va + i
            if site + 5 + struct.unpack_from("<i", data, i + 1)[0] in setjmps:
                k = bisect.bisect_right(starts, site) - 1
                if k >= 0 and site < rows[k][0] + rows[k][1]:
                    callers.add(rows[k][0])
            i = data.find(b"\xe8", i + 1)
    return setjmps, callers


def _thunk_follow(img, base, va, text_lo, text_hi):
    """Mirror of x2_pcrecomp's follow_thunk: the final jump target when `va` is
    a linker adjustor thunk the runtime can follow, else None.

    MSVC's EH adjustors are `lea/mov rcx,[reg+disp]` (+ `add rcx,imm`) and a
    jump. They are not function entries, nothing calls them directly, and the
    vtable/EH tables name them; lifting all 100k would add hundreds of thousands
    of dispatch entries. The runtime follows them from the embedded image, so
    the generator only needs their final targets (which are real funclets)."""
    for _ in range(8):
        if not text_lo <= va < text_hi:
            return None
        o = va - base
        try:
            b0, b1, b2 = img[o], img[o + 1], img[o + 2]
        except IndexError:
            return None
        if b0 == 0xE9:
            t = va + 5 + struct.unpack_from("<i", img, o + 1)[0]
            return t if text_lo <= t < text_hi else None
        if b0 == 0xFF and b1 == 0x25:
            slot = va + 6 + struct.unpack_from("<i", img, o + 2)[0]
            if not 0 <= slot - base <= len(img) - 8:
                return None
            t = struct.unpack_from("<Q", img, slot - base)[0]
            return t if text_lo <= t < text_hi else None
        if b0 == 0x48 and b1 == 0x8D and b2 == 0x0D:
            va += 7
            continue
        if b0 == 0x48 and b1 in (0x8D, 0x8B) and (b2 & 0xF8) == 0x88:
            if b2 & 7 == 4:                                  # SIB, not a thunk form
                return None
            va += 7
            continue
        if b0 == 0x48 and b1 in (0x8D, 0x8B) and (b2 & 0xF8) == 0x48:
            if b2 & 7 == 4:
                return None
            va += 4
            continue
        if b0 == 0x48 and b1 == 0x83 and b2 == 0xC1:
            va += 4
            continue
        if b0 == 0x48 and b1 == 0x81 and b2 == 0xC1:
            va += 7
            continue
        return None
    return None


def adjustor_entries(path, funcs_txt):
    """Final targets of every runtime-followable adjustor thunk.

    The upstream EH scan reports the thunk itself; the function the thunk jumps
    to is where execution actually lands, and it may not be in the catalog
    (a three-instruction vtable setter, say). Return those entries so the
    generator lifts them instead of aborting at runtime."""
    pe = pefile.PE(str(path), fast_load=True)
    base = pe.OPTIONAL_HEADER.ImageBase
    img = pe.get_memory_mapped_image()
    text = next(s for s in pe.sections if s.Name.rstrip(b"\0") == b".text")
    text_lo = base + text.VirtualAddress
    text_hi = text_lo + text.Misc_VirtualSize
    known = {int(line.split()[0], 16) for line in Path(funcs_txt).read_text().splitlines() if line.strip()}

    def resolve(va):
        seen = set()
        while True:
            if va in known:
                return None
            if va in seen:
                return va
            seen.add(va)
            t = _thunk_follow(img, base, va, text_lo, text_hi)
            if t is None:
                return va
            va = t

    out = set()
    data = img[text_lo - base:text_hi - base]
    pats = [bytes((0x48, 0x8D, 0x0D)), bytes((0x48, 0x83, 0xC1)), bytes((0x48, 0x81, 0xC1))]
    pats += [bytes((0x48, op, 0x88 | rm)) for op in (0x8D, 0x8B) for rm in range(8) if rm != 4]
    pats += [bytes((0x48, op, 0x48 | rm)) for op in (0x8D, 0x8B) for rm in range(8) if rm != 4]
    for pat in pats:
        i = data.find(pat)
        while i >= 0:
            va = text_lo + i
            if _thunk_follow(img, base, va, text_lo, text_hi) is not None:
                e = resolve(va)
                if e is not None:
                    out.add(e)
            i = data.find(pat, i + 1)
    return out, (img, base, text_lo, text_hi)


def main():
    scopes, targets = c_scopes(sys.argv[1])
    setjmps, jmp_callers = setjmp_callers(sys.argv[1], sys.argv[2])
    adjustors, (img, base, text_lo, text_hi) = adjustor_entries(sys.argv[1], sys.argv[2])
    known = {int(line.split()[0], 16) for line in Path(sys.argv[2]).read_text().splitlines() if line.strip()}

    def runtime_entry(va):
        seen = set()
        while True:
            if va in known:
                return None
            if va in seen:
                return va
            seen.add(va)
            t = _thunk_follow(img, base, va, text_lo, text_hi)
            if t is None:
                return va
            va = t

    catching = fh3_catching(sys.argv[1])
    original_tables = upstream.eh_tables
    original_lifter = upstream.Lifter

    class _Unbnd:
        """Delegate to the decoded instruction with the bnd prefix removed."""
        def __init__(self, insn):
            self._insn = insn

        def __getattr__(self, name):
            return getattr(self._insn, name)

        @property
        def mnemonic(self):
            return self._insn.mnemonic[4:]

    def tables(*args):
        starts, handlers = original_tables(*args)
        # Adjustor thunks are followed at runtime from the embedded image; only
        # the real code they end in needs a lifted entry.
        keep = set(targets) | adjustors
        for h in handlers:
            e = runtime_entry(h)
            if e is not None:
                keep.add(e)
        landing = (set(starts) & catching) | scopes.keys() | jmp_callers
        STATS["C++ frame-handler functions"] = len(starts)
        STATS["of them with try blocks (landing frames)"] = len(set(starts) & catching)
        return frozenset(landing), frozenset(keep)

    class Lifter(original_lifter):
        def translate(self, insn, labels):
            # (upstream's own _translate calls translate: keep this name apart)
            out = self._x2_translate(insn, labels)
            return [vectorize_sse(t) for t in out] if VECTOR else out

        def _x2_translate(self, insn, labels):
            # MPX's bnd prefix on jcc/jmp/call/ret is a no-op when MPX is not
            # enabled (MSVC security-cookie and stack-probe helpers built with
            # it).  Lift the unprefixed instruction instead of a TODO.
            m, ops = insn.mnemonic, insn.operands
            if m.startswith("bnd "):
                return super().translate(_Unbnd(insn), labels)
            # x87 control word: saved and restored around setjmp/longjmp. No x87
            # arithmetic is lifted, so the value is bookkeeping, like MXCSR.
            if m == "fnstcw":
                return [self.wr(insn, ops[0], "x2_fpu_cw()")]
            if m == "fldcw":
                return ["x2_fpu_set_cw((uint16_t)%s);" % self.rd(insn, ops[0])]
            if m == "fnclex":
                return [";"]     # the x87 status word is not modelled
            if m == "jmp" and ops and insn.address in self.tail_jumps:
                # Leaves the function; a target inside it means the
                # classification was wrong, which is reported, not guessed.
                return ["{ uint64_t _t = %s;" % self._target(insn, ops[0]),
                        "  if (_t - GVA(0x%X) - 1 < 0x%Xull) x2_bad_tail_jump(c, _t, 0x%Xull);"
                        % (self.func_start, self.func_end - self.func_start - 1, insn.address),
                        "  dispatch_jmp(c, _t); return; }"]
            if m == "jmp" and ops and ops[0].type != X86.X86_OP_IMM and not self._local:
                # A recovered switch in a function without the local label
                # dispatch: every arm is known, so jump straight to it.
                if insn.address in self.reg_switches:
                    tgts, value = self.reg_switches[insn.address], "c->%s" % self.rname(ops[0].reg)
                else:
                    tgts, value = self.jumptables[insn.address], self._jt_load(insn, ops[0])
                out = ["{ uint64_t _jt = %s;" % value,
                       "  switch (_jt - (uint64_t)g_image_delta) {"]
                for tv in sorted(set(tgts)):
                    if tv in labels:
                        out.append("  case 0x%Xull: goto L_%012X;" % (tv, tv))
                    else:
                        out.append("  case 0x%Xull: dispatch(c, 0x%Xull); return;" % (tv, tv))
                out.append("  default: dispatch_jmp(c, _jt); return; } }")
                return out
            if m in ("cvtpd2dq", "cvttpd2dq"):
                # Two doubles to two int32 in the low half; the high half is zeroed.
                # Same helpers as upstream cvtps2dq: nearest rounding (MXCSR default),
                # integer indefinite when out of range.
                n = self._xi(ops[0])
                conv = "sse_cvtt_i32(nearbyint(_s.f64[%d]))" if m == "cvtpd2dq" else "sse_cvtt_i32(_s.f64[%d])"
                return ["{ XMM _s = %s; c->xmm[%d].i32[0] = %s; c->xmm[%d].i32[1] = %s;"
                        " c->xmm[%d].u64[1] = 0; }" % (self._xm(insn, ops[1]), n, conv % 0, n, conv % 1, n)]
            return super().translate(insn, labels)

        _local = True
        reg_switches = {}
        tail_jumps = set()

        def _lift_body(self, code, start, name=None):
            """Upstream lift_function (pcrecomp, MIT) with one change: an
            indirect jump whose targets are all recovered -- the memory-operand
            switch upstream already reads, or the register-computed form above
            -- no longer gives every instruction a label behind a local switch.
            Those labels are merge points the C compiler cannot optimize across."""
            self.jumptables = {}
            self.reg_switches = {}
            insns = list(self.md.disasm(code, start))
            end = start + len(code)
            if insns and self.read_va:
                tail = insns[-1].address + insns[-1].size
                if tail < end:
                    try:
                        extra = self.read_va(tail, (end - tail) + 15)
                    except Exception:
                        extra = b''
                    for ins in self.md.disasm(extra, tail):
                        if ins.address >= end:
                            break
                        insns.append(ins)
                    if insns:
                        end = max(end, insns[-1].address + insns[-1].size)

            self.func_start, self.func_end = start, end
            insn_addrs = set(i.address for i in insns)
            labels = set()
            for k, ins in enumerate(insns):
                mn = ins.mnemonic
                if mn.startswith('j') or mn.startswith('loop'):
                    for op in ins.operands:
                        if op.type == X86.X86_OP_IMM and op.imm in insn_addrs:
                            labels.add(op.imm)
                        elif op.type == X86.X86_OP_MEM and mn == 'jmp':
                            if op.mem.index and op.mem.scale == 4:
                                if op.mem.base == X86.X86_REG_RIP:
                                    tbl = ins.address + ins.size + op.mem.disp
                                else:
                                    tbl = op.mem.disp
                                if self.in_image(tbl):
                                    tg = self.resolve_jumptable(tbl)
                                    if tg:
                                        self.jumptables[ins.address] = tg
                                        labels.update(t for t in tg if t in insn_addrs)
                        elif op.type == X86.X86_OP_REG and mn == 'jmp':
                            tg = reg_switch(self, insns, k)
                            if tg:
                                self.reg_switches[ins.address] = tg
                                labels.update(t for t in tg if t in insn_addrs)

            self.tail_jumps = set()
            for k, i in enumerate(insns):
                if (i.mnemonic == 'jmp' and i.operands and i.operands[0].type != X86.X86_OP_IMM
                        and i.address not in self.jumptables and i.address not in self.reg_switches
                        and is_tail_jump(self, insns, k, labels)):
                    self.tail_jumps.add(i.address)
            STATS["indirect tail jumps"] += len(self.tail_jumps)
            has_indirect = any(
                i.mnemonic == 'jmp' and i.operands and i.operands[0].type != X86.X86_OP_IMM
                and i.address not in self.jumptables and i.address not in self.reg_switches
                and i.address not in self.tail_jumps
                for i in insns)
            has_eh = start in self.eh_funcs
            self._local = has_indirect or has_eh
            if self._local:
                labels = set(insn_addrs)
            if self.reg_switches:
                STATS["register switches"] += len(self.reg_switches)
            if not self._local and (self.jumptables or self.reg_switches):
                STATS["switch functions without local dispatch"] += 1
            if self._local:
                STATS["functions with local dispatch"] += 1

            fname = name or ('L_%012X' % start)
            out = ['void %s(CPU *X2_RESTRICT c)' % fname, '{']
            out.append('    c->rip = 0x%Xull;' % start)
            if self._local:
                out.append('    uint64_t _ind = 0;')
            if has_eh:
                out.append('    ES3_EH_ENTER(0x%Xull);' % start)
            translated = []
            for ins in insns:
                try:
                    translated.append(self.translate(ins, labels))
                except Exception as e:
                    translated.append([upstream_cpu._todo(ins.address, '%s %s [%s]'
                                                          % (ins.mnemonic, ins.op_str, type(e).__name__))])
            # Flag stores nobody reads (x2_lifted.h flags_*_m).
            if FLAGS_MASK:
                live, _ = flag_liveness(self, insns, ["\n".join(t) for t in translated], known)
                translated = [mask_flags(lines, live[ins.address]) for ins, lines in zip(insns, translated)]
            tail_mask = ljump_mask = None
            if LOCAL and not has_eh and insns:
                texts, tail_mask, ljump_mask = sync_marks(
                    insns, ["\n".join(t) for t in translated], labels)
                translated = [t.split("\n") for t in texts]
            for ins, lines in zip(insns, translated):
                if ins.address in labels:
                    out.append('L_%012X:' % ins.address)
                    out.append('    c->rip = 0x%Xull;' % ins.address)
                for line in lines:
                    out.append('    %-60s /* %012X: %s %s */'
                               % (line, ins.address, ins.mnemonic, ins.op_str))

            last = insns[-1].mnemonic.split()[-1] if insns else None
            if last not in ('ret', 'retn', 'retf', 'jmp', 'iret', 'iretd', 'iretq', 'hlt'):
                nxt = insns[-1].address + insns[-1].size if insns else end
                out.append('    /* extent ends mid-function: fall through */')
                out.append('    %sdispatch(c, 0x%Xull); return;'
                           % ("" if tail_mask is None else "X2_SYNC(0x%X) " % tail_mask, nxt))

            if self._local:
                out.append('  _ljump:')
                out.append('    switch (_ind) {')
                for a in sorted(labels):
                    out.append('      case 0x%Xull: goto L_%012X;' % (a, a))
                out.append('      default: %sdispatch_jmp(c, _ind); return;'
                           % ("" if ljump_mask is None else "X2_SYNC(0x%X) " % ljump_mask))
                out.append('    }')

            out.append('}')
            if has_eh:
                out = [ln.replace('return;', 'ES3_EH_LEAVE(); return;') for ln in out]
            return '\n'.join(out)

        def lift_function(self, code, start, name=None):
            body = self._lift_body(code, start, name=name)
            body = re.sub(r"ES3_EH_ENTER\((0x[0-9A-F]+ull)\);",
                          lambda m: f"X2_EH_ENTER({m[1]}, 0x{scopes.get(start, 0):X}ull);", body)
            return body.replace("ES3_EH_LEAVE()", "X2_EH_LEAVE()")

    upstream.eh_tables = tables
    upstream.Lifter = Lifter
    upstream.main()
    out = Path(sys.argv[3])
    # Literal call/jump targets that ended up as lifted entries are called
    # directly (X2_DIRECT, runtime/pcrecomp/x2_lifted.h).  Done after the
    # generator's closure rounds, which scan the emitted dispatch(c, 0x...)
    # text for targets.
    entries = {int(va, 16): fn for va, fn in
               re.findall(r"\{ 0x([0-9A-Fa-f]+)ull, (L_[0-9A-F]+) \}", (out / "recomp_dispatch.c").read_text())}
    direct = 0

    def to_direct(m):
        nonlocal direct
        fn = entries.get(int(m.group(1), 16))
        if not fn:
            return m.group(0)
        direct += 1
        return f"X2_DIRECT({fn}, 0x{m.group(1)}ull)"

    stack = 0

    def to_stack(m):
        nonlocal stack
        stack += 1
        return "s" + m.group(0)

    localized = 0
    for p in out.glob("recomp_funcs_*.c"):
        body = re.sub(r"\bdispatch\(c, 0x([0-9A-Fa-f]+)ull\)", to_direct, p.read_text())
        # Guest stack accesses (x2_lifted.h): operands whose address starts at
        # rsp, and push/pop.
        body = re.sub(r"\b(?:rd|wr)(?:8|16|32|64|ss|sd|xm)\(\(?c->rsp\b", to_stack, body)
        body = re.sub(r"\b(?:push64|pop64)\(c\b", to_stack, body)
        if LOCAL:
            body, n = localize(body)
            localized += n
        head = '#include "x2_lifted.h"\n'
        if "X2_EH_ENTER" in body or "x2_fpu_" in body:
            head += '#include "x2_eh.h"\n'
        p.write_text(head + body)
    print(f"[x2 direct] {direct} literal call/jump sites call lifted entries directly")
    print(f"[x2 stack] {stack} rsp-based accesses, pushes and pops use the stack accessors")
    print(f"[x2 local] {localized} functions work on a local CPU record" if LOCAL else "[x2 local] off")
    print("[x2 local] " + ", ".join(f"{k} {v}" for k, v in LEAF_STATS.items()))
    print("[x2 switch] " + ", ".join(f"{k} {v}" for k, v in STATS.items()))
    print("[x2 vector] packed SSE as vector ops: " + ", ".join(f"{k} {v}" for k, v in VECTOR_STATS.items()))
    print(f"[x2 SEH] {len(scopes)} C scope tables, {len(targets)} filter/finally/continuation targets")
    print(f"[x2 setjmp] {len(setjmps)} setjmp entries, {len(jmp_callers)} callers with landing frames")


if __name__ == "__main__":
    main()
