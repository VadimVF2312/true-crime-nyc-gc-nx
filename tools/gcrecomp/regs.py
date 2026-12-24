"""Регистры гостя в локальных переменных C (r0..r31, d0..d31, p0..p31, ctr); r1, r2, r13 остаются в PPCContext.

Компилятор раскладывает локальные переменные по регистрам процессора. PPCContext нужен только на границах функций:
  IN[F]  — что F читает из контекста (вызывающий обязан записать туда изменённые значения перед вызовом);
  RET[F] — что F возвращает через контекст (вызывающий перечитывает после вызова).
Функция может вернуть r3 или f1, вообще их не тронув (например, пустая: просто blr) — это учитывает NEED.
Обе величины считаются по всей программе до неподвижной точки. Косвенный вызов: IN = r3–r10, f1–f13; RET = r3, r4, f1.
Сохраняемые регистры (r14–r31, f14–f31): если функция честно сохраняет их в свой кадр и восстанавливает на всех
выходах, ни сохранение, ни восстановление не нужны — значение вызывающего живёт в его собственной переменной.
Куски функций, на которые прыгают снаружи, рукописный ассемблер и тому подобное ложатся в общие правила через IN и RET.
Функции с setjmp и lswi/stswi не переписываются, но анализируются.
"""
import re

CTR = 1 << 96
def Rb(n): return 1 << n
def Fb(n): return 1 << (32 + n)
def Pb(n): return 1 << (64 + n)

FIXED = Rb(1) | Rb(2) | Rb(13)
ARGS = sum(Rb(n) for n in range(3, 11)) | sum(Fb(n) | Pb(n) for n in range(1, 14))
RET0 = Rb(3) | Rb(4) | Fb(1) | Pb(1)
VOL = Rb(0) | sum(Rb(n) for n in range(3, 13)) | sum(Fb(n) | Pb(n) for n in range(14)) | CTR
NVR = sum(Rb(n) for n in range(14, 32))
NVF = sum(Fb(n) for n in range(14, 32))
NVP = sum(Pb(n) for n in range(14, 32))
NV = NVR | NVF | NVP
GPRV = Rb(0) | sum(Rb(n) for n in range(5, 13)) | CTR

TOK = re.compile(r'c->(?:(r|f|ps1)\[(\d+)\]|(ctr)\b)')
CALL = re.compile(r'\bf_([0-9A-F]{8})\(c, base\)|\bppc_call\(c, base, [^;]*?\)(?=;)|\bhle_\w+\(c, base\)')
LOOP = re.compile(r'\tfor \(int i = (\d+); i < 32; i\+\+, ea \+= 4\) (?:(W32S?)\(base, ea, c->r\[i\]\)|c->r\[i\] = (R32S?)\(base, ea\));')
PSQ = re.compile(r'\tppc_psq_(load|store)(S?)\(c, base, ea, (\d+), (\d+), (\d+)\);')
EA1 = re.compile(r'\tea = \(c->r\[1\] \+ (?:0x([0-9A-F]+)U|c->r\[(\d+)\])\);')
KONST = re.compile(r'\tc->r\[(\d+)\] = 0x([0-9A-F]+)U;')
SP_ADD = re.compile(r'\tc->r\[1\] = c->r\[1\] \+ 0x([0-9A-F]+)U;')
S_GPR = re.compile(r'\tW32S?\(base, ea, c->r\[(\d+)\]\);')
S_FPR = re.compile(r'\tWF64S?\(base, ea, c->f\[(\d+)\]\);')
L_GPR = re.compile(r'\tc->r\[(\d+)\] = R32S?\(base, ea\);')
L_FPR = re.compile(r'\tc->f\[(\d+)\] = RF64S?\(base, ea\);')


def bit(m):
    if m[3]: return CTR
    n = int(m[2]); return Rb(n) if m[1] == 'r' else Fb(n) if m[1] == 'f' else Pb(n)


def name(b):
    n = b.bit_length() - 1
    return 'ctr' if n == 96 else ('r%d' % n if n < 32 else 'd%d' % (n - 32) if n < 64 else 'p%d' % (n - 64))


def ctxname(b):
    n = b.bit_length() - 1
    return 'c->ctr' if n == 96 else ('c->r[%d]' % n if n < 32 else 'c->f[%d]' % (n - 32) if n < 64 else 'c->ps1[%d]' % (n - 64))


def bits(m):
    while m:
        b = m & -m; yield b; m ^= b


