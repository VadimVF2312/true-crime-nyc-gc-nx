"""Дизассемблер main.dol по адресам: python tools/debug/ppcdis.py ADDR[:LEN] ... | --all FILE
Основной модуль игры лежит в .data (0x8009D700), но исполняется с 0x7F000000 — показываем адреса исполнения."""
import os, re, struct, subprocess, sys, tempfile
ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
DOL = os.environ.get('DOL', os.path.join(ROOT, '..', 'tcnyc_extract', 'sys', 'main.dol'))
OD = r'C:\devkitPro\devkitPPC\bin\powerpc-eabi-objdump.exe'
d = open(DOL, 'rb').read()
off = struct.unpack('>18I', d[:72]); adr = struct.unpack('>18I', d[72:144]); siz = struct.unpack('>18I', d[144:216])
secs = [(adr[i], siz[i], off[i]) for i in range(18) if siz[i]]
secs += [(0x7F000000, 0x400260, o) for a, s, o in secs if a == 0x8009D700]
def blob(a, n):
    for s, z, o in secs:
        if s <= a < s + z: return d[o + a - s:o + min(a - s + n, z)]
    raise SystemExit('нет секции для %08X' % a)
def dis(a, n):
    f = tempfile.NamedTemporaryFile(delete=False, suffix='.bin'); f.write(blob(a, n)); f.close()
    t = subprocess.run([OD, '-D', '-b', 'binary', '-m', 'powerpc:750', '-EB', '-z', '--adjust-vma=0x%X' % a, f.name], capture_output=True, text=True).stdout
    os.unlink(f.name)
    return [l for l in t.splitlines() if re.match(r'\s*[0-9a-f]+:\t', l)]
if __name__ == '__main__':
    if sys.argv[1] == '--all':
        with open(sys.argv[2], 'w') as f:
            for s, z in ((0x80003100, 0x3A0), (0x800034A0, 0x9A260), (0x7F000000, 0x400260)): f.write('\n'.join(dis(s, z)) + '\n')
    else:
        for x in sys.argv[1:]:
            a, _, n = x.partition(':'); print('\n'.join(dis(int(a, 16), int(n or '80', 16)))); print()
