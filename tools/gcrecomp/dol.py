"""Загрузчик исполняемых файлов GameCube (.dol)."""
import struct
from dataclasses import dataclass


@dataclass
class Section:
    kind: str      # 'text' | 'data'
    index: int
    addr: int
    size: int
    data: bytes

    @property
    def end(self):
        return self.addr + self.size

    def contains(self, a):
        return self.addr <= a < self.end


class Dol:
    def __init__(self, path):
        d = open(path, 'rb').read()
        off = struct.unpack('>18I', d[0:72])
        addr = struct.unpack('>18I', d[72:144])
        size = struct.unpack('>18I', d[144:216])
        self.bss_addr, self.bss_size, self.entry = struct.unpack('>3I', d[216:228])
        self.sections = []
        for i in range(18):
            if size[i]:
                self.sections.append(Section('text' if i < 7 else 'data', i if i < 7 else i - 7,
                                             addr[i], size[i], d[off[i]:off[i] + size[i]]))
        self.text = [s for s in self.sections if s.kind == 'text']
        self.datas = [s for s in self.sections if s.kind == 'data']

    def relocate(self, src, dst, size):
        """Кусок секции данных [src, src+size) — код, который игра копирует и исполняет по адресу dst."""
        s = self.section_at(src)
        o = src - s.addr
        self.sections.remove(s)
        parts = [('data', s.addr, s.data[:o]), ('text', dst, s.data[o:o + size]), ('data', src + size, s.data[o + size:])]
        for kind, a, d in parts:
            if d:
                self.sections.append(Section(kind, s.index, a, len(d), d))
        self.text = [x for x in self.sections if x.kind == 'text']
        self.datas = [x for x in self.sections if x.kind == 'data']

    def section_at(self, a):
        for s in self.sections:
            if s.contains(a):
                return s
        return None

    def is_text(self, a):
        return any(s.contains(a) for s in self.text)

    def read32(self, a):
        s = self.section_at(a)
        if s is None:
            return None
        o = a - s.addr
        return struct.unpack_from('>I', s.data, o)[0]

    def words(self, sec):
        n = sec.size // 4
        return struct.unpack('>%dI' % n, sec.data[:n * 4])

    @property
    def text_lo(self):
        return min(s.addr for s in self.text)

    @property
    def text_hi(self):
        return max(s.end for s in self.text)