class Fn:
    def __init__(self, addr, lines):
        self.addr, self.lines = addr, lines
        n = len(lines)
        self.R, self.W = [0] * n, [0] * n
        self.call, self.cond, self.exit = [None] * n, [False] * n, [False] * n
        self.slot_s, self.slot_l = {}, {}
        self.legacy = any('jmp' in x or 'eh_' in x or 'swi(' in x or 'hle_' in x for x in lines)
        self.hle = any('hle_' in x for x in lines) and not any('jmp' in x for x in lines)
        lab = {x[:-2]: i for i, x in enumerate(lines) if x.startswith('L_')}
        self.first = next(i for i, x in enumerate(lines) if x.startswith('void f_')) + 1
        if self.first < n and lines[self.first].startswith('\tuint32_t k'): self.first += 1
        self.succ = []
        ea = {}
        for i, x in enumerate(lines):
            if i < self.first or not x.startswith('\t'):
                self.succ.append([i + 1] if i + 1 < n else []); continue
            t = x[1:]
            m = LOOP.fullmatch(x)
            if m:
                s = sum(Rb(k) for k in range(int(m[1]), 32)) & ~FIXED
                if m[2]: self.R[i] = s
                else: self.W[i] = s
            else:
                m = PSQ.fullmatch(x)
                if m:
                    s = Fb(int(m[3])) | Pb(int(m[3]))
                    if m[1] == 'store': self.R[i] = s
                    else: self.W[i] = s
                elif 'c->' in x:
                    r = w = 0
                    for st in x.split(';'):
                        sr = sw = 0
                        for m in TOK.finditer(st):
                            nx = st[m.end():m.end() + 3]
                            if nx[:3] == ' = ': sw |= bit(m)
                            elif nx[:2] == '--': sr |= bit(m); sw |= bit(m)
                            else: sr |= bit(m)
                        r |= sr & ~w; w |= sw
                    self.R[i], self.W[i] = r & ~FIXED, w & ~FIXED
            m = CALL.search(x)
            if m: self.call[i] = int(m[1], 16) if m[1] else 0
            self.cond[i] = t.startswith(('if ', 'switch ')) or '; if (' in t
            self.exit[i] = 'return;' in t
            s = {lab[l] for l in re.findall(r'goto (L_\w+);', t)}
            if not ((not self.cond[i] and self.exit[i]) or t.startswith(('goto ', 'switch ', 'PPC_BACKEDGE'))) and i + 1 < n: s.add(i + 1)
            self.succ.append(list(s))
        self.used = 0
        for i in range(n): self.used |= self.R[i] | self.W[i]
        self.demand = 0
        self.frame()

    # ---- кадр: где сохранены r14–r31, f14–f31 относительно r1 на входе
    def frame(self):
        L, n = self.lines, len(self.lines)
        delta = [None] * n; seen = [False] * n
        saves, self.isave, self.irest = {}, [0] * n, [0] * n
        acc = {}                                   # строка -> (вид, [(бит, слот)])
        q = [(self.first, 0)] if self.first < n else []
        while q:
            i, d = q.pop()
            if seen[i]:
                if delta[i] != d and delta[i] is not None: delta[i] = None; q += [(j, None) for j in self.succ[i]]
                continue
            seen[i] = True; delta[i] = d
            x = L[i]
            if 'c->r[1] = ' in x:
                m = SP_ADD.fullmatch(x)
                if d is None: pass
                elif m: d = (d + int(m[1], 16)) & 0xFFFFFFFF
                elif x == '\tc->r[1] = ea;' and (o := self.ea_off(i - 2 if L[i - 1].startswith('\tW32') else i - 1)) is not None: d = (d + o) & 0xFFFFFFFF
                else: d = None
            q += [(j, d) for j in self.succ[i]]
        for i in range(self.first, n):
            if delta[i] is None or not (self.R[i] | self.W[i]) & NV: continue
            x = L[i]; k = []
            m = LOOP.fullmatch(x)
            if m: k = [(Rb(r), 4 * (r - int(m[1]))) for r in range(int(m[1]), 32)]; st = bool(m[2])
            elif m := S_GPR.fullmatch(x): k = [(Rb(int(m[1])), 0)]; st = True
            elif m := L_GPR.fullmatch(x): k = [(Rb(int(m[1])), 0)]; st = False
            elif m := S_FPR.fullmatch(x): k = [(Fb(int(m[1])), 0)]; st = True
            elif m := L_FPR.fullmatch(x): k = [(Fb(int(m[1])), 0)]; st = False
            elif (m := PSQ.fullmatch(x)) and m[4] == '0': k = [(Fb(int(m[3])), 0), (Pb(int(m[3])), 0)]; st = m[1] == 'store'
            if not k: continue
            o = self.ea_off(i - 1)
            if o is None: continue
            acc[i] = (st, [(b, (o + delta[i] + a) & 0xFFFFFFFF) for b, a in k])
        # значение на входе ещё не менялось (E) — прямой проход; M — изменено
        M = [0] * n; done = False
        slots = {}
        for i, (st, k) in acc.items():
            if st:
                for b, a in k: slots.setdefault(a, {}).setdefault(b, []).append(i)
        while not done:
            done = True
            for i in range(self.first, n):
                o = M[i] | (self.W[i] & NV)
                if i in acc and not acc[i][0]:
                    for b, a in acc[i][1]:
                        if a in slots and all(not (M[j] & b) for j in slots[a].get(b, [])) and b in slots[a]: o &= ~b
                for j in self.succ[i]:
                    if o & ~M[j]: M[j] |= o; done = False
        self.acc, self.M0, self.slots = acc, M, slots
        save_ok = 0; bad = 0
        for i, (st, k) in acc.items():
            for b, a in k:
                if st and not M[i] & b: self.isave[i] |= b
                if not st and a in slots and b in slots[a] and all(not (M[j] & b) for j in slots[a][b]): self.irest[i] |= b
        for a, d in slots.items():               # один слот — один регистр (f и ps1 пишутся вместе)
            if len({b.bit_length() % 32 for b in d}) > 1:
                for b in d: bad |= b
        for i in range(n): self.isave[i] &= ~bad; self.irest[i] &= ~bad

    def ea_off(self, i):
        m = EA1.fullmatch(self.lines[i]) if i >= 0 else None
        if not m: return None
        if m[1]: return int(m[1], 16)
        for j in range(i - 1, max(i - 6, 0), -1):
            k = KONST.fullmatch(self.lines[j])
            if k and k[1] == m[2]: return int(k[2], 16)
            if f'c->r[{m[2]}] = ' in self.lines[j] or not self.lines[j].startswith('\t'): return None
        return None


