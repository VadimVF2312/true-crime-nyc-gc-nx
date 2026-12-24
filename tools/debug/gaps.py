"""Функции, до которых ведут только указатели: python gaps.py main.dol generated-папка config.json [--write]

Рекомпилятор режет код по известным началам, поэтому листовая функция без пролога, на которую нет прямых вызовов,
попадает в хвост предыдущей, а косвенный вызов по её адресу останавливает игру. Здесь ищется код после безусловного
выхода (blr, bctr, b), на который из той же функции никто не прыгает. --write добавляет начала в extra_functions."""
import glob, json, os, re, struct, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..'))
from gcrecomp.dol import Dol
dol = Dol(sys.argv[1]); cfg = json.load(open(sys.argv[3], encoding='utf-8'))
for r in cfg.get('relocate', []): dol.relocate(int(r['src'], 16), int(r['dst'], 16), int(r['size'], 16))
tab = []
for f in glob.glob(os.path.join(sys.argv[2], '*.c')):
    tab += [(int(a, 16), int(n, 16)) for a, n in re.findall(r'\{\s*0x([0-9A-Fa-f]{8})U?,\s*0x([0-9A-Fa-f]+)U?,\s*f_', open(f, encoding='utf-8').read())]
known = {a for a, _ in tab}
w = lambda a: dol.read32(a) or 0
ptr = set()                                   # адреса кода, встречающиеся в данных
for s in dol.datas:
    for v in struct.unpack('>%dI' % (s.size // 4), s.data[:s.size // 4 * 4]):
        if not v & 3 and dol.is_text(v): ptr.add(v)
for s in dol.text:                            # и собранные парой lis + addi/ori
    hi = {}
    for k, i in enumerate(dol.words(s)):
        op, d, a, im = i >> 26, (i >> 21) & 31, (i >> 16) & 31, i & 0xFFFF
        if op == 15 and a == 0: hi[d] = (im << 16, k)
        elif op in (14, 24):
            src = a if op == 14 else d
            if src in hi and k - hi[src][1] < 16:
                v = (hi[src][0] + ((im ^ 0x8000) - 0x8000 if op == 14 else im)) & 0xFFFFFFFF
                if not v & 3 and dol.is_text(v): ptr.add(v)
targets = set()                               # все цели прямых переходов
found = []
for a0, n in tab:
    end = a0 + n; tg = set()
    for a in range(a0, end, 4):
        i = w(a); op = i >> 26
        if op == 16: d = i & 0xFFFC; tg.add(a + d - ((d & 0x8000) << 1))
        elif op == 18: d = i & 0x3FFFFFC; tg.add(a + d - ((d & 0x2000000) << 1))
    for a in range(a0, end - 4, 4):
        i = w(a)
        if i in (0x4E800020, 0x4E800420) or (i >> 26 == 18 and not i & 1):
            q = a + 4
            while q < end and w(q) == 0: q += 4
            if q < end and q not in tg and q not in known: found.append(q)
hid = sorted(set(found)); hp = [a for a in hid if a in ptr]
print('функций %d, скрытых начал %d, из них есть указатель на %d' % (len(tab), len(hid), len(hp)))
odd = sorted(p for p in ptr if p not in known and p not in set(hid))
print('указателей в середину функций (константы, похожие на адреса, или таблицы переходов): %d' % len(odd))
print('с указателем:', ' '.join('%08X' % a for a in hp[:16]))
if '--write' in sys.argv:
    x = cfg.get('extra_functions', []); have = {int(v, 16) for v in x}
    x += ['0x%08X' % a for a in sorted(set(hid) | set(odd)) if a not in have]   # лишняя точка входа безвредна, недостающая — вылет
    cfg['extra_functions'] = x
    json.dump(cfg, open(sys.argv[3], 'w', encoding='utf-8'), ensure_ascii=False, indent=1); print('в extra_functions', len(x))
