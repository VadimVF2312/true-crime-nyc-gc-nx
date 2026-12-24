"""Поиск границ функций и таблиц переходов в коде Gekko (вывод Metrowerks CodeWarrior).

Подход (по мотивам XenonAnalyse и gcrecomp/cfg_builder):
  1. «Сильные» точки входа: entry point, цели всех `bl`.
  2. «Слабые» точки входа: указатели в текст из секций данных (vtable, колбэки)
     и пары lis/addi в коде. Принимаются, только если предыдущая инструкция —
     безусловный терминатор (blr/b/bctr/rfi) или выравнивающий ноль.
  3. Таблицы switch (lis/addi/lwzx/mtctr/bctr) распознаются заранее и их
     элементы не считаются точками входа.
  4. Для каждой функции обходится CFG в пределах [start, next_start);
     если условная ветка уходит за следующую слабую точку — слабая точка
     удаляется (это был ложный указатель). Непокрытые промежутки с кодом
     становятся новыми функциями.
"""
import bisect

BLR = 0x4E800020
BCTR = 0x4E800420
RFI = 0x4C000064


def sext16(v):
    return v - 0x10000 if v & 0x8000 else v


def sext26(v):
    return v - 0x4000000 if v & 0x2000000 else v


def branch_info(w, pc):
    """Возвращает (kind, target, link) для инструкций перехода или None."""
    op = w >> 26
    if op == 18:
        li = sext26(w & 0x03FFFFFC)
        t = li if (w >> 1) & 1 else (pc + li) & 0xFFFFFFFF
        return ('b', t, w & 1)
    if op == 16:
        bd = sext16(w & 0xFFFC)
        t = bd & 0xFFFFFFFF if (w >> 1) & 1 else (pc + bd) & 0xFFFFFFFF
        bo = (w >> 21) & 31
        uncond = (bo & 0x14) == 0x14
        return ('b' if uncond else 'bc', t, w & 1)
    if op == 19:
        xo = (w >> 1) & 0x3FF
        bo = (w >> 21) & 31
        uncond = (bo & 0x14) == 0x14
        if xo == 16:
            return ('blr' if uncond else 'bclr', None, w & 1)
        if xo == 528:
            return ('bctr' if uncond else 'bcctr', None, w & 1)
        if xo == 50:
            return ('rfi', None, 0)
    return None


