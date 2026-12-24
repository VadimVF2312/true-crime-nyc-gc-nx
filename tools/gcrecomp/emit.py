"""Генератор C-кода из инструкций Gekko (PowerPC 750CL + paired singles).

Сигнатура каждой функции:  void f_XXXXXXXX(PPCContext* c, uint8_t* base)
Макросы и помощники (R32/W32/CRBIT/...) определены в runtime/include/ppc.h.

Поля регистра условий живут в локальных переменных k0..k7 (cr_locals): по ABI cr0, cr1, cr5–cr7 вызов не
сохраняет, а cr2–cr4 вызываемая функция обязана вернуть прежними, поэтому между функциями их передавать не нужно.
Исключения (аргументы функций с переменным числом параметров, переходы в середину чужой функции) обработаны.
"""
import re
from .analyze import sext16, sext26, branch_info


def mask32(mb, me):
    if mb <= me:
        m = ((0xFFFFFFFF >> mb) & (0xFFFFFFFF << (31 - me))) & 0xFFFFFFFF
    else:
        m = ((0xFFFFFFFF >> mb) | (0xFFFFFFFF << (31 - me))) & 0xFFFFFFFF
    return m


def h(v):
    return '0x%XU' % (v & 0xFFFFFFFF)


class Unsupported(Exception):
    pass


_CALL = re.compile(r'\b(?:f_[0-9A-F]{8}|ppc_call)\(c, base')
_VOL = {0, 1, 5, 6, 7}


def _args(t, i):
    """Аргументы вызова, t[i] — сразу после '('; возвращает (список, позиция после ')')."""
    d, st, out = 0, i, []
    while True:
        ch = t[i]
        if ch == '(': d += 1
        elif ch == ')':
            if d == 0: out.append(t[st:i].strip()); return out, i + 1
            d -= 1
        elif ch == ',' and d == 0: out.append(t[st:i].strip()); st = i + 1
        i += 1


_CR = re.compile(r'\b(CRBIT|CRSETBIT|CRGETF|CRSETF|ppc_cmpw|ppc_cmplw|ppc_rc0|ppc_rc1|ppc_fcmp)\(c')


def cr_rewrite(ln):
    """Строка с обращениями к CR -> (новая строка, читаемые поля, записываемые поля)."""
    rd, wr = set(), set()
    m = re.fullmatch(r'\tc->r\[(\d+)\] = c->cr;', ln)
    if m: return f'\tKFLUSH c->r[{m[1]}] = c->cr;', {'all'}, wr
    m = re.fullmatch(r'\t(c->cr = \(.* & 0x([0-9A-F]+)U\) \| \(c->cr & .*\);)', ln)
    if m:
        mask = int(m[2], 16); fs = [f for f in range(8) if mask >> (28 - 4 * f) & 15]
        return '\t' + m[1] + ''.join(f' k{f} = CRGETF(c, {f});' for f in fs), rd, set(fs)
    if 'c->cr' in ln: raise ValueError(ln)
    out, i = '', 0
    while True:
        m = _CR.search(ln, i)
        if not m: return out + ln[i:], rd, wr
        a, j = _args(ln, m.end() - 1); n = m[1]; a = a[1:]
        def sub(x):
            y, r, w = cr_rewrite(x); rd.update(r); return y
        out += ln[i:m.start()]
        if n == 'CRBIT':
            b = int(a[0]); rd.add(b >> 2); out += f'((k{b >> 2} >> {3 - (b & 3)}) & 1u)'
        elif n == 'CRGETF': rd.add(int(a[0])); out += f'k{a[0]}'
        elif n == 'CRSETBIT':
            b = int(a[0]); f = b >> 2; v = sub(a[1]); rd.add(f); wr.add(f)
            out += f'k{f} = (k{f} & {15 & ~(8 >> (b & 3))}u) | ((uint32_t)({v}) << {3 - (b & 3)}); CRSETF(c, {f}, k{f})'
        elif n == 'CRSETF': f = int(a[0]); v = sub(a[1]); wr.add(f); out += f'k{f} = ({v}) & 15u'
        elif n == 'ppc_rc0': wr.add(0); out += f'k0 = ppc_k_cmpw(c->xer_so, (int32_t)({a[0]}), 0)'
        elif n == 'ppc_rc1': wr.add(1); out += 'k1 = (c->fpscr >> 28) & 15u'
        elif n == 'ppc_fcmp': f = int(a[0]); wr.add(f); out += f'k{f} = ppc_k_fcmp({a[1]}, {a[2]})'
        else: f = int(a[0]); wr.add(f); out += f'k{f} = ppc_k_{n[4:]}(c->xer_so, {a[1]}, {a[2]})'
        i = j