SEED = {}
def solve(fns):
    F = {a: Fn(a, l) for a, l in fns.items()}
    IN = {a: (ARGS if f.hle else 0) for a, f in F.items()}
    RET = {a: RET0 for a in F}
    NEED = {a: 0 for a in F}      # какие из r3, r4, f1 вызывающие действительно читают: функция может вернуть свой аргумент, не тронув его
    callers = {a: set() for a in F}
    for a, f in F.items():
        for g in f.call:
            if g: callers[g].add(a)
    todo = sorted(F, reverse=True); inq = set(todo); star = {}
    while todo:
        a = todo.pop(); inq.discard(a); f = F[a]
        if f.hle: continue
        n = len(f.lines); fi = f.first
        cin = [0] * n; cret = [0] * n
        for i in range(fi, n):
            g = f.call[i]
            if g is not None: cin[i] = IN[g] if g else ARGS; cret[i] = RET[g] if g else RET0
        # M: сохраняемый регистр изменён; J: испорчен вызовом
        M = [0] * n; J = [0] * n; first = True; ch = True
        M_out_nv = 0
        while ch:
            ch = False
            for i in range(fi, n):
                m, j = M[i], J[i]; w = f.W[i]
                m2 = (m | (w & NV)) & ~f.irest[i]; j2 = j & ~w
                if f.call[i] is not None:
                    m2 |= cret[i] & NV; j3 = (j2 | VOL) & ~cret[i]
                    j2 = j3 | (j2 if f.cond[i] else 0)
                for s in f.succ[i]:
                    if (m2 & ~M[s]) or (j2 & ~J[s]): M[s] |= m2; J[s] |= j2; ch = True
        # чтение испорченного регистра: его вернула вызванная функция
        want = 0
        for i in range(fi, n):
            r = f.R[i] & J[i]
            g = f.call[i]
            if r and a not in SEED: SEED[a] = (r & J[i], f.lines[i].strip()[:90])
            if f.exit[i] and g is None: r |= RET[a] & ~RET0 & J[i]
            want |= r
        if want:
            # назад по графу: какие вызовы отдают нужные биты
            D = [0] * n; ch = True
            while ch:
                ch = False
                for i in range(n - 1, fi - 1, -1):
                    o = 0
                    for s in f.succ[i]: o |= D[s]
                    g = f.call[i]
                    if g is not None:
                        x = o & VOL & ~cret[i]
                        if x:
                            if g:
                                if x & ~RET[g] or x & ~IN[g]:
                                    RET[g] |= x; IN[g] |= x
                                    for c in callers[g] | {g}:
                                        if c not in inq: inq.add(c); todo.append(c)
                            else: star[a] = star.get(a, 0) | x
                        o = o & ~VOL if not f.cond[i] else o
                    r = f.R[i] & J[i]
                    if f.exit[i] and g is None: r |= RET[a] & ~RET0 & J[i]
                    v = r | (o & ~f.W[i])
                    if v != D[i]: D[i] = v; ch = True
        D = [0] * n; ch = True
        while ch:
            ch = False
            for i in range(n - 1, fi - 1, -1):
                o = 0
                for s in f.succ[i]: o |= D[s]
                g = f.call[i]
                if g is not None:
                    x = ((o | RET0) if f.exit[i] else o) & RET0
                    if g and x & ~NEED[g]:
                        NEED[g] |= x
                        if g not in inq: inq.add(g); todo.append(g)
                    if not f.cond[i]: o &= ~VOL
                    o |= cin[i]
                elif f.exit[i]: o |= RET0
                v = (f.R[i] | (o & ~f.W[i])) & RET0
                if v != D[i]: D[i] = v; ch = True
        # живость на входе
        live = [0] * n; ch = True
        while ch:
            ch = False
            for i in range(n - 1, fi - 1, -1):
                o = 0
                for s in f.succ[i]: o |= live[s]
                if f.call[i] is not None:
                    if not f.cond[i]: o &= ~(VOL | cret[i])
                    o |= cin[i]
                elif f.exit[i]: o |= NEED[a]
                v = (f.R[i] & ~f.isave[i]) | (o & ~f.W[i])
                if v != live[i]: live[i] = v; ch = True
        inn = live[fi] if fi < n else 0
        ret = 0
        for i in range(fi, n):
            if f.exit[i]:
                m = (M[i] | (f.W[i] & NV)) & ~f.irest[i]
                if f.call[i] is not None:
                    m |= cret[i] & NV; ret |= cret[i] & VOL & ~RET0 & 0
                    g = f.call[i]
                    if g and RET[a] & VOL & ~RET[g]:
                        RET[g] |= RET[a] & VOL; IN[g] |= RET[a] & VOL & ~RET0
                        for c in callers[g] | {g}:
                            if c not in inq: inq.add(c); todo.append(c)
                ret |= m
        ret &= NVR | NVF
        ret |= (ret & NVF) << 32
        inn |= ret                                       # вернуть можно только то, что вызывающий передал
        if (inn & ~IN[a]) or (ret & ~RET[a]):
            IN[a] |= inn; RET[a] |= ret
            for c in callers[a]:
                if c not in inq: inq.add(c); todo.append(c)
    return F, IN, RET, star


