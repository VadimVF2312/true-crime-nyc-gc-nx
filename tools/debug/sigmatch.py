"""Поиск функций SDK по сигнатуре: python tools/debug/sigmatch.py ЭТАЛОН.dol ADDR:LEN[:имя] ...
Смещения в bl/b, lis/addi и доступе через r13/r2 маскируются."""
import os, struct, sys
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
sys.path.insert(0, os.path.join(ROOT, 'tools'))
from gcrecomp.dol import Dol
def mask(w):
    op = w >> 26
    if op == 18: return w & 0xFC000003
    if op == 15: return w & 0xFFFF0000
    if op in (14, 24) or 32 <= op <= 55:
        ra = (w >> 16) & 31
        return w & 0xFFFF0000 if (ra in (2, 13) or op in (14, 24, 32, 36, 48, 50)) else w
    return w
ref = Dol(sys.argv[1]); me = Dol(os.path.join(ROOT, '..', 'tcnyc_extract', 'sys', 'main.dol'))
for q in sys.argv[2:]:
    p = q.split(':'); a, n = int(p[0], 16), int(p[1], 16) // 4
    sig = [mask(ref.read32(a + 4 * i)) for i in range(n)]
    best = []
    for s in me.text:
        ws = [mask(w) for w in me.words(s)]
        for i in range(len(ws) - n):
            m = sum(x == y for x, y in zip(ws[i:i + n], sig))
            if m >= n * 0.75: best.append((m, s.addr + 4 * i))
    best.sort(reverse=True)
    print(p[2] if len(p) > 2 else p[0], ' '.join('%08X(%d/%d)' % (x[1], x[0], n) for x in best[:4]) or 'НЕТ')
