"""CLI: python -m gcrecomp --dol disc/sys/main.dol --out generated [--config config/recomp.json]"""
import argparse
import json
import os
import sys
import time
from collections import Counter

from .dol import Dol
from .analyze import Analysis, branch_info
from .emit import FunctionEmitter
from . import extab

FUNCS_PER_FILE = 250


def main():
    ap = argparse.ArgumentParser(prog='gcrecomp')
    ap.add_argument('--dol', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('--config', default=None, help='JSON: {"hle": {"0x8000ABCD": "OSReport"}, "symbols": {...}}')
    ap.add_argument('--analyze-only', action='store_true')
    args = ap.parse_args()

    t0 = time.time()
    dol = Dol(args.dol)
    print(f'DOL: entry={dol.entry:#x}, секций кода {len(dol.text)}, данных {len(dol.datas)}')
    cfg = {}
    if args.config and os.path.exists(args.config):
        cfg = json.load(open(args.config, encoding='utf-8'))
    for m in cfg.get('relocate', []):
        dol.relocate(int(m['src'], 16), int(m['dst'], 16), int(m['size'], 16))
    hle = {int(k, 16): v for k, v in cfg.get('hle', {}).items()}
    symbols = {int(k, 16): v for k, v in cfg.get('symbols', {}).items()}
    FunctionEmitter.probes = {int(a, 16) for a in cfg.get('probes', [])}
    if cfg.get('save_context'):
        FunctionEmitter.save_context = int(cfg['save_context'], 16)

    print('Анализ...')
    ana = Analysis(dol).run()
    if cfg.get('extabindex'):
        lo, hi = (int(x, 16) for x in cfg['extabindex'])

        def read(a, n):
            s = dol.section_at(a)
            return s.data[a - s.addr:a - s.addr + n]
        ends = dict(ana.functions)
        _, catches = extab.parse(read, lo, hi, ends)
        for fn, ts in catches.items():
            for t in ts:
                assert fn < t < ends[fn] and not t & 3, f'extab: цель {t:#x} вне функции {fn:#x}'
        FunctionEmitter.catches = catches
        print(f'Исключения C++: функций с catch {len(catches)}, блоков {sum(map(len, catches.values()))}')
    # Переход в середину чужой функции (общие хвосты, ручной ассемблер) или ручная точка входа из config:
    # для такой цели выпускается ещё одна функция, перекрывающая хвост исходной.
    import bisect
    starts = [f[0] for f in ana.functions]
    known, extra = set(starts), []
    base_funcs = list(ana.functions)

    def add_entry(t):
        k = bisect.bisect_right(starts, t) - 1
        if t in known or k < 0 or t >= base_funcs[k][1]:
            return
        known.add(t)
        extra.append((t, base_funcs[k][1]))
    for a in cfg.get('extra_functions', []):
        add_entry(int(a, 16))
    queue = base_funcs + extra
    done = 0
    while done < len(queue):
        s, e = queue[done]
        done += 1
        n0 = len(extra)
        for pc in range(s, e, 4):
            bi = branch_info(ana.w(pc), pc)
            if bi and bi[1] is not None and not s <= bi[1] < e and ana.is_text(bi[1]):
                add_entry(bi[1])
        queue += extra[n0:]
    ana.functions = sorted(base_funcs + extra)
    if extra:
        print(f'Дополнительных точек входа: {len(extra)}: ' + ' '.join(f'{a:08X}' for a, _ in extra[:12]))

    os.makedirs(args.out, exist_ok=True)
    fn_json = {
        'entry': dol.entry,
        'functions': [[s, e] for s, e in ana.functions],
        'jump_tables': {str(k): [v[2], v[1]] for k, v in ana.jump_tables.items()},
    }
    json.dump(fn_json, open(os.path.join(args.out, 'functions.json'), 'w'))
    if args.analyze_only:
        return

    func_set = {s for s, _ in ana.functions}
    unimpl = Counter()
    files = []
    chunk, idx, total_unimpl = [], 0, 0

    def flush():
        nonlocal chunk, idx
        if not chunk:
            return
        path = os.path.join(args.out, f'recomp_{idx:03d}.c')
        with open(path, 'w', encoding='utf-8', newline='\n') as f:
            f.write('/* Сгенерировано gcrecomp — не редактировать вручную. */\n')
            f.write('#include "ppc.h"\n#include "runtime.h"\n#include "recomp_decls.h"\n\n')
            f.write('\n'.join(chunk))
            f.write('\n')
        files.append(path)
        chunk = []
        idx += 1

    count = 0
    emitted = {}
    for s, e in ana.functions:
        fe = FunctionEmitter(ana, s, e, func_set, hle)
        emitted[s] = (fe, fe.emit())
    from .emit import cr_locals
    text = cr_locals({s: v[1] for s, v in emitted.items()})
    from .regs import reg_locals
    text = reg_locals(text)
    for s, e in ana.functions:
        fe, lines = emitted[s][0], text[s]
        if s in symbols:
            lines.insert(0, f'/* {symbols[s]} */')
        if fe.unimpl:
            unimpl[s] = fe.unimpl
            total_unimpl += fe.unimpl
        chunk.append('\n'.join(lines) + '\n')
        count += 1
        if count % FUNCS_PER_FILE == 0:
            flush()
    flush()

    with open(os.path.join(args.out, 'recomp_decls.h'), 'w', newline='\n') as f:
        f.write('#pragma once\n#include "ppc.h"\n')
        for s, _ in ana.functions:
            f.write(f'void f_{s:08X}(PPCContext* c, uint8_t* base);\n')
    with open(os.path.join(args.out, 'recomp_table.c'), 'w', newline='\n') as f:
        f.write('#include "ppc.h"\n#include "runtime.h"\n#include "recomp_decls.h"\n\n')
        f.write(f'const uint32_t g_recomp_entry = 0x{dol.entry:08X}U;\n')
        f.write(f'const uint32_t g_recomp_func_count = {len(ana.functions)}U;\n')
        f.write('const PPCFuncEntry g_recomp_funcs[] = {\n')
        for s, e in ana.functions:
            f.write(f'\t{{0x{s:08X}U, 0x{e - s:X}U, f_{s:08X}}},\n')
        f.write('};\n')
    # образ секций DOL для загрузки в память рантаймом
    with open(os.path.join(args.out, 'dol_layout.h'), 'w', newline='\n') as f:
        f.write('#pragma once\n/* Раскладка секций main.dol */\n')
        f.write(f'#define DOL_ENTRY 0x{dol.entry:08X}U\n#define DOL_BSS_ADDR 0x{dol.bss_addr:08X}U\n#define DOL_BSS_SIZE 0x{dol.bss_size:X}U\n')
        f.write(f'#define DOL_TEXT_LO 0x{dol.text_lo:08X}U\n#define DOL_TEXT_HI 0x{dol.text_hi:08X}U\n')

    print(f'Функций: {len(ana.functions)}, файлов: {len(files)}, '
          f'неподдержанных инструкций: {total_unimpl} в {len(unimpl)} функциях, {time.time() - t0:.1f} с')


if __name__ == '__main__':
    sys.exit(main())
