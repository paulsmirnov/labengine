/*
 * Замер производительности LabEngine. Открывает настоящее окно, измеряет время
 * типичных для студенческих программ задач и завершается сам (нажимать клавиши
 * не нужно).
 *
 * Картинка на экране намеренно спокойная: все выводимые кадры одной задачи
 * одинаковые (или меняются медленно), поэтому экран не мигает. На замеры это не
 * влияет: LabDrawFlush() всегда выводит весь буфер кадра, независимо от его
 * содержимого.
 *
 *   make bench
 */

#include <stdio.h>
#include "../source/labengine.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
static double NowMs(void)
{
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}
#else
#include <time.h>
static double NowMs(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1000000.0;
}
#endif

/* Детерминированный генератор, чтобы любая сборка рисовала одно и то же. */
static unsigned long s_seed = 12345UL;
static int Rand(int lo, int hi) /* [lo, hi] включительно */
{
  s_seed = (s_seed * 1103515245UL + 12345UL) & 0x7FFFFFFFUL;
  return lo + (int)((s_seed >> 8) % (unsigned long)(hi - lo + 1));
}

static void Report(const char* name, double ms, int count, const char* unit)
{
  printf("%-44s %9.2f ms total  %10.3f us/%s\n", name, ms, ms * 1000.0 / count, unit);
}