def cr_analyze(lines):
    """Возвращает (новые строки, поля, нужные на входе, использованные поля) или None — оставить как есть."""
    if any('jmp' in x or 'eh_' in x for x in lines): return None
    new, R, W = [], [], []
    for x in lines:
        y, r, w = cr_rewrite(x); new.append(y); R.append(r); W.append(w)
    used = {f for r in R for f in r if f != 'all'} | {f for w in W for f in w}
    lab = {x[:-2]: i for i, x in enumerate(lines) if x.startswith('L_')}
    succ = []
    for i, x in enumerate(lines):
        t = x.strip(); s = {lab[l] for l in re.findall(r'goto (L_\w+);', t)}
        if t.startswith('PPC_BACKEDGE'): stop = True
        else: stop = (t.startswith(('goto ', 'return;', 'switch ')) or (not t.startswith('if ') and t.endswith('return;')))
        if not stop and i + 1 < len(lines): s.add(i + 1)
        succ.append(s)
    live = [set() for _ in lines]; ch = True
    while ch:
        ch = False
        for i in range(len(lines) - 1, -1, -1):
            o = set().union(*(live[j] for j in succ[i])) if succ[i] else set()
            r = {f for f in R[i] if f != 'all'}
            v = r | (o - W[i])
            if v != live[i]: live[i] = v; ch = True
    # поле читается после вызова без новой записи — функция вернула признак в CR (ручной ассемблер)
    dirty = [set() for _ in lines]; ch = True
    while ch:
        ch = False
        for i, x in enumerate(lines):
            d = set(dirty[i])
            if _CALL.search(x): d |= _VOL
            d -= W[i]
            for j in succ[i]:
                if not d <= dirty[j]: dirty[j] |= d; ch = True
    if any((R[i] - {'all'}) & dirty[i] for i in range(len(lines))): return None
    return new, live[1] if len(live) > 1 else set(), used


def cr_locals(fns):
    """fns: адрес -> строки функции. Переводит CR в локальные переменные там, где это безопасно."""
    info = {a: cr_analyze(l) for a, l in fns.items()}
    need = {a for a, v in info.items() if v and v[1]}       # читают CR вызывающего
    need |= {a for a, v in info.items() if v is None}
    out, n = {}, 0
    for a, l in fns.items():
        v = info[a]
        if v is None or not v[2]: out[a] = l; n += v is None; continue
        new, inn, used = v; u = sorted(used)
        flush = 'KFLUSH '
        def fix(x):
            return re.sub(r'\bf_([0-9A-F]{8})\(c, base\)', lambda m: (flush + m[0]) if int(m[1], 16) in need else m[0], x)
        body = [fix(x) for x in new[1:]]
        decl = '\tuint32_t ' + ', '.join(f'k{f} = ' + (f'CRGETF(c, {f})' if f in inn else '0') for f in u) + ';'
        out[a] = ['#define KFLUSH ' + ' '.join(f'CRSETF(c, {f}, k{f});' for f in u), new[0], decl] + body + ['#undef KFLUSH']
    print(f'CR в локальных переменных: {len(fns) - n} функций, по-старому {n}, читают CR вызывающего {len([1 for v in info.values() if v and v[1]])}')
    return out