class Analysis:
    def __init__(self, dol, log=print):
        self.dol = dol
        self.log = log
        self.words = {}
        for s in dol.text:
            for i, w in enumerate(dol.words(s)):
                self.words[s.addr + i * 4] = w
        self.jump_tables = {}       # адрес bctr -> (reg, [targets], table_addr)
        self.table_words = set()    # адреса в данных, занятые таблицами переходов
        self.strong = set()
        self.weak = set()
        self.functions = []         # [(start, end)]

    # ------------------------------------------------------------------ utils
    def w(self, a):
        return self.words.get(a)

    def is_text(self, a):
        return a in self.words

    def prev_is_terminator(self, a):
        p = self.w(a - 4)
        if p is None:
            return True
        if p in (BLR, BCTR, RFI, 0):
            return True
        bi = branch_info(p, a - 4)
        return bi is not None and bi[0] == 'b' and not bi[2]

    # ------------------------------------------------------- jump tables
    def find_jump_tables(self):
        for a, w in self.words.items():
            if w != BCTR:
                continue
            jt = self._match_jump_table(a)
            if jt:
                self.jump_tables[a] = jt
        self.log(f'  таблиц переходов: {len(self.jump_tables)}')

    def _match_jump_table(self, a):
        # ищем назад: mtctr rC ; lwzx rC, rB, rI ; addi rB, rB, lo ; lis rB, hi ; cmplwi rX, N
        window = [(a - 4 * k, self.w(a - 4 * k)) for k in range(1, 20)]
        window = [(pc, w) for pc, w in window if w is not None]
        mt_reg = None
        lwzx = None
        for pc, w in window:
            op, xo = w >> 26, (w >> 1) & 0x3FF
            if mt_reg is None:
                if op == 31 and xo == 467 and (((w >> 16) & 31) | (((w >> 11) & 31) << 5)) == 9:
                    mt_reg = (w >> 21) & 31
                    continue
                bi = branch_info(w, pc)
                if bi:
                    return None
                continue
            if lwzx is None:
                if op == 31 and xo == 23 and (w >> 21) & 31 == mt_reg:
                    lwzx = ((w >> 16) & 31, (w >> 11) & 31, pc)
                continue
            break
        if lwzx is None:
            return None
        rb, ri, lpc = lwzx
        lo = hi = None
        hreg = rb          # регистр, в который грузится старшая половина (addi rB, rX, lo; lis rX, hi)
        count = None
        idx_regs = {ri}
        for pc, w in window:
            if pc >= lpc:
                continue
            op = w >> 26
            rd, ra = (w >> 21) & 31, (w >> 16) & 31
            if op == 14 and rd == rb and ra != 0 and lo is None:
                lo = sext16(w & 0xFFFF)
                hreg = ra
            elif op == 15 and rd == hreg and ra == 0 and hi is None and lo is not None:
                hi = w & 0xFFFF
            elif op == 21 and (w >> 16) & 31 in idx_regs:      # rlwinm (slwi) idx
                idx_regs.add((w >> 21) & 31)
            elif op == 10 and count is None and ra in idx_regs:  # cmplwi
                count = (w & 0xFFFF) + 1
            elif op == 21 and ra in idx_regs:
                idx_regs.add((w >> 21) & 31)
            bi = branch_info(w, pc)
            if bi and bi[0] in ('b', 'blr', 'bctr') and count is not None:
                break
        if hi is None or lo is None:
            # база таблицы может грузиться задолго до bctr (во входном блоке функции)
            for k in range(1, 200):
                pc = lpc - 4 * k
                w = self.w(pc)
                if w is None:
                    break
                op, rd, ra = w >> 26, (w >> 21) & 31, (w >> 16) & 31
                if lo is None and op == 14 and rd == rb and ra != 0:
                    lo = sext16(w & 0xFFFF)
                    hreg = ra
                elif lo is not None and op == 15 and rd == hreg and ra == 0:
                    hi = w & 0xFFFF
                    break
                elif lo is None and rd == rb and op in (14, 15, 32, 31, 24, 21):
                    break  # rB переопределён чем-то другим
        if hi is None or lo is None:
            return None
        table = ((hi << 16) + lo) & 0xFFFFFFFF
        targets = []
        n = count if count is not None else 512
        for i in range(n):
            v = self.dol.read32(table + 4 * i)
            if v is None or not self.is_text(v):
                break
            targets.append(v)
        if not targets:
            return None
        for i in range(len(targets)):
            self.table_words.add(table + 4 * i)
        return (mt_reg, targets, table, count is not None)

    # ------------------------------------------------------------ seeds
    def collect_seeds(self):
        d = self.dol
        self.strong.add(d.entry)
        lis = {}
        for a in sorted(self.words):
            w = self.words[a]
            bi = branch_info(w, a)
            if bi and bi[0] == 'b' and bi[2] and self.is_text(bi[1]):
                self.strong.add(bi[1])
            op = w >> 26
            rd, ra = (w >> 21) & 31, (w >> 16) & 31
            if op == 15 and ra == 0:
                lis[rd] = (w & 0xFFFF) << 16
            elif op in (14, 24) and ra in lis:
                v = (lis[ra] + (sext16(w & 0xFFFF) if op == 14 else (w & 0xFFFF))) & 0xFFFFFFFF
                if self.is_text(v) and v & 3 == 0:
                    self.weak.add(v)
            if bi and bi[0] in ('blr', 'bctr', 'rfi', 'b'):
                lis.clear()
        for s in d.datas:
            for i, v in enumerate(d.words(s)):
                if s.addr + 4 * i in self.table_words:
                    continue
                if v & 3 == 0 and self.is_text(v):
                    self.weak.add(v)
        self.weak = {a for a in self.weak if a not in self.strong and self.prev_is_terminator(a)}
        self.log(f'  точек входа: сильных {len(self.strong)}, слабых {len(self.weak)}')

    # --------------------------------------------------------- extents
    def _walk(self, start, bound, seeds=frozenset()):
        """Обход CFG. Возвращает (end, crossed, back) где crossed — адреса за bound,
        достигнутые внутренними переходами, back — переходы назад за start
        в адрес, не являющийся началом функции.
        Безусловный `b` в не-начало функции считается внутренним (CodeWarrior
        ставит проверку условия цикла в конец и прыгает туда со входа)."""
        self._back = set()
        seen = set()
        work = [start]
        crossed = set()
        hi = start
        while work:
            pc = work.pop()
            while True:
                if pc in seen:
                    break
                w = self.w(pc)
                if w is None:
                    break
                if pc >= bound:
                    crossed.add(pc)
                    break
                seen.add(pc)
                hi = max(hi, pc)
                bi = branch_info(w, pc)
                if bi is None:
                    pc += 4
                    continue
                kind, t, link = bi
                if kind == 'b':
                    if link:
                        pc += 4
                        continue
                    if start <= t < bound:
                        work.append(t)
                    elif t not in seeds and self.is_text(t):
                        if t >= bound:
                            crossed.add(t)
                        else:
                            self._back.add(t)
                    break  # хвостовой вызов или безусловный переход
                if kind == 'bc':
                    if not link and self.is_text(t):
                        if start <= t < bound:
                            work.append(t)
                        elif t >= bound:
                            crossed.add(t)
                        elif t not in seeds:
                            self._back.add(t)
                    pc += 4
                    continue
                if kind == 'bctr':
                    jt = self.jump_tables.get(pc)
                    if jt and not link:
                        for t in jt[1]:
                            if t >= bound:
                                crossed.add(t)
                            elif t >= start:
                                work.append(t)
                        break
                    if link:
                        pc += 4
                        continue
                    break
                if kind in ('blr', 'rfi'):
                    if link:
                        pc += 4
                        continue
                    break
                pc += 4  # bclr/bcctr — условные, продолжаем
        return hi + 4, crossed

    def compute_functions(self):
        seeds = set(self.strong) | set(self.weak)
        for _ in range(8):
            starts = sorted(seeds)
            removed = set()
            funcs = []
            for i, s in enumerate(starts):
                bound = self._section_end(s)
                if i + 1 < len(starts):
                    bound = min(bound, starts[i + 1])
                end, crossed = self._walk(s, bound, seeds)
                for c in crossed:
                    # переход внутрь следующей «функции» -> промежуточные слабые точки ложные
                    j = bisect.bisect_right(starts, c) - 1
                    for k in range(i + 1, j + 1):
                        if starts[k] in self.weak:
                            removed.add(starts[k])
                if self._back and s in self.weak:
                    removed.add(s)   # прыжок назад в чужое тело: эта точка — не начало функции
                funcs.append((s, end, bound))
            # промежутки: код без точки входа
            added = set()
            for s, end, bound in funcs:
                a = end
                while a < bound and self.w(a) == 0:
                    a += 4
                if a < bound:
                    added.add(a)
            seeds = (seeds - removed) | added
            self.weak -= removed
            self.weak |= added
            if not removed and not added:
                break
        starts = sorted(seeds)
        self.functions = []
        for i, s in enumerate(starts):
            bound = self._section_end(s)
            if i + 1 < len(starts):
                bound = min(bound, starts[i + 1])
            end, _ = self._walk(s, bound, seeds)
            if self._back:
                self.log(f'  предупреждение: {s:08X} прыгает назад в {sorted(self._back)[0]:08X} (не начало функции)')
            # функция занимает всё до следующей точки (кроме хвостовых нулей)
            e = bound
            while e > end and self.w(e - 4) == 0:
                e -= 4
            self.functions.append((s, max(e, end)))
        self.log(f'  функций: {len(self.functions)}')

    def _section_end(self, a):
        for s in self.dol.text:
            if s.contains(a):
                return s.end
        return a + 4

    def run(self):
        self.find_jump_tables()
        self.collect_seeds()
        self.compute_functions()
        return self
