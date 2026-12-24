"""Таблицы исключений C++ Metrowerks CodeWarrior (секции extab / extabindex).

extabindex: записи по 12 байт {адрес функции, размер | 0x80000000 (extab внутри записи), ссылка}.
extab: u16 флаги, затем диапазоны PC -> смещение первого действия:
    флаг 0x08:  {u32 начало, u16 длина в словах, u16 действие}, конец — начало == 0 (с +4);
    иначе:      {u16 начало, u16 конец, u16 действие}, конец — начало == 0 (с +2).
Действие: u8 тип (бит 7 — последнее в цепочке). Размеры и поля взяты из раскрутчика игры
(NextAction 0x802243B4, ThrowHandler 0x80223640).
Управление внутрь функции передают три типа: 0x0C и 0x10 (catch), 0x0F (спецификация).
"""
SIZES = {2: 8, 3: 12, 4: 8, 5: 12, 6: 12, 7: 12, 8: 16, 9: 20, 10: 8, 11: 12, 12: 12, 13: 4, 16: 16}


def parse(read, index_lo, index_hi, known):
    """read(addr, n) -> bytes. known — начала функций. Возвращает (функции {адрес: размер}, цели {адрес функции: set(адресов)})."""
    u16 = lambda a: int.from_bytes(read(a, 2), 'big')
    u32 = lambda a: int.from_bytes(read(a, 4), 'big')
    funcs, targets = {}, {}
    for e in range(index_lo, index_hi - 11, 12):
        fn, size, ref = u32(e), u32(e + 4), u32(e + 8)
        if fn not in known:               # хвост секции: служебные слова, не записи
            continue
        funcs[fn] = size & 0x7FFFFFFF
        tab = e + 8 if size & 0x80000000 else ref
        if size & 0x80000000:
            continue                      # 4 байта внутри записи: действий нет
        starts, wide = set(), u16(tab) & 8
        p = tab + (4 if wide else 2)
        while (u32(p) if wide else u16(p)):
            starts.add(u16(p + (6 if wide else 4)))
            p += 8 if wide else 6
        seen, todo = set(), [tab + s for s in starts if s]
        while todo:
            a = todo.pop()
            if a in seen:
                continue
            seen.add(a)
            t = read(a, 1)[0]
            kind = t & 0x7F
            if kind == 0x0C:
                targets.setdefault(fn, set()).add(fn + u16(a + 8))
            elif kind == 0x10:
                targets.setdefault(fn, set()).add(fn + u32(a + 8))
            elif kind == 0x0F:
                targets.setdefault(fn, set()).add(fn + u32(a + 4))
            if kind == 1:
                todo.append(tab + u16(a + 2))
            elif not t & 0x80 and kind not in (0, 14):
                if kind == 0x0F:
                    todo.append(a + 12 + 4 * u16(a + 2))
                elif kind in SIZES:
                    todo.append(a + SIZES[kind])
                else:
                    raise ValueError(f'extab: неизвестное действие {kind:#x} по адресу {a:#x} (функция {fn:#x})')
    return funcs, targets