class FunctionEmitter:
    save_context = None   # адрес OSSaveContext: в месте вызова вставляется setjmp
    catches = {}          # функция -> адреса блоков catch (extab.py)
    probes = set()        # адреса, перед которыми вставляется rt_probe (отладка)

    def __init__(self, ana, start, end, func_set, hle=None):
        self.a = ana
        self.start, self.end = start, end
        self.funcs = func_set
        self.hle = hle or {}
        self.lines = []
        self.labels = set()
        self.unimpl = 0
        self.catch = sorted(self.catches.get(start, ()))
        self.pop = 'c->eh_top = eh_.prev; ' if self.catch else ''   # перед каждым выходом
        self.body = 1

    # ------------------------------------------------------------------
    def inside(self, t):
        return self.start <= t < self.end

    def collect_labels(self):
        pc = self.start
        while pc < self.end:
            w = self.a.w(pc)
            bi = branch_info(w, pc) if w is not None else None
            if bi and bi[1] is not None and not bi[2] and self.inside(bi[1]):
                self.labels.add(bi[1])
            if bi and bi[0] == 'bctr' and pc in self.a.jump_tables:
                for t in self.a.jump_tables[pc][1]:
                    if self.inside(t):
                        self.labels.add(t)
            pc += 4

    def out(self, s):
        self.lines.append('\t' + s)

    def call(self, t, pc):
        name = f'f_{t:08X}'
        if t == self.save_context:
            return (f'{{ void* jb_ = hle_ctx_prepare(c, base); if (setjmp(*(jmp_buf*)jb_)) c->r[3] = 1; '
                    f'else {{ c->lr = {h(pc + 4)}; {name}(c, base); hle_ctx_commit(c, base, jb_); }} }}')
        if t in self.funcs:
            return f'c->lr = {h(pc + 4)}; {name}(c, base);'
        return f'c->lr = {h(pc + 4)}; ppc_call(c, base, {h(t)});'

    def goto(self, t, pc):
        if t <= pc:
            return f'PPC_BACKEDGE(c); goto L_{t:08X};'
        return f'goto L_{t:08X};'

    def tail(self, t):
        if t in self.funcs:
            return f'{self.pop}f_{t:08X}(c, base); return;'
        return f'{self.pop}ppc_call(c, base, {h(t)}); return;'

    # ------------------------------------------------------------------
    def emit(self):
        name = f'f_{self.start:08X}'
        self.lines.append(f'void {name}(PPCContext* c, uint8_t* base) {{')
        if self.start in self.hle:
            self.out(f'hle_{self.hle[self.start]}(c, base);')
            self.lines.append('}')
            return self.lines
        self.out('uint32_t ea; uint64_t t64; double fa, fb; (void)ea; (void)t64; (void)fa; (void)fb;')
        self.collect_labels()
        if self.catch:
            # раскрутчик исключений передаёт управление сюда через longjmp (hle_ThrowRestore)
            self.labels.update(self.catch)
            self.out(f'PPCCatch eh_; eh_.prev = c->eh_top; eh_.func = {h(self.start)}; eh_.sp = c->r[1]; c->eh_top = &eh_;')
            cases = ' '.join(f'case {h(t)}: goto L_{t:08X};' for t in self.catch)
            self.out(f'if (setjmp(eh_.jb)) switch (c->eh_target) {{ {cases} default: ppc_unimpl(c, base, c->eh_target, 0); }}')
            self.body = len(self.lines)
        pc = self.start
        while pc < self.end:
            w = self.a.w(pc)
            if pc in self.labels:
                self.lines.append(f'L_{pc:08X}:;')
            if pc in self.probes:
                self.out(f'rt_probe(c, base, {h(pc)});')
            n0 = len(self.lines)
            try:
                self.insn(pc, w)
                # отладка (-DPPC_SPCHECK): проверка r1 после каждой инструкции, которая его пишет
                if any('c->r[1] = ' in ln for ln in self.lines[n0:]):
                    k = len(self.lines)
                    while k > n0 and ('return;' in self.lines[k - 1] or 'goto ' in self.lines[k - 1]):
                        k -= 1
                    self.lines.insert(k, f'\tPPC_SPCHECK(c, {h(pc)});')
                    self.lines.insert(n0, '\tPPC_SPSAVE(c);')
            except Unsupported:
                self.unimpl += 1
                self.out(f'ppc_unimpl(c, base, {h(pc)}, {h(w)});')
            pc += 4
        # проваливание за конец функции = хвостовой вызов следующей
        last = self.a.w(self.end - 4)
        bi = branch_info(last, self.end - 4) if last is not None else None
        if not (bi and bi[0] in ('b', 'blr', 'bctr', 'rfi') and not bi[2]):
            self.out(self.tail(self.end))
        self.lines.append('}')
        if not any('jmp' in x for x in self.lines):
            self.lines[0] = self.lines[0].replace('PPCContext* c,', 'PPCContext* restrict c,').replace('uint8_t* base', 'uint8_t* restrict base')
        return self.lines

    # ------------------------------------------------------------------
    def insn(self, pc, w):
        op = w >> 26
        rd, ra, rb = (w >> 21) & 31, (w >> 16) & 31, (w >> 11) & 31
        rc_ = (w >> 6) & 31
        Rc = w & 1
        simm = sext16(w & 0xFFFF)
        uimm = w & 0xFFFF
        R = lambda n: f'c->r[{n}]'
        F = lambda n: f'c->f[{n}]'
        P = lambda n: f'c->ps1[{n}]'
        o = self.out
        rc0 = lambda reg: o(f'ppc_rc0(c, {reg});') if Rc else None
        base_ea = lambda: f'({R(ra)} + {h(simm)})' if ra else h(simm)
        x_ea = lambda: f'({R(ra)} + {R(rb)})' if ra else R(rb)

        if w == 0:
            o(f'ppc_unimpl(c, base, {h(pc)}, 0); /* заполнитель */')
            return

        # ---------------- ветвления
        bi = branch_info(w, pc)
        if bi:
            return self.branch(pc, w, bi)

        if op == 7:  o(f'{R(rd)} = (uint32_t)((int32_t){R(ra)} * {simm});'); return
        if op == 8:
            o(f'c->xer_ca = ((uint64_t)(uint32_t)~{R(ra)} + {h(simm)} + 1) >> 32; {R(rd)} = {h(simm)} - {R(ra)};'); return
        if op == 10: o(f'ppc_cmplw(c, {rd >> 2}, {R(ra)}, {h(uimm)});'); return
        if op == 11: o(f'ppc_cmpw(c, {rd >> 2}, (int32_t){R(ra)}, {simm});'); return
        if op in (12, 13):
            o(f't64 = (uint64_t){R(ra)} + {h(simm)}; c->xer_ca = t64 >> 32; {R(rd)} = (uint32_t)t64;')
            if op == 13: o(f'ppc_rc0(c, {R(rd)});')
            return
        if op == 14: o(f'{R(rd)} = {(R(ra) + " + ") if ra else ""}{h(simm)};'); return
        if op == 15: o(f'{R(rd)} = {(R(ra) + " + ") if ra else ""}{h(uimm << 16)};'); return
        if op == 17: o(f'ppc_sc(c, base);'); return
        if op in (20, 21, 23):
            sh, mb, me = rb, (w >> 6) & 31, (w >> 1) & 31
            m = mask32(mb, me)
            rot = f'ROTL32({R(rd)}, {sh})' if op != 23 else f'ROTL32({R(rd)}, {R(rb)} & 31)'
            if op == 21 and sh == 0:
                rot = R(rd)
            if op == 20:
                o(f'{R(ra)} = ({rot} & {h(m)}) | ({R(ra)} & {h(~m)});')
            else:
                o(f'{R(ra)} = {rot} & {h(m)};')
            rc0(R(ra)); return
        if op == 24: o(f'{R(ra)} = {R(rd)} | {h(uimm)};'); return
        if op == 25: o(f'{R(ra)} = {R(rd)} | {h(uimm << 16)};'); return
        if op == 26: o(f'{R(ra)} = {R(rd)} ^ {h(uimm)};'); return
        if op == 27: o(f'{R(ra)} = {R(rd)} ^ {h(uimm << 16)};'); return
        if op == 28: o(f'{R(ra)} = {R(rd)} & {h(uimm)}; ppc_rc0(c, {R(ra)});'); return
        if op == 29: o(f'{R(ra)} = {R(rd)} & {h(uimm << 16)}; ppc_rc0(c, {R(ra)});'); return

        # ---------------- загрузки/сохранения D-формы
        if 32 <= op <= 55:
            n0 = len(self.lines)
            self.load_store_d(op, rd, ra, simm, base_ea)
            if ra in (1, 2, 13): self.ram_only(n0)
            return
        if op in (56, 57, 60, 61):
            d12 = w & 0xFFF
            d12 = d12 - 0x1000 if d12 & 0x800 else d12
            W, I = (w >> 15) & 1, (w >> 12) & 7
            ea = (f'({R(ra)} + {h(d12)})' if ra or op in (57, 61) else h(d12))
            o(f'ea = {ea};')
            if op in (56, 57):
                o(f'ppc_psq_load(c, base, ea, {rd}, {W}, {I});')
            else:
                o(f'ppc_psq_store(c, base, ea, {rd}, {W}, {I});')
            if ra in (1, 2, 13): self.ram_only(len(self.lines) - 1)
            if op in (57, 61): o(f'{R(ra)} = ea;')
            return

        if op == 19: return self.op19(w, rd, ra, rb)
        if op == 31: return self.op31(pc, w, rd, ra, rb, Rc, x_ea)
        if op == 59: return self.op59(w, rd, ra, rb, rc_, Rc)
        if op == 63: return self.op63(w, rd, ra, rb, rc_, Rc)
        if op == 4:  return self.op4(w, rd, ra, rb, rc_, Rc, x_ea)
        if op == 3:  o(f'ppc_trap(c, base, {h(pc)});'); return  # twi
        raise Unsupported()

    def ram_only(self, n0):
        for i in range(n0, len(self.lines)):
            self.lines[i] = re.sub(r'\b(RF?(?:8|16|32|64)|WF?(?:8|16|32|64)|ppc_psq_load|ppc_psq_store)\(', r'\1S(', self.lines[i])

    # ------------------------------------------------------------------
    def branch(self, pc, w, bi):
        kind, t, link = bi
        o = self.out
        bo, bI = (w >> 21) & 31, (w >> 16) & 31
        pre, cond = '', []
        if (w >> 26) == 18:
            bo = 0x14  # у I-формы нет поля BO: биты 6..10 — часть смещения
        if not bo & 4:
            pre = 'c->ctr--; '
            cond.append('c->ctr == 0' if bo & 2 else 'c->ctr != 0')
        if not bo & 0x10:
            cond.append(f'CRBIT(c, {bI})' if bo & 8 else f'!CRBIT(c, {bI})')
        cexpr = ' && '.join(cond) if cond else '1'
        op = w >> 26
        if op in (16, 18):
            if link:
                act = self.call(t, pc)
            elif self.inside(t) and t != self.start:
                act = self.goto(t, pc)
            elif t == self.start and op == 16:
                act = self.goto(t, pc)
            elif t == self.start:
                act = self.goto(t, pc)
                self.labels.add(t)
            else:
                act = self.tail(t)
            if kind == 'b':
                if pre: o(pre)
                o(act)
            else:
                o(f'{pre}if ({cexpr}) {{ {act} }}')
            if t == self.start and not link and f'L_{t:08X}:;' not in self.lines:
                self.lines.insert(self.body, f'L_{t:08X}:;')
            return
        if kind in ('blr', 'bclr'):
            if link:
                act = f'{{ uint32_t t = c->lr; c->lr = {h(pc + 4)}; ppc_call(c, base, t); }}'
            else:
                act = f'{{ {self.pop}return; }}' if self.pop else 'return;'
            if kind == 'blr':
                if pre: o(pre)
                o(act)
            else:
                o(f'{pre}if ({cexpr}) {act}')
            return
        if kind in ('bctr', 'bcctr'):
            if link:
                act = f'c->lr = {h(pc + 4)}; ppc_call(c, base, c->ctr);'
            elif pc in self.a.jump_tables:
                _, targets, table, _ = self.a.jump_tables[pc]
                cases = ' '.join(f'case {h(t)}: goto L_{t:08X};' for t in sorted(set(targets)) if self.inside(t))
                act = f'switch (c->ctr) {{ {cases} default: {self.pop}ppc_call(c, base, c->ctr); return; }}'
            else:
                act = f'{self.pop}ppc_call(c, base, c->ctr); return;'
            if kind == 'bctr':
                o(act)
            else:
                o(f'if ({cexpr}) {{ {act} }}')
            return
        if kind == 'rfi':
            o('ppc_rfi(c, base); return;')
            return
        raise Unsupported()

    # ------------------------------------------------------------------
    def load_store_d(self, op, rd, ra, simm, base_ea):
        o = self.out
        R = lambda n: f'c->r[{n}]'
        upd = op in (33, 35, 37, 39, 41, 43, 45, 49, 51, 53, 55)
        ea = f'({R(ra)} + {h(simm)})' if upd else base_ea()
        o(f'ea = {ea};')
        table = {
            32: f'{R(rd)} = R32(base, ea);', 33: f'{R(rd)} = R32(base, ea);',
            34: f'{R(rd)} = R8(base, ea);', 35: f'{R(rd)} = R8(base, ea);',
            36: f'W32(base, ea, {R(rd)});', 37: f'W32(base, ea, {R(rd)});',
            38: f'W8(base, ea, {R(rd)});', 39: f'W8(base, ea, {R(rd)});',
            40: f'{R(rd)} = R16(base, ea);', 41: f'{R(rd)} = R16(base, ea);',
            42: f'{R(rd)} = (uint32_t)(int16_t)R16(base, ea);', 43: f'{R(rd)} = (uint32_t)(int16_t)R16(base, ea);',
            44: f'W16(base, ea, {R(rd)});', 45: f'W16(base, ea, {R(rd)});',
            48: f'c->f[{rd}] = c->ps1[{rd}] = RF32(base, ea);', 49: f'c->f[{rd}] = c->ps1[{rd}] = RF32(base, ea);',
            50: f'c->f[{rd}] = RF64(base, ea);', 51: f'c->f[{rd}] = RF64(base, ea);',
            52: f'WF32(base, ea, c->f[{rd}]);', 53: f'WF32(base, ea, c->f[{rd}]);',
            54: f'WF64(base, ea, c->f[{rd}]);', 55: f'WF64(base, ea, c->f[{rd}]);',
        }
        if op == 46:
            o(f'for (int i = {rd}; i < 32; i++, ea += 4) c->r[i] = R32(base, ea);'); return
        if op == 47:
            o(f'for (int i = {rd}; i < 32; i++, ea += 4) W32(base, ea, c->r[i]);'); return
        o(table[op])
        if upd:
            o(f'{R(ra)} = ea;')

    # ------------------------------------------------------------------
    def op19(self, w, d, a, b):
        o = self.out
        xo = (w >> 1) & 0x3FF
        ops = {257: '&', 129: '& !', 289: '== ', 225: '&', 33: '|', 449: '|', 417: '| !', 193: '^'}
        if xo == 0:
            o(f'CRSETF(c, {d >> 2}, CRGETF(c, {a >> 2}));'); return
        if xo == 150:
            return  # isync
        A, B = f'CRBIT(c, {a})', f'CRBIT(c, {b})'
        expr = {257: f'{A} & {B}', 129: f'{A} & !{B}', 289: f'{A} == {B}', 225: f'!({A} & {B})',
                33: f'!({A} | {B})', 449: f'{A} | {B}', 417: f'{A} | !{B}', 193: f'{A} ^ {B}'}.get(xo)
        if expr is None:
            raise Unsupported()
        o(f'CRSETBIT(c, {d}, ({expr}) & 1);')

    # ------------------------------------------------------------------
    def op31(self, pc, w, d, a, b, Rc, x_ea):
        o = self.out
        R = lambda n: f'c->r[{n}]'
        xo = (w >> 1) & 0x3FF
        xo9 = xo & 0x1FF
        rc0 = lambda reg: o(f'ppc_rc0(c, {reg});') if Rc else None
        # XO-форма арифметики (OE игнорируется — CodeWarrior его почти не генерирует)
        arith = {
            266: f'{R(d)} = {R(a)} + {R(b)};',
            40: f'{R(d)} = {R(b)} - {R(a)};',
            104: f'{R(d)} = (uint32_t)-(int32_t){R(a)};',
            235: f'{R(d)} = (uint32_t)((int32_t){R(a)} * (int32_t){R(b)});',
            75: f'{R(d)} = (uint32_t)(((int64_t)(int32_t){R(a)} * (int32_t){R(b)}) >> 32);',
            11: f'{R(d)} = (uint32_t)(((uint64_t){R(a)} * {R(b)}) >> 32);',
            491: f'{R(d)} = ppc_divw({R(a)}, {R(b)});',
            459: f'{R(d)} = {R(b)} ? {R(a)} / {R(b)} : 0;',
            10: f't64 = (uint64_t){R(a)} + {R(b)}; c->xer_ca = t64 >> 32; {R(d)} = (uint32_t)t64;',
            8: f't64 = (uint64_t)(uint32_t)~{R(a)} + {R(b)} + 1; c->xer_ca = t64 >> 32; {R(d)} = (uint32_t)t64;',
            138: f't64 = (uint64_t){R(a)} + {R(b)} + c->xer_ca; c->xer_ca = t64 >> 32; {R(d)} = (uint32_t)t64;',
            136: f't64 = (uint64_t)(uint32_t)~{R(a)} + {R(b)} + c->xer_ca; c->xer_ca = t64 >> 32; {R(d)} = (uint32_t)t64;',
            202: f't64 = (uint64_t){R(a)} + c->xer_ca; c->xer_ca = t64 >> 32; {R(d)} = (uint32_t)t64;',
            200: f't64 = (uint64_t)(uint32_t)~{R(a)} + c->xer_ca; c->xer_ca = t64 >> 32; {R(d)} = (uint32_t)t64;',
            234: f't64 = (uint64_t){R(a)} + c->xer_ca + 0xFFFFFFFFULL; c->xer_ca = t64 >> 32; {R(d)} = (uint32_t)t64;',
            232: f't64 = (uint64_t)(uint32_t)~{R(a)} + c->xer_ca + 0xFFFFFFFFULL; c->xer_ca = t64 >> 32; {R(d)} = (uint32_t)t64;',
        }
        if xo9 in arith and xo not in (0, 32):
            o(arith[xo9]); rc0(R(d)); return
        s, A = d, a  # для логических: rS = d, rA = a
        logic = {
            28: f'{R(A)} = {R(s)} & {R(b)};', 60: f'{R(A)} = {R(s)} & ~{R(b)};',
            444: f'{R(A)} = {R(s)} | {R(b)};', 412: f'{R(A)} = {R(s)} | ~{R(b)};',
            316: f'{R(A)} = {R(s)} ^ {R(b)};', 124: f'{R(A)} = ~({R(s)} | {R(b)});',
            476: f'{R(A)} = ~({R(s)} & {R(b)});', 284: f'{R(A)} = ~({R(s)} ^ {R(b)});',
            24: f'{R(A)} = ({R(b)} & 0x20) ? 0 : {R(s)} << ({R(b)} & 31);',
            536: f'{R(A)} = ({R(b)} & 0x20) ? 0 : {R(s)} >> ({R(b)} & 31);',
            792: f'{R(A)} = ppc_sraw(c, {R(s)}, {R(b)});',
            824: f'{R(A)} = ppc_srawi(c, {R(s)}, {b});',
            26: f'{R(A)} = {R(s)} ? (uint32_t)__builtin_clz({R(s)}) : 32;',
            922: f'{R(A)} = (uint32_t)(int16_t){R(s)};',
            954: f'{R(A)} = (uint32_t)(int8_t){R(s)};',
        }
        if xo in logic:
            o(logic[xo]); rc0(R(A)); return
        if xo == 0:  o(f'ppc_cmpw(c, {d >> 2}, (int32_t){R(a)}, (int32_t){R(b)});'); return
        if xo == 32: o(f'ppc_cmplw(c, {d >> 2}, {R(a)}, {R(b)});'); return
        if xo == 4:  o(f'ppc_trap(c, base, {h(pc)});'); return
        # индексные загрузки/сохранения
        lx = {
            23: ('R32', 0), 55: ('R32', 1), 87: ('R8', 0), 119: ('R8', 1),
            279: ('R16', 0), 311: ('R16', 1), 343: ('RS16', 0), 375: ('RS16', 1),
            534: ('R32BR', 0), 790: ('R16BR', 0), 20: ('R32', 0),
        }
        sx = {151: ('W32', 0), 183: ('W32', 1), 215: ('W8', 0), 247: ('W8', 1),
              407: ('W16', 0), 439: ('W16', 1), 662: ('W32BR', 0), 918: ('W16BR', 0)}
        if xo in lx:
            fn, u = lx[xo]
            o(f'ea = {"(" + R(a) + " + " + R(b) + ")" if u else x_ea()};')
            if fn == 'RS16': o(f'{R(d)} = (uint32_t)(int16_t)R16(base, ea);')
            else: o(f'{R(d)} = {fn}(base, ea);')
            if u: o(f'{R(a)} = ea;')
            return
        if xo in sx:
            fn, u = sx[xo]
            o(f'ea = {"(" + R(a) + " + " + R(b) + ")" if u else x_ea()};')
            o(f'{fn}(base, ea, {R(d)});')
            if u: o(f'{R(a)} = ea;')
            return
        if xo == 150:  # stwcx.
            o(f'ea = {x_ea()}; W32(base, ea, {R(d)}); CRSETF(c, 0, 2 | (c->xer_so & 1));'); return
        fl = {535: ('lfs', 0), 567: ('lfs', 1), 599: ('lfd', 0), 631: ('lfd', 1),
              663: ('stfs', 0), 695: ('stfs', 1), 727: ('stfd', 0), 759: ('stfd', 1), 983: ('stfiw', 0)}
        if xo in fl:
            k, u = fl[xo]
            o(f'ea = {"(" + R(a) + " + " + R(b) + ")" if u else x_ea()};')
            o({'lfs': f'c->f[{d}] = c->ps1[{d}] = RF32(base, ea);', 'lfd': f'c->f[{d}] = RF64(base, ea);',
               'stfs': f'WF32(base, ea, c->f[{d}]);', 'stfd': f'WF64(base, ea, c->f[{d}]);',
               'stfiw': f'W32(base, ea, (uint32_t)ppc_f2bits(c->f[{d}]));'}[k])
            if u: o(f'{R(a)} = ea;')
            return
        if xo == 597:  # lswi
            n = b or 32
            o(f'ea = {R(a) if a else "0"}; ppc_lswi(c, base, ea, {d}, {n});'); return
        if xo == 725:  # stswi
            n = b or 32
            o(f'ea = {R(a) if a else "0"}; ppc_stswi(c, base, ea, {d}, {n});'); return
        if xo in (533, 661):
            o(f'ea = {x_ea()}; ppc_{"lswi" if xo == 533 else "stswi"}(c, base, ea, {d}, c->xer_bc & 0x7F);'); return
        spr = ((w >> 16) & 31) | (((w >> 11) & 31) << 5)
        if xo == 339:
            if spr == 8: o(f'{R(d)} = c->lr;')
            elif spr == 9: o(f'{R(d)} = c->ctr;')
            else: o(f'{R(d)} = ppc_mfspr(c, {spr});')
            return
        if xo == 467:
            if spr == 8: o(f'c->lr = {R(d)};')
            elif spr == 9: o(f'c->ctr = {R(d)};')
            else: o(f'ppc_mtspr(c, base, {spr}, {R(d)});')
            return
        if xo == 371: o(f'{R(d)} = ppc_mftb(c, {spr});'); return
        if xo == 19:  o(f'{R(d)} = c->cr;'); return
        if xo == 144:
            crm = (w >> 12) & 0xFF
            m = 0
            for i in range(8):
                if crm & (0x80 >> i):
                    m |= 0xF0000000 >> (4 * i)
            o(f'c->cr = ({R(d)} & {h(m)}) | (c->cr & {h(~m)});'); return
        if xo == 512:
            o(f'CRSETF(c, {d >> 2}, (c->xer_so << 3) | (c->xer_ov << 2) | (c->xer_ca << 1)); c->xer_so = c->xer_ov = c->xer_ca = 0;'); return
        if xo == 83:  o(f'{R(d)} = c->msr;'); return
        if xo == 146: o(f'ppc_mtmsr(c, base, {R(d)});'); return
        if xo in (595, 659): o(f'{R(d)} = 0;'); return          # mfsr/mfsrin
        if xo in (210, 242, 306, 566): return                   # mtsr/mtsrin/tlbie/tlbsync
        if xo in (54, 86, 246, 278, 470, 982, 598, 854): return  # кэш/барьеры
        if xo == 1014:
            o(f'ea = ({x_ea()}) & ~31U; ppc_dcbz(c, base, ea);'); return
        raise Unsupported()

    # ------------------------------------------------------------------
    def op59(self, w, d, a, b, cc, Rc):
        o = self.out
        F = lambda n: f'c->f[{n}]'
        xo = (w >> 1) & 0x1F
        e = {18: f'{F(a)} / {F(b)}', 20: f'{F(a)} - {F(b)}', 21: f'{F(a)} + {F(b)}',
             25: f'{F(a)} * {F(cc)}', 24: f'1.0 / {F(b)}',
             28: f'fma({F(a)}, {F(cc)}, -{F(b)})', 29: f'fma({F(a)}, {F(cc)}, {F(b)})',
             30: f'-fma({F(a)}, {F(cc)}, -{F(b)})', 31: f'-fma({F(a)}, {F(cc)}, {F(b)})'}.get(xo)
        if e is None:
            raise Unsupported()
        o(f'c->f[{d}] = c->ps1[{d}] = (double)(float)({e});')
        if Rc: o('ppc_rc1(c);')

    def op63(self, w, d, a, b, cc, Rc):
        o = self.out
        F = lambda n: f'c->f[{n}]'
        xo5 = (w >> 1) & 0x1F
        e = {18: f'{F(a)} / {F(b)}', 20: f'{F(a)} - {F(b)}', 21: f'{F(a)} + {F(b)}',
             25: f'{F(a)} * {F(cc)}', 26: f'1.0 / sqrt({F(b)})',
             23: f'({F(a)} >= 0.0) ? {F(cc)} : {F(b)}',
             28: f'fma({F(a)}, {F(cc)}, -{F(b)})', 29: f'fma({F(a)}, {F(cc)}, {F(b)})',
             30: f'-fma({F(a)}, {F(cc)}, -{F(b)})', 31: f'-fma({F(a)}, {F(cc)}, {F(b)})'}.get(xo5)
        if e is not None:
            o(f'c->f[{d}] = {e};')
            if Rc: o('ppc_rc1(c);')
            return
        xo = (w >> 1) & 0x3FF
        if xo in (0, 32): o(f'ppc_fcmp(c, {d >> 2}, {F(a)}, {F(b)});'); return
        simple = {12: f'(double)(float){F(b)}', 40: f'-{F(b)}', 72: F(b),
                  136: f'-fabs({F(b)})', 264: f'fabs({F(b)})',
                  14: f'ppc_bits2f(0xFFF8000000000000ULL | (uint32_t)ppc_fctiw({F(b)}, c->fpscr & 3))',
                  15: f'ppc_bits2f(0xFFF8000000000000ULL | (uint32_t)ppc_fctiw({F(b)}, 1))'}
        if xo in simple:
            o(f'c->f[{d}] = {simple[xo]};')
            if Rc: o('ppc_rc1(c);')
            return
        if xo == 583: o(f'c->f[{d}] = ppc_bits2f((uint64_t)c->fpscr);'); return
        if xo == 711:
            fm = (w >> 17) & 0xFF
            o(f'ppc_mtfsf(c, {fm}, (uint32_t)ppc_f2bits({F(b)}));'); return
        if xo == 38: o(f'c->fpscr |= (0x80000000U >> {d});'); return
        if xo == 70: o(f'c->fpscr &= ~(0x80000000U >> {d});'); return
        if xo == 134:
            imm = (w >> 12) & 0xF
            sh = 28 - 4 * (d >> 2)
            o(f'c->fpscr = (c->fpscr & ~(0xFU << {sh})) | ({imm}U << {sh});'); return
        if xo == 64:
            o(f'CRSETF(c, {d >> 2}, (c->fpscr >> {28 - 4 * (a >> 2)}) & 0xF);'); return
        raise Unsupported()

    # ------------------------------------------------------------------
    def op4(self, w, d, a, b, cc, Rc, x_ea):
        o = self.out
        F = lambda n: f'c->f[{n}]'
        P = lambda n: f'c->ps1[{n}]'
        R = lambda n: f'c->r[{n}]'
        xo6 = (w >> 1) & 0x3F
        if xo6 in (6, 7, 38, 39):
            W, I = (w >> 10) & 1, (w >> 7) & 7
            u = xo6 >= 38
            o(f'ea = {"(" + R(a) + " + " + R(b) + ")" if u else x_ea()};')
            if xo6 in (6, 38): o(f'ppc_psq_load(c, base, ea, {d}, {W}, {I});')
            else: o(f'ppc_psq_store(c, base, ea, {d}, {W}, {I});')
            if u: o(f'{R(a)} = ea;')
            return
        xo5 = (w >> 1) & 0x1F
        S = lambda e: f'(double)(float)({e})'
        pairs = {
            18: (f'{F(a)} / {F(b)}', f'{P(a)} / {P(b)}'),
            20: (f'{F(a)} - {F(b)}', f'{P(a)} - {P(b)}'),
            21: (f'{F(a)} + {F(b)}', f'{P(a)} + {P(b)}'),
            25: (f'{F(a)} * {F(cc)}', f'{P(a)} * {P(cc)}'),
            12: (f'{F(a)} * {F(cc)}', f'{P(a)} * {F(cc)}'),
            13: (f'{F(a)} * {P(cc)}', f'{P(a)} * {P(cc)}'),
            14: (f'fma({F(a)}, {F(cc)}, {F(b)})', f'fma({P(a)}, {F(cc)}, {P(b)})'),
            15: (f'fma({F(a)}, {P(cc)}, {F(b)})', f'fma({P(a)}, {P(cc)}, {P(b)})'),
            28: (f'fma({F(a)}, {F(cc)}, -{F(b)})', f'fma({P(a)}, {P(cc)}, -{P(b)})'),
            29: (f'fma({F(a)}, {F(cc)}, {F(b)})', f'fma({P(a)}, {P(cc)}, {P(b)})'),
            30: (f'-fma({F(a)}, {F(cc)}, -{F(b)})', f'-fma({P(a)}, {P(cc)}, -{P(b)})'),
            31: (f'-fma({F(a)}, {F(cc)}, {F(b)})', f'-fma({P(a)}, {P(cc)}, {P(b)})'),
            10: (f'{F(a)} + {P(b)}', P(cc)),
            11: (F(cc), f'{F(a)} + {P(b)}'),
            23: (f'({F(a)} >= 0.0) ? {F(cc)} : {F(b)}', f'({P(a)} >= 0.0) ? {P(cc)} : {P(b)}'),
            24: (f'1.0 / {F(b)}', f'1.0 / {P(b)}'),
            26: (f'1.0 / sqrt({F(b)})', f'1.0 / sqrt({P(b)})'),
        }
        if xo5 in pairs:
            e0, e1 = pairs[xo5]
            if xo5 in (10, 11, 23):
                o(f'fa = {e0}; fb = {e1}; c->f[{d}] = fa; c->ps1[{d}] = fb;')
            else:
                o(f'fa = {S(e0)}; fb = {S(e1)}; c->f[{d}] = fa; c->ps1[{d}] = fb;')
            if Rc: o('ppc_rc1(c);')
            return
        xo = (w >> 1) & 0x3FF
        mv = {40: (f'-{F(b)}', f'-{P(b)}'), 72: (F(b), P(b)),
              136: (f'-fabs({F(b)})', f'-fabs({P(b)})'), 264: (f'fabs({F(b)})', f'fabs({P(b)})'),
              528: (F(a), F(b)), 560: (F(a), P(b)), 592: (P(a), F(b)), 624: (P(a), P(b))}
        if xo in mv:
            e0, e1 = mv[xo]
            o(f'fa = {e0}; fb = {e1}; c->f[{d}] = fa; c->ps1[{d}] = fb;')
            return
        if xo in (0, 32): o(f'ppc_fcmp(c, {d >> 2}, {F(a)}, {F(b)});'); return
        if xo in (64, 96): o(f'ppc_fcmp(c, {d >> 2}, {P(a)}, {P(b)});'); return
        if xo == 1014:
            o(f'ea = ({x_ea()}) & ~31U; ppc_dcbz(c, base, ea);'); return
        raise Unsupported()
