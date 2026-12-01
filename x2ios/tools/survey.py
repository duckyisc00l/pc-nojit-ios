"""01 survey: a read-only overview of a PE, for a new game's profile and notes.

Usage: python -I tools/survey.py <exe/dll> [...] [--isa N]
Output: machine type, build identity (PDB GUID+age), version, sections (with entropy), imports (counted per DLL), TLS, .pdata entry count,
suspicious sections (executable and high entropy = encrypted/compressed), and the instruction set distribution of N functions sampled from .pdata.
"""
import argparse
import collections
import hashlib
import math
import random
import sys

import pefile


def entropy(b):
    if not b:
        return 0.0
    c = collections.Counter(b)
    n = len(b)
    return -sum(v / n * math.log2(v / n) for v in c.values())


def isa_sample(pe, img, n, seed=1):
    import capstone as cs
    funcs = [(e.struct.BeginAddress, e.struct.EndAddress) for e in getattr(pe, 'DIRECTORY_ENTRY_EXCEPTION', [])]
    if not funcs:
        return None
    random.seed(seed)
    sample = random.sample(funcs, min(n, len(funcs)))
    md = cs.Cs(cs.CS_ARCH_X86, cs.CS_MODE_64)
    md.detail = True
    cat, total, mn = collections.Counter(), 0, collections.Counter()
    for b, e in sample:
        for ins in md.disasm(img[b:e], b):
            total += 1
            grp = {md.group_name(g) for g in ins.groups}
            m = ins.mnemonic
            if ins.bytes[0] in (0xc4, 0xc5) or (ins.bytes[0] == 0x62 and any('avx512' in g for g in grp)):
                cat['AVX(VEX/EVEX)'] += 1
                mn[m] += 1
            elif 'fpu' in grp:
                cat['x87'] += 1
            elif 'mmx' in grp:
                cat['MMX'] += 1
            elif {'sse41', 'sse42'} & grp:
                cat['SSE4'] += 1
                mn[m] += 1
            elif 'ssse3' in grp:
                cat['SSSE3'] += 1
                mn[m] += 1
            elif {'sse1', 'sse2', 'sse3'} & grp:
                cat['SSE1-3'] += 1
            if ins.prefix[0] == 0xf0:
                cat['lock'] += 1
    return len(sample), total, cat, mn


def survey(path, isa):
    pe = pefile.PE(path, fast_load=True)
    pe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY[d] for d in (
        'IMAGE_DIRECTORY_ENTRY_IMPORT', 'IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT', 'IMAGE_DIRECTORY_ENTRY_DEBUG',
        'IMAGE_DIRECTORY_ENTRY_TLS', 'IMAGE_DIRECTORY_ENTRY_EXCEPTION', 'IMAGE_DIRECTORY_ENTRY_RESOURCE',
        'IMAGE_DIRECTORY_ENTRY_EXPORT')])
    oh, fh = pe.OPTIONAL_HEADER, pe.FILE_HEADER
    print(f'== {path}')
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 22), b''):
            h.update(chunk)
    print(f'  sha256 {h.hexdigest()}')
    print(f'  machine {fh.Machine:#x}  image_base {oh.ImageBase:#x}  size_of_image {oh.SizeOfImage:#x}  '
          f'entry {oh.AddressOfEntryPoint:#x}  timestamp {fh.TimeDateStamp:#x}  '
          f'dynamic_base {bool(oh.DllCharacteristics & 0x40)}  relocs_stripped {bool(fh.Characteristics & 1)}')
    for d in getattr(pe, 'DIRECTORY_ENTRY_DEBUG', []):
        e = d.entry
        if e is not None and hasattr(e, 'Signature_String'):
            print(f'  build pdb {e.PdbFileName.rstrip(b"\0").decode(errors="replace")}  guid {e.Signature_String[:32]}  age {e.Age}')
    for fi in getattr(pe, 'FileInfo', None) or []:
        for x in fi:
            for st in getattr(x, 'StringTable', []):
                for k in (b'ProductName', b'FileVersion', b'ProductVersion'):
                    if k in st.entries:
                        print(f'  {k.decode()} {st.entries[k].decode(errors="replace")}')
    print('  sections:')
    for s in pe.sections:
        data = s.get_data()
        ex = bool(s.Characteristics & 0x20000000)
        ent = entropy(data[:1 << 24])
        flag = '  <-- executable and high entropy' if ex and ent > 7.2 else ''
        print(f'    {s.Name.rstrip(b"\0").decode(errors="replace"):10s} rva {s.VirtualAddress:#10x} vsize {s.Misc_VirtualSize:#11x} '
              f'raw {s.SizeOfRawData:#11x} {"X" if ex else "-"} entropy {ent:.2f}{flag}')
    imp = [(e.dll.decode(), len(e.imports)) for e in getattr(pe, 'DIRECTORY_ENTRY_IMPORT', [])]
    dimp = [(e.dll.decode(), len(e.imports)) for e in getattr(pe, 'DIRECTORY_ENTRY_DELAY_IMPORT', [])]
    print(f'  imports {sum(n for _, n in imp)} from {len(imp)} DLLs: ' + ', '.join(f'{d}({n})' for d, n in imp))
    if dimp:
        print('  delay imports: ' + ', '.join(f'{d}({n})' for d, n in dimp))
    exp = getattr(pe, 'DIRECTORY_ENTRY_EXPORT', None)
    if exp:
        print(f'  exports {len(exp.symbols)}')
    tls = getattr(pe, 'DIRECTORY_ENTRY_TLS', None)
    print(f'  tls {"yes" if tls else "no"}  pdata {len(getattr(pe, "DIRECTORY_ENTRY_EXCEPTION", []))}')
    if isa:
        img = pe.get_memory_mapped_image()
        r = isa_sample(pe, img, isa)
        if r:
            nfun, total, cat, mn = r
            print(f'  ISA sample: {nfun} functions, {total} instructions')
            for k, v in cat.most_common():
                print(f'    {k}: {v} ({v / total:.2%})')
            if mn:
                print('    top SSE4/SSSE3/AVX mnemonics: ' + ', '.join(f'{m}({c})' for m, c in mn.most_common(12)))


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8')
    ap = argparse.ArgumentParser()
    ap.add_argument('paths', nargs='+')
    ap.add_argument('--isa', type=int, default=0, help='number of functions to sample from .pdata')
    a = ap.parse_args()
    for p in a.paths:
        survey(p, a.isa)
