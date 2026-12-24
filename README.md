# True Crime: New York City (GameCube) — порт для Nintendo Switch

Статическая рекомпиляция: код игры для GameCube (PowerPC) переведён в C и собран как обычная программа для Switch.
Файлов игры и готового NRO здесь нет: NRO собирается из своего распакованного образа PAL-версии **G2CP52** ([как собрать](#сборка)).

*Static recompilation of the GameCube version (PAL, G2CP52) for Nintendo Switch homebrew. No game files and no
ready-made NRO are included: build it from your own disc, steps in English are on the [releases](../../releases) page. Docs are in Russian.*

Состояние: предварительная версия. Первая миссия играется, в тяжёлых сценах 10–20 кадров/с, город не проверен.
Неофициальный проект, не связан с Activision и Nintendo.

## Запуск на Switch

1. Положить на карту памяти:

   | Откуда | Куда |
   |---|---|
   | собранный `TrueCrimeNYC-GC.nro` ([как собрать](#сборка)) | `sdmc:/switch/tcnyc-gc/TrueCrimeNYC-GC.nro` |
   | папка `sys` из распакованного образа | `sdmc:/switch/tcnyc-gc/disc/sys` |
   | папка `files` из распакованного образа | `sdmc:/switch/tcnyc-gc/disc/files` |

2. Открыть hbmenu **с удержанием R при запуске любой игры**, а не через альбом: в режиме апплета мало памяти.
3. Запустить «True Crime NYC (GC recomp)».

Рядом с игрой появятся `settings.ini`, `memcard_a.raw` (карта памяти с сохранениями) и `log.txt`.
Если игра вылетела, причина будет в последних строках `log.txt`.

## Управление

| Switch | GameCube |
|---|---|
| A, B, X, Y | A, B, X, Y |
| левый и правый стик | стик и C-стик |
| ZL, ZR | L, R (прицел, огонь) |
| R | Z |
| + | Start |
| **+ и − вместе** | выход |

## Настройки (`settings.ini`)

`resolution` — разрешение рендера: `1.5x` от GameCube по умолчанию (768x720), на экран всегда выводится 1280x720;
чётче — `2x` (1024x960), если медленно — `1x` (512x480) или `640x360`. `widescreen` — 16:9,
`renderer` — `opengl` или `software` (процессором, только для сверки), `sound`.

## Сборка

Нужны распакованный образ своего диска, Python 3.12 и devkitPro с пакетами:
`pacman -S --needed switch-dev switch-mesa switch-glad`. Команды выполнять в оболочке MSYS2 из devkitPro;
на Windows для шага 1 нужен обычный Python с python.org.

```sh
# 1. перевести код игры в C (1–3 минуты)
cd tools
python -m gcrecomp --dol ПУТЬ/sys/main.dol --out ../generated --config ../config/recomp.json
cd ..
# 2. Switch, 10 минут и больше (своя иконка: положить platform/switch/icon.jpg, JPEG 256x256)
export DEVKITPRO=/opt/devkitpro
make -C platform/switch -j6
# 3. отладочная версия для ПК
sh build_pc.sh && build/pc/tc_pc.exe ПУТЬ
```

Результат шага 2 — `platform/switch/TrueCrimeNYC-GC.nro`. Папку `generated/` и собранный NRO не выкладывайте: в них код игры.

Устройство порта и отладка — в [docs/HANDOFF.md](docs/HANDOFF.md), что осталось — в [docs/ROADMAP.md](docs/ROADMAP.md).
