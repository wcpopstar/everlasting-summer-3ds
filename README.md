# Бесконечное лето — фанатский порт для Nintendo 3DS

Свой движок на C (libctru + citro2d/citro3d) для «Бесконечного лета» (Ren'Py 7.4.11):
работает на **Old 3DS**, поддерживает **стерео-3D** (фон за экраном, персонажи ближе, текст на плоскости экрана).

Есть сохранения, история реплик, авточтение, перемотка прочитанного, настройки, галерея (CG, фоны, музыка),
карточная мини-игра, ролики.

> ⚠️ В репозитории и релизах **нет файлов игры**. Графика, музыка, видео, сценарий и шрифты принадлежат
> их правообладателям (Soviet Games и др.). Установщик делает данные для 3DS из **твоей собственной копии**
> игры, а она бесплатна в [Steam](https://store.steampowered.com/app/331470/).
> Проект не связан с Soviet Games.

## Установка (для игроков)

1. Установи «Бесконечное лето» из Steam.
2. Скачай установщик для своей системы со страницы [Releases](../../releases/latest).
3. Вставь SD-карту от 3DS, запусти установщик и нажми **«Установить»**. Он сам найдёт игру и карту,
   сконвертирует всё за несколько минут и скопирует на карту. Сохранения на карте не трогаются.
4. На 3DS: Homebrew Launcher → «Бесконечное лето».

Нужна 3DS с Homebrew Launcher ([гайд](https://3ds.hacks.guide/ru_RU/)). Для звука один раз запусти DSP1.
Предупреждения Windows и macOS о неподписанной программе и управление описаны в
[tools/README-installer.txt](tools/README-installer.txt).

Linux: `pip install pillow numpy etcpak freetype-py imageio-ffmpeg`, скачай `es3ds.3dsx` из релиза
и положи его в `tools/`, затем запусти `python3 tools/installer.py`
(или `--nogui --game <папка игры> --sd <карта>`).

## Как это устроено

- `tools/` — конвертер на Python: распаковывает `.rpa`, безопасно читает AST из `.rpyc` (код игры не исполняется),
  компилирует сценарий в байткод (`compile.py`), делает 3DS-текстуры (`t3x.py`, совместим с tex3ds),
  шрифты (`bcfnt.py`, побайтно совпадает с mkbcfnt), звук и видео (`assets.py`, `video.py`), GUI и галерею
  (`gui.py`, `gallery.py`). Весь конвейер собран в `es3ds_build.py`, оконный установщик — `installer.py`.
- `engine/` — движок для 3DS, исполняет этот байткод. Шрифты и графику интерфейса берёт с SD-карты,
  поэтому `es3ds.3dsx` не содержит ничего из игры.
- `.github/workflows/build.yml` — собирает движок (devkitARM) и установщики для Windows и macOS (PyInstaller);
  если запушить тег `v*`, публикует релиз.

## Сборка для разработки

Нужно: [devkitPro](https://devkitpro.org/wiki/Getting_Started) (3ds-dev, 3ds-libvorbisidec),
Python 3 + `pip install pillow numpy etcpak freetype-py imageio-ffmpeg`.

1. Положи файлы игры из Steam (папка `game/` и остальные) в корень репозитория.
2. `./build.sh` → получится `dist/SD`. С ключом `--install-sd` (macOS) всё сразу копируется на карту.

## Сторонние компоненты в установщике

ffmpeg (LGPL/GPL, из [imageio-ffmpeg](https://github.com/imageio/imageio-ffmpeg), исходники на [ffmpeg.org](https://ffmpeg.org)),
FreeType (FTL), Pillow, NumPy, etcpak.
