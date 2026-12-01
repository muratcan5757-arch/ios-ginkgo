#!/usr/bin/env python3
"""Fail if a GINKGO kernel contains instructions Cortex-A53/A73 (ARMv8.0) lack.

  check-isa.py kernel.development.ginkgo

ginkgo's cores implement ARMv8.0 + CRC + AES/SHA only (/proc/cpuinfo:
fp asimd evtstrm aes pmull sha1 sha2 crc32 cpuid). The first hardware boot
died on an LSE ldadd; this scans __TEXT_EXEC for the usual post-v8.0 culprits
with GNU objdump (aarch64-linux-gnu-objdump) before anything goes to the phone.
"""
import bisect, collections, re, struct, subprocess, sys, tempfile

PATTERNS = {
    'LSE atomics (v8.1)': r'\s(cas\w*|ldadd\w*|ldclr\w*|ldset\w*|ldeor\w*|ld[su]m(ax|in)\w*|st(add|clr|set|eor|[su]m(ax|in))\w*|swp\w*)\s',
    'RDM (v8.1)': r'\ssqrdml[as]h\s',
    'PAN/UAO/DIT/SSBS msr': r'\smsr\s+(pan|uao|dit|ssbs)\b',
    'LOR (v8.1)': r'\s(ldlar\w*|stllr\w*)\s',
    'DC CVAP (v8.2)': r'\sdc\s+cvap',
    'dotprod (v8.2)': r'\s(sdot|udot)\s',
    'RCpc ldapr (v8.3)': r'\sldapr\w*\s',
    'PAuth non-hint (v8.3)': r'\s(pacga|xpaci|xpacd|ldraa|ldrab|retaa|retab|braa|brab|blraa|blrab|eretaa|eretab|autda|autdb|pacda|pacdb)\s',
    'RCpc2/FlagM (v8.4)': r'\s(ldapur\w*|stlur\w*|cfinv|setf8|setf16|rmif)\s',
    'SB/RNG (v8.5)': r'\ssb\s*$|\smrs\s+\w+,\s+(rndr|rndrrs)\b',
}


# Constant tables that live in __TEXT_EXEC next to hand-written crypto asm:
# their words can decode as anything (SHA-256 K[57] = 0x78a5636f = ldumaxah).
DATA_SYMBOLS = {'K256', 'K512', '_K256', '_K512'}


def segments_and_symbols(d):
    _, _, _, _, ncmds, _, _ = struct.unpack_from('<IiiIIII', d, 0)
    off, text, syms = 32, None, []
    for _ in range(ncmds):
        cmd, cs = struct.unpack_from('<II', d, off)
        if cmd == 0x19:
            name = d[off + 8:off + 24].rstrip(b'\0').decode()
            vm, vs, fo, fs = struct.unpack_from('<QQQQ', d, off + 24)
            if name == '__TEXT_EXEC':
                text = (vm, d[fo:fo + fs])
        elif cmd == 0x2:
            symoff, nsyms, stroff, _ = struct.unpack_from('<IIII', d, off + 8)
            for j in range(nsyms):
                nx, ty, _, _, val = struct.unpack_from('<IBBHQ', d, symoff + 16 * j)
                if ty & 0x0e == 0x0e and val:
                    end = d.index(b'\0', stroff + nx)
                    syms.append((val, d[stroff + nx:end].decode(errors='replace')))
        off += cs
    return text, sorted(syms)


def main(path):
    text, syms = segments_and_symbols(open(path, 'rb').read())
    assert text, 'no __TEXT_EXEC'
    vm, blob = text
    with tempfile.NamedTemporaryFile(suffix='.bin') as f:
        f.write(blob)
        f.flush()
        asm = subprocess.run(['aarch64-linux-gnu-objdump', '-D', '-b', 'binary', '-m', 'aarch64',
                              f'--adjust-vma={vm:#x}', f.name], capture_output=True, text=True).stdout
    addrs = [a for a, _ in syms]
    counts, funcs = collections.Counter(), collections.defaultdict(collections.Counter)
    for line in asm.splitlines():
        for k, p in PATTERNS.items():
            if re.search(p, line):
                a = int(line.split(':')[0], 16)
                i = bisect.bisect_right(addrs, a) - 1
                sym = syms[i][1] if i >= 0 else '?'
                if sym in DATA_SYMBOLS:
                    continue
                counts[k] += 1
                funcs[k][sym] += 1
    bad = sum(counts.values())
    for k in PATTERNS:
        top = ', '.join(f'{n}({c})' for n, c in funcs[k].most_common(4))
        print(f'{k:24} {counts[k]:6}  {top}')
    print('OK: ARMv8.0 clean' if not bad else f'FAIL: {bad} instructions Cortex-A53/A73 cannot run')
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1]))
