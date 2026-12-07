#include <stdio.h>
#include <math.h>
#include "../source/labengine.h"

/* Каждая демонстрация возвращает LAB_FALSE, если пользователь нажал Escape. */

static labbool_t WaitNext(void)
{
  return LabInputKey() != LABKEY_ESC ? LAB_TRUE : LAB_FALSE;
}

static labbool_t RunTV(void)
{
  int width = LabGetWidth() / LABCOLOR_COUNT;
  int height = LabGetHeight();
  int color, i, x;

  LabClear();
  for (color = 0; color < LABCOLOR_COUNT; color++)
  {
    LabSetColor((labcolor_t)color);
    for (i = 0; i < width; i++)
    {
      x = color * width + i;
      LabDrawLine(x, 0, x, height);
    }
  }
  LabDrawFlush();
  return WaitNext();
}

static void DrawSquare(double angle, int radius, labcolor_t color)
{
  int x = LabGetWidth() / 2;
  int y = LabGetHeight() / 2;
  int co = (int)(cos(angle) * radius);
  int si = (int)(sin(angle) * radius);

  LabSetColor(color);
  LabDrawLine(x + co, y + si, x - si, y + co);
  LabDrawLine(x - si, y + co, x - co, y - si);
  LabDrawLine(x - co, y - si, x + si, y - co);
  LabDrawLine(x + si, y - co, x + co, y + si);
}

static labbool_t RunPoly(void)
{
  double angle = 0.0;
  int radius = LabGetHeight() / 4;
  while (!LabInputKeyReady())
  {
    LabClear();
    angle += 0.01;
    DrawSquare(angle, radius, LABCOLOR_GREEN);
    LabDrawFlush();
    LabDelay(10);
  }
  return WaitNext();
}

static labbool_t RunTruecolor(void)
{
  int x, y, w, h, b, r;

  LabClear();
  for (y = 0, h = LabGetHeight(); y < h; y++)
  {
    for (x = 0, w = LabGetWidth(); x < w; x++)
    {
      b = x < 256 ? x : x < 512 ? 255 : 0;
      r = x < 256 ? 0 : x < 512 ? x - 256 : 0;
      LabSetColorRGB(r, r, b + (y * 255 / h) / 4);
      LabDrawPoint(x, y);
    }
  }
  LabDrawFlush();
  return WaitNext();
}

static labbool_t RunShapes(void)
{
  int w, h;

  LabClearWith(LABCOLOR_DARK_BLUE);
  w = LabGetWidth();
  h = LabGetHeight();

  LabSetColor(LABCOLOR_RED);
  LabDrawRectangle(0, 0, w, h);
  LabSetColor(LABCOLOR_GREEN);
  LabDrawLine(1, 1, w - 1, h - 1);
  LabDrawLine(1, h - 2, w - 1, 0);
  LabSetColor(LABCOLOR_YELLOW);
  LabDrawCircle(w / 2, h / 2, h / 3);
  LabSetColor(LABCOLOR_CYAN);
  LabDrawEllipse(w / 2, h / 2, w / 3, h / 6);
  LabSetColor(LABCOLOR_WHITE);
  LabDrawPoint(w / 2, h / 2);
  /* фигуры, частично выходящие за окно, должны обрезаться */
  LabSetColor(LABCOLOR_MAGENTA);
  LabDrawCircle(0, 0, 100);
  LabDrawLine(-100, h / 2, w + 100, h / 2 + 20);
  LabDrawFlush();
  return WaitNext();
}

static labbool_t RunKeys(void)
{
  int x = LabGetWidth() / 2;
  int y = LabGetHeight() / 2;
  labkey_t key;

  printf("Arrows move the point, Enter goes to the next demo, Esc quits.\n");
  for (;;)
  {
    LabClear();
    LabSetColor(LABCOLOR_WHITE);
    LabDrawRectangle(x - 5, y - 5, x + 6, y + 6);
    LabDrawFlush();

    key = LabInputKey();
    switch (key)
    {
    case LABKEY_LEFT:  x -= 5; break;
    case LABKEY_RIGHT: x += 5; break;
    case LABKEY_UP:    y -= 5; break;
    case LABKEY_DOWN:  y += 5; break;
    case LABKEY_ENTER: return LAB_TRUE;
    case LABKEY_ESC:   return LAB_FALSE;
    default:
      if (key < 0x100)
        printf("key '%c' (%d)\n", (char)key, (int)key);
      else
        printf("key 0x%04X\n", (unsigned)key);
      break;
    }
  }
}

int main(void)
{
  if (LabInit())
  {
    printf("Press any key to switch demos, Esc to quit.\n");
    if (RunShapes() && RunTV() && RunTruecolor() && RunPoly())
      RunKeys();
    LabTerm();
  }
  return 0;
}
