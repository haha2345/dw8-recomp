#!/usr/bin/env bash
set -euo pipefail
source /etc/profile.d/ghidra.sh

python3 - <<'PYEOF'
import json, re
from collections import Counter

poc = '/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp/generated/dw8_lifted_poc.c'
pe_json = '/mnt/d/BaiduNetdiskDownload/wushuang7/dw8-recomp/analysis/pe_analysis.json'

mnem = Counter()
with open(poc) as f:
    for line in f:
        if 'RECOMP_TODO' in line:
            m = re.search(r'RECOMP_TODO\([^,]+,\s*"([^"]+)"', line)
            if m:
                mnem[m.group(1).split()[0]] += 1
            else:
                mnem['RECOMP_TODO_OTHER'] += 1
        elif 'UNIMPL' in line or 'unsupported' in line:
            mnem['OTHER: ' + line.strip()[:60]] += 1

print('=== Complete Missing Opcode Census across ALL 18,437 functions ===')
for k, v in mnem.most_common():
    print(f'  {v:4d}x  {k}')
print('Total:', sum(mnem.values()))

# Also find VCOMP100.DLL IAT addresses and count calls in lifted C
with open(pe_json) as f:
    pe = json.load(f)

vcomp_iats = {}
for mod in pe.get('imports', []):
    if 'vcomp' in mod.get('dll', '').lower():
        for fn in mod.get('functions', []):
            va = fn.get('iat_va') or fn.get('va')
            if isinstance(va, str):
                va_hex = va.lower().replace('0x', '').zfill(8)
            elif isinstance(va, int):
                va_hex = f'{va:08x}'
            else:
                continue
            vcomp_iats[va_hex] = fn.get('name', '?')

print('\n=== VCOMP100.DLL IAT slots ===')
for va_hex, name in sorted(vcomp_iats.items()):
    print(f'  0x{va_hex}: {name}')

if vcomp_iats:
    counts = Counter()
    callers = {k: set() for k in vcomp_iats}
    cur_fn = ''
    pat = re.compile(r'0x0*(' + '|'.join(vcomp_iats.keys()) + r')\b', re.I)
    with open(poc) as f:
        for line in f:
            fm = re.match(r'^void L_([0-9A-Fa-f]+)\(', line)
            if fm:
                cur_fn = fm.group(1)
            for m in pat.finditer(line):
                key = m.group(1).lower().zfill(8)
                if key in vcomp_iats:
                    counts[vcomp_iats[key]] += 1
                    callers[key].add(cur_fn)
    print('\n=== VCOMP100.DLL Call Sites in Launch.exe ===')
    for va_hex, name in sorted(vcomp_iats.items()):
        c = sorted(callers[va_hex])
        print(f'  {name:28s}: {counts[name]:3d} refs in {len(c):2d} funcs -> sample: {c[:6]}')
PYEOF
