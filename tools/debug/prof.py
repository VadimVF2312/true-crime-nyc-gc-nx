"""Сэмплирующий профайлер отладочной сборки (Windows x64).
   python prof.py EXE [секунд] — берёт запущенный процесс, для двух самых занятых потоков печатает горячие функции."""
import bisect, collections, ctypes as C, ctypes.wintypes as W, os, subprocess, sys, time
exe = os.path.abspath(sys.argv[1]); secs = float(sys.argv[2]) if len(sys.argv) > 2 else 5
k = C.WinDLL('kernel32', use_last_error=True); ps = C.WinDLL('psapi')
k.OpenThread.restype = k.OpenProcess.restype = W.HANDLE
for f in (k.SuspendThread, k.ResumeThread): f.argtypes = [W.HANDLE]
k.GetThreadContext.argtypes = [W.HANDLE, C.c_void_p]; k.GetThreadTimes.argtypes = [W.HANDLE] + [C.c_void_p] * 4
class TE(C.Structure): _fields_ = [('s', W.DWORD), ('u', W.DWORD), ('tid', W.DWORD), ('pid', W.DWORD), ('a', W.LONG), ('b', W.LONG), ('f', W.DWORD)]
pid = int(subprocess.check_output(['powershell', '-NoProfile', '-c', '(Get-Process %s | Select -First 1).Id' % os.path.splitext(os.path.basename(exe))[0]]))
k.CreateToolhelp32Snapshot.restype = W.HANDLE
sn = k.CreateToolhelp32Snapshot(4, 0); te = TE(); te.s = C.sizeof(te); tids = []
ok = k.Thread32First(W.HANDLE(sn), C.byref(te))
while ok:
    if te.pid == pid: tids.append(te.tid)
    ok = k.Thread32Next(W.HANDLE(sn), C.byref(te))
hs = {t: k.OpenThread(0x4A, 0, t) for t in tids}
def cpu(h):
    a = [C.c_ulonglong() for _ in range(4)]; k.GetThreadTimes(h, *[C.byref(x) for x in a]); return a[2].value + a[3].value
c0 = {t: cpu(h) for t, h in hs.items()}; time.sleep(1)
top = sorted(hs, key=lambda t: c0[t] - cpu(hs[t]))[:2]
ph = k.OpenProcess(0x410, 0, pid); mods = (W.HMODULE * 1)(); need = W.DWORD()
ps.EnumProcessModules.argtypes = [W.HANDLE, C.c_void_p, W.DWORD, C.c_void_p]; ps.EnumProcessModules(ph, mods, C.sizeof(mods), C.byref(need)); base = mods[0]
out = subprocess.run(['C:/devkitPro/msys2/usr/bin/nm.exe', '-n', exe], capture_output=True, text=True).stdout.splitlines()
hdr = subprocess.run(['C:/devkitPro/msys2/usr/bin/objdump.exe', '-p', exe], capture_output=True, text=True).stdout
ib = int([l for l in hdr.splitlines() if l.startswith('ImageBase')][0].split()[1], 16)
sy = [(int(l.split()[0], 16) - ib, l.split()[2]) for l in out if len(l.split()) == 3 and l.split()[1] in 'tT']; ad = [a for a, _ in sy]
buf = C.create_string_buffer(1232 + 16); p = (C.addressof(buf) + 15) & ~15
for t in top:
    cnt = collections.Counter(); n = 0; e = time.time() + secs / 2
    while time.time() < e:
        C.memset(p, 0, 1232); C.c_uint32.from_address(p + 0x30).value = 0x100001
        k.SuspendThread(hs[t]); r = k.GetThreadContext(hs[t], p); k.ResumeThread(hs[t])
        ip = C.c_uint64.from_address(p + 0xF8).value - base; n += 1
        i = bisect.bisect(ad, ip) - 1
        cnt[sy[i][1] if 0 <= ip < 0x10000000 and i >= 0 else 'система/драйвер'] += 1
        time.sleep(0.0005)
    print('поток %d: %d проб, загрузка %.0f%%' % (t, n, 0))
    for s, c in cnt.most_common(28): print('  %5.1f%%  %s' % (100 * c / n, s))