def rewrite(f, IN, RET):
    """Новый текст функции."""
    n, fi = len(f.lines), f.first
    L = f.used & ~FIXED
    cin = [0] * n; cret = [0] * n; touched = 0
    for i in range(fi, n):
        g = f.call[i]
        if g is not None:
            cin[i] = IN[g] if g else ARGS; cret[i] = RET[g] if g else RET0; touched |= cin[i] | cret[i]
    # A: сохранение и восстановление можно убрать
    saved = real = 0
    for i in range(fi, n):
        saved |= f.isave[i]; real |= f.R[i] & ~f.isave[i] & ~f.M0[i] & NV
    drop = saved & ~touched & ~real & ~RET[f.addr] & ~IN[f.addr]
    for b in bits(drop & NVF):                           # пара сохраняется одной командой
        if saved & (b << 32) and not drop & (b << 32): drop &= ~b
    for b in bits(drop & NVP):
        if not drop & (b >> 32): drop &= ~b
    R = [f.R[i] & ~(f.isave[i] & drop) for i in range(n)]
    W = [f.W[i] & ~(f.irest[i] & drop) for i in range(n)]
    # ps1 сохраняемых регистров, которые функция не сохраняла: наружу не отдаём
    keep = RET[f.addr] | (NV & L & ~drop & (saved | touched))
    # возможно отличается от контекста
    D = [0] * n; flush = [0] * n; ch = True
    while ch:
        ch = False
        for i in range(fi, n):
            d = D[i] | W[i]
            fl = 0
            if f.call[i] is not None:
                fl = cin[i]
                if f.exit[i]: fl |= keep & ~RET0
            elif f.exit[i]: fl = keep
            flush[i] = d & fl & L
            o = d & ~flush[i]
            if f.call[i] is not None: o &= ~(VOL | cret[i])
            if f.cond[i]: o |= d
            for s in f.succ[i]:
                if o & ~D[s]: D[s] |= o; ch = True
    # какие значения надо прочитать из контекста
    T = [0] * n; reload = [0] * n; ch = True
    while ch:
        ch = False
        for i in range(n - 1, fi - 1, -1):
            o = 0
            for s in f.succ[i]: o |= T[s]
            if f.call[i] is not None:
                reload[i] = 0 if f.exit[i] else o & (cret[i] | VOL) & L
                o = o & ~(VOL | cret[i]) if not f.cond[i] else o
            v = R[i] | ((flush[i] | o) & ~W[i])
            if v != T[i]: T[i] = v; ch = True
    entry = T[fi] & L if fi < n else 0
    put = lambda m: ''.join(f'{ctxname(b)} = {name(b)}; ' for b in bits(m))
    get = lambda m: ''.join(f' {name(b)} = {ctxname(b)};' for b in bits(m))
    sub = lambda t: TOK.sub(lambda m: m[0] if bit(m) & FIXED else name(bit(m)), t)
    out = list(f.lines[:fi]); has_label = False
    iu = [b for b in bits(L) if not 32 <= b.bit_length() - 1 < 96]; fu = [b for b in bits(L) if 32 <= b.bit_length() - 1 < 96]
    ini = lambda b: f'{name(b)} = {ctxname(b) if b & entry else 0}'
    if iu: out.append('\tuint32_t ' + ', '.join(map(ini, iu)) + ';')
    if fu: out.append('\tdouble ' + ', '.join(map(ini, fu)) + ';')
    for i in range(fi, n):
        x = f.lines[i]
        if not x.startswith('\t'): out.append(x); continue
        dr = (f.isave[i] | f.irest[i]) & drop
        m = LOOP.fullmatch(x)
        if m:
            s = int(m[1]); t = ''
            for r in range(s, 32):
                if Rb(r) & dr: continue
                e = f'ea + {4 * (r - s)}' if r > s else 'ea'
                v = f'c->r[{r}]' if Rb(r) & FIXED else f'r{r}'
                t += f' {m[2]}(base, {e}, {v});' if m[2] else f' {v} = {m[3]}(base, {e});'
            if t: out.append('\t' + t[1:])
            continue
        if dr: continue
        m = PSQ.fullmatch(x)
        if m:
            k = m[3]
            if m[1] == 'load': out.append(f'\t{{ PPCPair v_ = ppc_psq_loadP{m[2]}(base, ea, {m[4]}, c->gqr[{m[5]}]); d{k} = v_.a; p{k} = v_.b; }}')
            else: out.append(f'\tppc_psq_storeP{m[2]}(base, ea, d{k}, p{k}, {m[4]}, c->gqr[{m[5]}]);')
            continue
        if f.call[i] is not None:
            m = CALL.search(x); p, q = m.start(), m.end()
            k = x.rfind('KFLUSH ', 0, p); s = p if k < 0 or k + 7 != p else k
            assert x[q] == ';', x
            call = x[p:q + 1]
            if f.call[i] == 0 and flush[i] & CTR: raise ValueError(x)
            out.append(sub(x[:s]) + put(flush[i]) + x[s:p] + sub(call) + get(reload[i]) + sub(x[q + 1:]))
            continue
        x = sub(x)
        if f.exit[i] and flush[i]:
            if f.cond[i]: assert x.endswith(' return;'), x; x = x[:-7] + '{ ' + put(flush[i]) + 'return; }'
            else: assert x.count('return;') == 1, x; x = x.replace('return;', put(flush[i]) + 'return;')
        out.append(x)
    return out, bin(drop & ~NVP).count('1')


def reg_locals(fns):
    F, IN, RET, star = solve(fns)
    out = {}; leg = dropped = 0
    for a, f in F.items():
        if f.legacy: out[a] = f.lines; leg += 1; continue
        out[a], k = rewrite(f, IN, RET); dropped += k
    sh = lambda m: ' '.join(name(b) for b in bits(m))
    nin = [a for a in F if IN[a] & NV and not F[a].hle]; nret = [a for a in F if RET[a] & NV]
    print(f'Регистры в локальных переменных: {len(F) - leg} функций, по-старому {leg}, убрано сохранений {dropped}')
    print(f'  читают чужие сохраняемые регистры: {len(nin)}, меняют их: {len(nret)}, возвращают лишнее: {sum(1 for a in F if RET[a] & VOL & ~RET0)}, испорчено после косвенных вызовов: {len(star)}')
    for t, s, V in (('IN', nin, IN), ('RET', nret, RET)):
        print('  ' + t + ': ' + '; '.join(f'{a:08X} {sh(V[a] & NV)}'[:60] for a in s[:14]))
    print('  после косвенных: ' + '; '.join(f'{a:08X} {sh(m)}' for a, m in list(star.items())[:14]))
    return out