int main(void)
{
  int w, h, x, y, i, frame;
  double t0, t;
  int frames;

  if (!LabInit())
    return 1;
  w = LabGetWidth();
  h = LabGetHeight();
  LabDelay(300); /* дать окну появиться */

  /* (a) заливка по точкам через LabSetColorRGB + LabDrawPoint, затем вывод */
  frames = 20;
  t0 = NowMs();
  for (frame = 0; frame < frames; frame++)
  {
    for (y = 0; y < h; y++)
      for (x = 0; x < w; x++)
      {
        LabSetColorRGB(x / 4, y / 3, 96); /* в каждом кадре один и тот же спокойный градиент */
        LabDrawPoint(x, y);
      }
    LabDrawFlush();
  }
  t = NowMs() - t0;
  Report("(a) per-pixel fill + flush", t, frames, "frame");

  /* (a2) то же без вывода: только рисование точек */
  t0 = NowMs();
  for (frame = 0; frame < frames; frame++)
    for (y = 0; y < h; y++)
      for (x = 0; x < w; x++)
      {
        LabSetColorRGB(x / 4, y / 3, 96 + (frame & 1)); /* на экран не выводится */
        LabDrawPoint(x, y);
      }
  t = NowMs() - t0;
  Report("(a2) per-pixel fill, no flush", t, frames, "frame");
  LabDrawFlush();

  /* (b)..(f) рисуют только в буфер кадра: на экран ничего не выводится, там
   * остаётся градиент из (a) */

  /* (b) случайные линии, многие частично или целиком за окном */
  LabClear();
  t0 = NowMs();
  for (i = 0; i < 200000; i++)
  {
    LabSetColor((labcolor_t)(i % LABCOLOR_COUNT));
    LabDrawLine(Rand(-w, 2 * w), Rand(-h, 2 * h), Rand(-w, 2 * w), Rand(-h, 2 * h));
  }
  t = NowMs() - t0;
  Report("(b) 200k lines in [-w,2w]x[-h,2h]", t, 200000, "line");
  
  /* (b2) короткие линии внутри окна */
  LabClear();
  t0 = NowMs();
  for (i = 0; i < 1000000; i++)
  {
    x = Rand(0, w - 1);
    y = Rand(0, h - 1);
    LabDrawLine(x, y, x + Rand(-20, 20), y + Rand(-20, 20));
  }
  t = NowMs() - t0;
  Report("(b2) 1M short lines (len<=20)", t, 1000000, "line");
  
  /* (b3) линии далеко за окном (огромные координаты) */
  LabClear();
  t0 = NowMs();
  for (i = 0; i < 200; i++)
    LabDrawLine(Rand(-100000, 100000), Rand(-100000, 100000), Rand(-100000, 100000), Rand(-100000, 100000));
  t = NowMs() - t0;
  Report("(b3) 200 lines in [-1e5,1e5]^2", t, 200, "line");
  
  /* (c) окружности и эллипсы, часть пересекает край окна */
  LabClear();
  t0 = NowMs();
  for (i = 0; i < 50000; i++)
  {
    LabSetColor((labcolor_t)(i % LABCOLOR_COUNT));
    if (i & 1)
      LabDrawCircle(Rand(-50, w + 50), Rand(-50, h + 50), Rand(0, 200));
    else
      LabDrawEllipse(Rand(-50, w + 50), Rand(-50, h + 50), Rand(0, 200), Rand(0, 200));
  }
  t = NowMs() - t0;
  Report("(c) 50k circles/ellipses r<=200", t, 50000, "shape");
  
  /* (c2) маленькие окружности целиком внутри окна */
  LabClear();
  t0 = NowMs();
  for (i = 0; i < 200000; i++)
    LabDrawCircle(Rand(30, w - 30), Rand(30, h - 30), Rand(1, 25));
  t = NowMs() - t0;
  Report("(c2) 200k small circles inside", t, 200000, "shape");
  
  /* (e) прямоугольники */
  LabClear();
  t0 = NowMs();
  for (i = 0; i < 200000; i++)
  {
    LabSetColor((labcolor_t)(i % LABCOLOR_COUNT));
    LabDrawRectangle(Rand(-50, w + 50), Rand(-50, h + 50), Rand(-50, w + 50), Rand(-50, h + 50));
  }
  t = NowMs() - t0;
  Report("(e) 200k rectangles", t, 200000, "rect");
  
  /* (f) только очистка */
  t0 = NowMs();
  for (i = 0; i < 1000; i++)
    LabClearWith((labcolor_t)(1 + i % (LABCOLOR_COUNT - 1)));
  t = NowMs() - t0;
  Report("(f) 1000 x LabClearWith(non-black)", t, 1000, "clear");

  /* (g) очистка и вывод всего экрана; один постоянный цвет, без мигания */
  frames = 200;
  t0 = NowMs();
  for (i = 0; i < frames; i++)
  {
    LabClearWith(LABCOLOR_DARK_GREY);
    LabDrawFlush();
  }
  t = NowMs() - t0;
  Report("(g) clear + flush", t, frames, "frame");

  /* (d) цикл анимации: очистка, несколько линий, вывод, опрос клавиатуры */
  frames = 0;
  t0 = NowMs();
  while (NowMs() - t0 < 2000.0 && !LabInputKeyReady())
  {
    int cx = w / 2 - 100 + (int)((NowMs() - t0) / 10.0); /* 100 точек/с, плавно */
    LabClear();
    LabSetColor(LABCOLOR_GREEN);
    LabDrawLine(cx - 100, h / 2 - 100, cx + 100, h / 2 - 100);
    LabDrawLine(cx + 100, h / 2 - 100, cx + 100, h / 2 + 100);
    LabDrawLine(cx + 100, h / 2 + 100, cx - 100, h / 2 + 100);
    LabDrawLine(cx - 100, h / 2 + 100, cx - 100, h / 2 - 100);
    LabDrawFlush();
    frames++;
  }
  t = NowMs() - t0;
  printf("%-44s %9.1f fps (%d frames)\n", "(d) clear+4 lines+flush+KeyReady loop", frames * 1000.0 / t, frames);

  /* (d2) маленький спрайт движется по неподвижному фону: меняется крошечная часть */
  LabClear();
  frames = 0;
  t0 = NowMs();
  while (NowMs() - t0 < 2000.0 && !LabInputKeyReady())
  {
    int cx = 50 + (int)((NowMs() - t0) / 10.0); /* 100 точек/с, плавно */
    LabSetColor(LABCOLOR_BLACK);
    LabDrawRectangle(cx - 11, h / 2 - 10, cx + 9, h / 2 + 10);
    LabSetColor(LABCOLOR_YELLOW);
    LabDrawRectangle(cx - 10, h / 2 - 10, cx + 10, h / 2 + 10);
    LabDrawFlush();
    frames++;
  }
  t = NowMs() - t0;
  printf("%-44s %9.1f fps (%d frames)\n", "(d2) small moving sprite+flush+KeyReady", frames * 1000.0 / t, frames);

  /* (h) стоимость одного опроса LabInputKeyReady */
  t0 = NowMs();
  for (i = 0; i < 100000; i++)
    LabInputKeyReady();
  t = NowMs() - t0;
  Report("(h) 100k x LabInputKeyReady()", t, 100000, "call");

  LabTerm();
  return 0;
}
