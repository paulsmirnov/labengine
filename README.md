# LabEngine

Простая графическая библиотека на C для лабораторных работ. Окно, линии,
окружности, цвета и клавиатура — без знакомства с WinAPI, Cocoa и устройством
оконных приложений. Студент пишет обычную консольную программу с `main()`, а
библиотека берёт на себя всё остальное.

Работает на **Windows** (Visual Studio, MinGW) и **macOS** (clang, Intel и
Apple Silicon). Одна и та же программа даёт на обеих системах одинаковую
картинку, вплоть до пикселя.

![Пример](doc/images/basics.png)

## Пример

```c
#include "labengine.h"

int main(void)
{
  if (LabInit())                       /* открыть окно 640x480 */
  {
    int width = LabGetWidth();
    int height = LabGetHeight();

    LabSetColor(LABCOLOR_RED);          /* красная рамка */
    LabDrawRectangle(0, 0, width, height);

    LabSetColor(LABCOLOR_GREEN);        /* зелёный крест */
    LabDrawLine(1, 1, width - 1, height - 1);
    LabDrawLine(1, height - 2, width - 1, 0);

    LabDrawFlush();                     /* показать картинку */
    LabInputKey();                      /* дождаться нажатия клавиши */
    LabTerm();                          /* закрыть окно */
  }
  return 0;
}
```

Начало координат — в левом верхнем углу, ось Y направлена вниз. Как в Windows
GDI, конечная точка линии и правый/нижний край прямоугольника не рисуются.

## Возможности

| Группа | Функции |
|---|---|
| Жизненный цикл | `LabInit`, `LabInitWith` (размер и масштаб окна), `LabTerm`, `LabDelay` |
| Окно | `LabGetWidth`, `LabGetHeight`, `LabClear`, `LabClearWith` |
| Цвет | `LabSetColor` (палитра из 16 цветов), `LabSetColorRGB`, `LabGetColor` |
| Рисование | `LabDrawPoint`, `LabDrawLine`, `LabDrawRectangle`, `LabDrawCircle`, `LabDrawEllipse`, `LabDrawFlush` |
| Клавиатура | `LabInputKey` (ждать клавишу), `LabInputKeyReady` (есть ли нажатие) |

Подробное описание каждой функции — в комментариях
[`source/labengine.h`](source/labengine.h) и в справке `doc/labengine.chm`.

`LabInputKey()` возвращает код символа для обычных клавиш (с учётом текущей
раскладки) и коды `LABKEY_ENTER`, `LABKEY_ESC`, `LABKEY_BACK`, `LABKEY_TAB`,
`LABKEY_LEFT/RIGHT/UP/DOWN`, `LABKEY_PAGE_UP/PAGE_DOWN` для специальных.

## Сборка

### Windows, Visual Studio

Откройте решение для своей версии студии (`labengine-vs15.sln` для VS 2015 и
новее, есть также проекты для 2008, 2010 и 2012) и соберите. Библиотека
подключается к программе автоматически через `#pragma comment`, достаточно
добавить `source` в пути заголовков, а папку с `.lib` — в пути библиотек.

### macOS

Нужны Command Line Tools (`xcode-select --install`).

```bash
make            # bin/liblabengine.a и тестовая программа bin/labtest
make run        # собрать и запустить тест
make DEBUG=1    # отладочная сборка с проверками (assert)
make bench      # замер производительности (окно закроется само)
```

Своя программа — с готовой библиотекой:

```bash
cc main.c -Isource -Lbin -llabengine -framework Cocoa -o main
```

или просто вместе с исходником, без отдельной сборки библиотеки:

```bash
cc main.c source/labengine.c -Isource -framework Cocoa -o main
```

### Windows, MinGW

```bash
make
```

или вручную: `gcc main.c source/labengine.c -Isource -lgdi32 -luser32 -o main.exe`.

## Как это устроено

Вся библиотека — один файл [`source/labengine.c`](source/labengine.c) из двух
частей:

- **Общее ядро.** Собственный буфер кадра в памяти, рисование всех фигур с
  отсечением по краю окна, очередь нажатий клавиш и весь публичный API.
  Код ядра не зависит от операционной системы и одинаков для Windows и macOS.
- **Тонкий платформенный слой.** Для Windows (Win32/GDI) и для macOS (Cocoa,
  написан на чистом C, поэтому файл собирается обычным компилятором C).
  Он только создаёт окно, показывает в нём буфер и передаёт в ядро нажатия
  клавиш.

Всё работает в потоке программы. События окна (перерисовка, клавиатура)
обрабатываются внутри `LabDrawFlush()`, `LabInputKey()`, `LabInputKeyReady()` и
`LabDelay()`.

## Важно знать

- **Анимация.** Рисование идёт в буфер в памяти, на экран картинка попадает
  при вызове `LabDrawFlush()`. В анимации вызывайте её после каждого кадра.
- **Долгие вычисления.** Если программа долго считает и не вызывает функции
  из списка выше, окно перестаёт реагировать (Windows может написать «Не
  отвечает»). Это нормально: окно оживёт при следующем вызове.
- **Потоки.** Вызывайте библиотеку из того же потока, что и `LabInit()`. На
  macOS это обязательно главный поток программы, иначе `LabInit()` вернёт
  `LAB_FALSE`.
- **Закрытие окна.** Кнопки закрытия нет: окно закрывается вызовом `LabTerm()`.
  Зависшую программу можно остановить через Ctrl+C в консоли.
- **Ограничения.** Размер буфера — до 16384 точек по стороне, окна с учётом
  масштаба — до 32767. Фигуры с координатами далеко за пределами окна
  корректно отсекаются, эллипсы с полуосью больше ~1 млн точек не рисуются.

## Структура репозитория

```
source/labengine.h   публичный API с документацией
source/labengine.c   реализация: общее ядро + слои Win32 и Cocoa
test/labtest.c       демонстрация: фигуры, палитра, true color, анимация, клавиши
test/labbench.c      замер производительности
Makefile             сборка для macOS и MinGW
labengine-vs*.sln    решения Visual Studio 2008–2015
doc/                 скомпилированная справка (CHM) и картинки
Doxyfile             генерация документации из заголовка (doxygen)
```

## Автор

Исходная библиотека — [Pavel Smirnov](https://github.com/paulsmirnov).
