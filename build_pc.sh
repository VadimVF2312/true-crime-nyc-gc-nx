#!/bin/sh
# Отладочная сборка для ПК (clang из devkitPro msys2 или любой gcc/clang).
# Запуск из MSYS2/Git Bash в корне проекта:  sh build_pc.sh && build/pc/tc_pc.exe ../tcnyc_extract
set -e
CC=${CC:-clang}
OPT=${OPT:--O1}
CFLAGS="$OPT -g -w -fwrapv -fno-strict-aliasing -Iruntime/include -Igenerated -Ithird_party/gl"
mkdir -p build/pc
objs=""
for f in generated/*.c runtime/src/*.c platform/common/*.c platform/pc/*.c; do
	o=build/pc/$(echo "$f" | tr '/' '_' | sed 's/\.c$/.o/')
	objs="$objs $o"
	if [ ! -f "$o" ] || [ "$f" -nt "$o" ] || [ runtime/include/ppc.h -nt "$o" ] || [ "$f" = runtime/src/gx_raster.c -a \( runtime/src/gx_kernel.h -nt "$o" -o runtime/src/gx_gl.h -nt "$o" \) ] || [ runtime/include/runtime.h -nt "$o" -a "${f#generated/}" = "$f" ]; then
		echo "CC $f"
		# рантайм (программный рендер) — с -O2, сгенерированный код — с $OPT
		case "$f" in generated/*) X="" ;; *) X="${RTOPT:--O2}" ;; esac
		$CC $CFLAGS $X -c "$f" -o "$o" &
		# ограничиваем параллелизм
		while [ "$(jobs -r | wc -l)" -ge "${JOBS:-8}" ]; do sleep 0.2; done
	fi
done
wait
LIBS="-lm"
# окно Win32 (если есть заголовки w32api)
if echo "#include <windows.h>" | $CC -x c -E - >/dev/null 2>&1; then LIBS="$LIBS -luser32 -lgdi32 -lopengl32 -lwinmm"; fi
$CC $objs $LIBS -o build/pc/tc_pc.exe
echo "OK: build/pc/tc_pc.exe"
