/*
 * Реализация LabEngine.
 *
 * Файл состоит из двух частей:
 *
 *   1. Переносимое ядро (большая часть файла). Хранит буфер кадра в памяти
 *      (32 бита на точку, 0x00RRGGBB), само рисует все фигуры, ведёт очередь
 *      нажатий клавиш и реализует все публичные функции Lab*(). Ничего не знает
 *      об операционной системе.
 *
 *   2. Платформенный слой (небольшой, в конце файла). Только создаёт окно,
 *      показывает в нём буфер кадра, обрабатывает события ОС и передаёт нажатия
 *      клавиш в ядро через _labInputKeyPush(). Есть версии для Win32 (GDI) и
 *      macOS (Cocoa; написана на чистом C через Objective-C runtime, поэтому
 *      файл везде компилируется как обычный C).
 *
 * Модель потоков: всё выполняется в потоке вызывающей программы. События ОС
 * обрабатываются внутри LabDrawFlush(), LabInputKey(), LabInputKeyReady() и
 * LabDelay(). Только такая модель работает на macOS (AppKit должен работать в
 * главном потоке), и на Windows она используется так же, чтобы поведение
 * совпадало.
 */

#if defined(_WIN32) && !defined(_CRT_SECURE_NO_WARNINGS)
#define _CRT_SECURE_NO_WARNINGS
#endif

#include "labengine.h"

#include <assert.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define LAB_PLATFORM_WIN32 1
#elif defined(__APPLE__)
#define LAB_PLATFORM_COCOA 1
#else
#error LabEngine supports only Windows and macOS.
#endif

#ifdef _MSC_VER
#define LAB_INLINE __inline
#else
#define LAB_INLINE inline
#endif

#define LABASSERT(e)      assert(e)
#define LABASSERT_INIT()  LABASSERT("LabInit() should be called first!" && s_lab.init)

#define LAB_KEY_QUEUE_SIZE 32 /* вместимость очереди клавиш — (размер - 1) */

/* LabInputKeyReady() часто вызывают в плотном цикле, а опрос событий ОС стоит
 * микросекунды. Поэтому она опрашивает ОС не чаще одного раза за указанное число
 * миллисекунд (LabDrawFlush(), LabDelay() и LabInputKey() опрашивают всегда). */
#define LAB_PUMP_INTERVAL_MS 1

typedef unsigned int labpixel_t; /* 0x00RRGGBB, 32 бита на всех поддерживаемых платформах */

#define LAB_RGB(r, g, b) ((labpixel_t)((((r) & 0xFF) << 16) | (((g) & 0xFF) << 8) | ((b) & 0xFF)))

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Состояние ядра
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

typedef struct labkeyqueue_t
{
  int start;                   /* индекс первого элемента */
  int end;                     /* индекс за последним элементом */
  int key[LAB_KEY_QUEUE_SIZE]; /* кольцевой буфер */
} labkeyqueue_t;

typedef struct labstate_t
{
  labbool_t init;          /* LabInit() прошёл успешно, а LabTerm() ещё не вызывался */

  int width;               /* ширина буфера кадра в точках */
  int height;              /* высота буфера кадра в точках */
  int scale;               /* целый коэффициент увеличения окна */

  labpixel_t* pixels;      /* буфер кадра width * height, строки сверху вниз */

  labcolor_t penColor;     /* текущий цвет палитры или LABCOLOR_NA */
  labpixel_t penPixel;     /* текущий цвет в виде значения точки */

  labkeyqueue_t keys;      /* необработанные нажатия клавиш */
  unsigned long lastPump;  /* время (_labPlatformTicks()) последнего опроса событий без ожидания */
} labstate_t;

static labstate_t s_lab;

static const labpixel_t s_palette[LABCOLOR_COUNT] = {
  LAB_RGB(  0,   0,   0), /* LABCOLOR_BLACK        */
  LAB_RGB(  0,   0, 128), /* LABCOLOR_DARK_BLUE    */
  LAB_RGB(  0, 128,   0), /* LABCOLOR_DARK_GREEN   */
  LAB_RGB(  0, 128, 255), /* LABCOLOR_DARK_CYAN    */
  LAB_RGB(128,   0,   0), /* LABCOLOR_DARK_RED     */
  LAB_RGB(128,   0, 128), /* LABCOLOR_DARK_MAGENTA */
  LAB_RGB(128,  64,   0), /* LABCOLOR_BROWN        */
  LAB_RGB(192, 192, 192), /* LABCOLOR_LIGHT_GREY   */
  LAB_RGB(128, 128, 128), /* LABCOLOR_DARK_GREY    */
  LAB_RGB(  0,   0, 255), /* LABCOLOR_BLUE         */
  LAB_RGB(  0, 255,   0), /* LABCOLOR_GREEN        */
  LAB_RGB(  0, 255, 255), /* LABCOLOR_CYAN         */
  LAB_RGB(255,   0,   0), /* LABCOLOR_RED          */
  LAB_RGB(255,   0, 255), /* LABCOLOR_MAGENTA      */
  LAB_RGB(255, 255,   0), /* LABCOLOR_YELLOW       */
  LAB_RGB(255, 255, 255), /* LABCOLOR_WHITE        */
};

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Интерфейс платформенного слоя (реализован в конце файла)
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

/* Создать окно размером (width * scale) x (height * scale) и показать его. */
static labbool_t _labPlatformInit(void);
/* Уничтожить окно и освободить все ресурсы ОС. */
static void _labPlatformTerm(void);
/* Немедленно вывести в окно весь буфер кадра. */
static void _labPlatformPresent(void);
/* Обработать накопившиеся события ОС. timeoutMs < 0: ждать хотя бы одного
 * события, 0: не ждать, > 0: ждать не дольше указанного числа миллисекунд. */
static void _labPlatformPumpEvents(int timeoutMs);
/* Монотонное время в миллисекундах. */
static unsigned long _labPlatformTicks(void);
/* Звуковой сигнал (переполнение очереди клавиш). */
static void _labPlatformBeep(void);

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Очередь клавиш
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

static labbool_t _labInputQueueEmpty(void)
{
  return (s_lab.keys.start == s_lab.keys.end) ? LAB_TRUE : LAB_FALSE;
}

static labbool_t _labInputQueueFull(void)
{
  return ((s_lab.keys.end + 1) % LAB_KEY_QUEUE_SIZE == s_lab.keys.start) ? LAB_TRUE : LAB_FALSE;
}

/* Вызывается платформенным слоем. Возвращает LAB_FALSE, если очередь заполнена. */
static labbool_t _labInputKeyPush(int code)
{
  if (_labInputQueueFull())
  {
    _labPlatformBeep();
    return LAB_FALSE;
  }
  s_lab.keys.key[s_lab.keys.end] = code;
  s_lab.keys.end = (s_lab.keys.end + 1) % LAB_KEY_QUEUE_SIZE;
  return LAB_TRUE;
}

static int _labInputKeyPop(void)
{
  int code;
  if (_labInputQueueEmpty())
    return 0;
  code = s_lab.keys.key[s_lab.keys.start];
  s_lab.keys.start = (s_lab.keys.start + 1) % LAB_KEY_QUEUE_SIZE;
  return code;
}

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Растеризация (рисование фигур)
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

static LAB_INLINE void _labPutPixel(int x, int y)
{
  if ((unsigned)x < (unsigned)s_lab.width && (unsigned)y < (unsigned)s_lab.height)
    s_lab.pixels[y * s_lab.width + x] = s_lab.penPixel;
}

/* Горизонтальный отрезок [x1, x2] включительно, с отсечением. */
static void _labHLine(int x1, int x2, int y, labpixel_t color)
{
  labpixel_t* p;
  if ((unsigned)y >= (unsigned)s_lab.height)
    return;
  if (x1 < 0)
    x1 = 0;
  if (x2 >= s_lab.width)
    x2 = s_lab.width - 1;
  p = s_lab.pixels + y * s_lab.width;
  for (; x1 <= x2; x1++)
    p[x1] = color;
}

/* Вертикальный отрезок [y1, y2] включительно, с отсечением. */
static void _labVLine(int x, int y1, int y2, labpixel_t color)
{
  labpixel_t* p;
  if ((unsigned)x >= (unsigned)s_lab.width)
    return;
  if (y1 < 0)
    y1 = 0;
  if (y2 >= s_lab.height)
    y2 = s_lab.height - 1;
  p = s_lab.pixels + x;
  for (; y1 <= y2; y1++)
    p[y1 * s_lab.width] = color;
}

/* floor(a / b) и ceil(a / b) при b > 0 (деление в C округляет к нулю). */
static LAB_INLINE long long _labFloorDiv(long long a, long long b)
{
  return a >= 0 ? a / b : -((-a + b - 1) / b);
}

static LAB_INLINE long long _labCeilDiv(long long a, long long b)
{
  return -_labFloorDiv(-a, b);
}

/* Линия по алгоритму Брезенхэма; как и в GDI LineTo(), конечная точка не
 * рисуется. Требует x1 != x2 и y1 != y2 (линии, параллельные осям, рисуют
 * _labHLine/_labVLine).
 *
 * Классический целочисленный алгоритм (err = dx - |dy|, e2 = 2 * err, шаг по x
 * при e2 >= -|dy|, шаг по y при e2 <= dx) всегда шагает по главной оси, и после
 * n шагов по ней делает ровно
 *
 *   m(n) = floor((2 * minor * n + major) / (2 * major))
 *
 * шагов по второстепенной оси. По этой формуле линия отсекается по буферу кадра
 * аналитически: проходится только видимая часть, без проверки границ для каждой
 * точки, а точки получаются ровно те же, что и у цикла без отсечения. */
static void _labLine(int x1, int y1, int x2, int y2)
{
  int dx = x2 > x1 ? x2 - x1 : x1 - x2;
  int dy = y2 > y1 ? y2 - y1 : y1 - y2;
  int sx = x1 < x2 ? 1 : -1;
  int sy = y1 < y2 ? 1 : -1;
  int width = s_lab.width;
  int height = s_lab.height;
  int major, minor;            /* длины по главной и второстепенной осям */
  int a1, b1, sa, sb, la, lb;  /* начало, шаг и размер буфера по главной (a) и второстепенной (b) осям */
  int count, g, minorStep, majorStride, minorStride;
  long long n0, n1, lo, hi, m0;
  labpixel_t* p;
  labpixel_t color = s_lab.penPixel;

  if (dx >= dy)
  {
    major = dx; minor = dy;
    a1 = x1; sa = sx; la = width;
    b1 = y1; sb = sy; lb = height;
    majorStride = sx;
    minorStride = sy * width;
  }
  else
  {
    major = dy; minor = dx;
    a1 = y1; sa = sy; la = height;
    b1 = x1; sb = sx; lb = width;
    majorStride = sy * width;
    minorStride = sx;
  }

  /* Точка n (0 <= n < major) имеет координату по главной оси a1 + sa * n ... */
  n0 = 0;
  n1 = major - 1;
  lo = sa > 0 ? -(long long)a1 : (long long)a1 - (la - 1);
  hi = sa > 0 ? (long long)(la - 1) - a1 : (long long)a1;
  if (lo > n0) n0 = lo;
  if (hi < n1) n1 = hi;

  /* ... и по второстепенной оси b1 + sb * m(n), где m(n) не убывает. Оставляем
   * lo <= m(n) <= hi:  m(n) >= lo  <=>  n >= ceil(major * (2 lo - 1) / (2 minor)),
   *                    m(n) <= hi  <=>  n <= ceil(major * (2 hi + 1) / (2 minor)) - 1. */
  lo = sb > 0 ? -(long long)b1 : (long long)b1 - (lb - 1);
  hi = sb > 0 ? (long long)(lb - 1) - b1 : (long long)b1;
  lo = _labCeilDiv((long long)major * (2 * lo - 1), 2 * (long long)minor);
  hi = _labCeilDiv((long long)major * (2 * hi + 1), 2 * (long long)minor) - 1;
  if (lo > n0) n0 = lo;
  if (hi < n1) n1 = hi;

  if (n0 > n1)
    return;

  /* Начинаем с точки n0. Условие g >= 0 означает шаг по второстепенной оси после
   * текущей точки; g = 2 * minor * (n + 1) - major * (2 * m + 1) — та же проверка,
   * что e2 <= dx (или e2 >= dy для крутых линий) в классическом цикле. */
  m0 = _labFloorDiv(2 * (long long)minor * n0 + major, 2 * (long long)major);
  if (dx >= dy)
    p = s_lab.pixels + (y1 + sy * (int)m0) * width + (x1 + sx * (int)n0);
  else
    p = s_lab.pixels + (y1 + sy * (int)n0) * width + (x1 + sx * (int)m0);
  g = (int)(2 * (long long)minor * (n0 + 1) - (long long)major * (2 * m0 + 1));
  count = (int)(n1 - n0) + 1;
  minorStep = 2 * minor;
  major *= 2;

  for (;;)
  {
    *p = color;
    if (--count == 0)
      break;
    if (g >= 0)
    {
      g -= major;
      p += minorStride;
    }
    g += minorStep;
    p += majorStride;
  }
}

/* В функции рисования могут прийти огромные значения (например, после
 * переполнения в вычислениях). Целочисленные алгоритмы точны только для умеренных
 * чисел, поэтому линии с концами дальше LAB_COORD_LIMIT от начала координат сначала
 * отсекаются (в double) по защитному квадрату [-LAB_COORD_LIMIT, LAB_COORD_LIMIT]^2,
 * который целиком содержит буфер кадра. В пределах лимита результат точный.
 * Эллипсы с полуосью больше LAB_MAX_RADIUS не рисуются (их промежуточные величины
 * переполнили бы 64-битную арифметику, а цикл шёл бы миллиарды шагов). */
#define LAB_COORD_LIMIT  (1 << 24)
#define LAB_MAX_RADIUS   (1 << 20)
#define LAB_MAX_SIZE     16384 /* максимальная ширина/высота буфера кадра */
#define LAB_MAX_WINDOW   32767 /* максимальная ширина/высота окна в точках */

/* Отсечение отрезка по защитному квадрату (алгоритм Лианга-Барски). Возвращает
 * LAB_FALSE, если отрезок целиком снаружи (тогда он не задевает буфер кадра). */
static labbool_t _labGuardClip(int* x1, int* y1, int* x2, int* y2)
{
  const double lim = (double)LAB_COORD_LIMIT;
  double px = *x1, py = *y1;
  double dx = (double)*x2 - px, dy = (double)*y2 - py;
  double p[4], q[4];
  double t0 = 0.0, t1 = 1.0, r;
  int i;

  p[0] = -dx; q[0] = px + lim;
  p[1] =  dx; q[1] = lim - px;
  p[2] = -dy; q[2] = py + lim;
  p[3] =  dy; q[3] = lim - py;
  for (i = 0; i < 4; i++)
  {
    if (p[i] == 0.0)
    {
      if (q[i] < 0.0)
        return LAB_FALSE;
    }
    else
    {
      r = q[i] / p[i];
      if (p[i] < 0.0)
      {
        if (r > t1) return LAB_FALSE;
        if (r > t0) t0 = r;
      }
      else
      {
        if (r < t0) return LAB_FALSE;
        if (r < t1) t1 = r;
      }
    }
  }
  /* отрезки, параллельные осям, такими и остаются (dx или dy равен 0) */
  *x1 = (int)floor(px + t0 * dx + 0.5);
  *y1 = (int)floor(py + t0 * dy + 0.5);
  *x2 = (int)floor(px + t1 * dx + 0.5);
  *y2 = (int)floor(py + t1 * dy + 0.5);
  return LAB_TRUE;
}

static LAB_INLINE labbool_t _labOutsideLimit(int v)
{
  return (v > LAB_COORD_LIMIT || v < -LAB_COORD_LIMIT) ? LAB_TRUE : LAB_FALSE;
}

/* Контур эллипса с центром (xm, ym) и полуосями a, b (алгоритм А. Цингла). */
static void _labEllipse(int xm, int ym, int ia, int ib)
{
  int x, y, a, b;
  long long a2, b2, err, e2;
  long long left, right, top, bottom;
  int inside;

  /* |INT_MIN| не помещается в int: сначала сравниваем в long long */
  a2 = ia < 0 ? -(long long)ia : (long long)ia;
  b2 = ib < 0 ? -(long long)ib : (long long)ib;
  if (a2 > LAB_MAX_RADIUS || b2 > LAB_MAX_RADIUS)
    return;
  a = (int)a2;
  b = (int)b2;

  /* Все точки лежат в [xm - a, xm + a] x [ym - b, ym + b]. */
  left = (long long)xm - a;
  right = (long long)xm + a;
  top = (long long)ym - b;
  bottom = (long long)ym + b;
  if (right < 0 || bottom < 0 || left >= s_lab.width || top >= s_lab.height)
    return; /* целиком снаружи */
  inside = left >= 0 && top >= 0 && right < s_lab.width && bottom < s_lab.height;

  x = -a;
  y = 0;
  a2 = (long long)a * a;
  b2 = (long long)b * b;
  err = (long long)x * (2 * b2 + x) + b2;

  if (inside)
  {
    /* Целиком виден: пишем через указатели на строки без проверки границ. */
    int w = s_lab.width;
    labpixel_t color = s_lab.penPixel;
    labpixel_t* center = s_lab.pixels + ym * w + xm;
    labpixel_t* lower;
    labpixel_t* upper;
    do
    {
      lower = center + y * w;
      upper = center - y * w;
      lower[-x] = color;
      lower[x] = color;
      upper[x] = color;
      upper[-x] = color;
      e2 = 2 * err;
      if (e2 >= (x * 2 + 1) * b2)
      {
        ++x;
        err += (x * 2 + 1) * b2;
      }
      if (e2 <= (y * 2 + 1) * a2)
      {
        ++y;
        err += (y * 2 + 1) * a2;
      }
    } while (x <= 0);

    while (y++ < b) /* дорисовать концы очень сплюснутых эллипсов */
    {
      center[y * w] = color;
      center[-y * w] = color;
    }
    return;
  }

  do
  {
    _labPutPixel(xm - x, ym + y);
    _labPutPixel(xm + x, ym + y);
    _labPutPixel(xm + x, ym - y);
    _labPutPixel(xm - x, ym - y);
    e2 = 2 * err;
    if (e2 >= (x * 2 + 1) * b2)
    {
      ++x;
      err += (x * 2 + 1) * b2;
    }
    if (e2 <= (y * 2 + 1) * a2)
    {
      ++y;
      err += (y * 2 + 1) * a2;
    }
  } while (x <= 0);

  while (y++ < b) /* дорисовать концы очень сплюснутых эллипсов */
  {
    _labPutPixel(xm, ym + y);
    _labPutPixel(xm, ym - y);
  }
}

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Публичный API: жизненный цикл
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

labbool_t LabInit(void)
{
  labparams_t params;

  params.width = 640;
  params.height = 480;
  params.scale = 1;

  return LabInitWith(&params);
}

labbool_t LabInitWith(labparams_t const* params)
{
  size_t count;

  LABASSERT(!s_lab.init);
  if (s_lab.init)
    return LAB_FALSE;

  LABASSERT(params != NULL);
  LABASSERT((params->width > 0) && (params->height > 0));
  LABASSERT(params->scale > 0);
  if (!params || params->width == 0 || params->height == 0 || params->scale == 0)
    return LAB_FALSE;
  /* чтобы вся арифметика индексов помещалась в int, а окно — в лимиты ОС */
  LABASSERT(params->width <= LAB_MAX_SIZE && params->height <= LAB_MAX_SIZE);
  LABASSERT(params->width * params->scale <= LAB_MAX_WINDOW && params->height * params->scale <= LAB_MAX_WINDOW);
  if (params->width > LAB_MAX_SIZE || params->height > LAB_MAX_SIZE || params->scale > LAB_MAX_WINDOW ||
      params->width * params->scale > LAB_MAX_WINDOW || params->height * params->scale > LAB_MAX_WINDOW)
    return LAB_FALSE;

  memset(&s_lab, 0, sizeof(s_lab));
  s_lab.width = (int)params->width;
  s_lab.height = (int)params->height;
  s_lab.scale = (int)params->scale;

  count = (size_t)s_lab.width * (size_t)s_lab.height;
  s_lab.pixels = (labpixel_t*)calloc(count, sizeof(labpixel_t)); /* чёрный */
  if (!s_lab.pixels)
    return LAB_FALSE;

  if (!_labPlatformInit())
  {
    free(s_lab.pixels);
    s_lab.pixels = NULL;
    return LAB_FALSE;
  }

  s_lab.init = LAB_TRUE;
  LabSetColor(LABCOLOR_WHITE);
  return LAB_TRUE;
}

void LabTerm(void)
{
  if (!s_lab.init)
    return;

  _labPlatformTerm();
  free(s_lab.pixels);
  s_lab.pixels = NULL;
  s_lab.init = LAB_FALSE;
}

void LabDelay(int time)
{
  unsigned long start;
  unsigned long elapsed;

  LABASSERT_INIT();
  start = _labPlatformTicks();
  for (;;)
  {
    elapsed = _labPlatformTicks() - start;
    if (time <= 0 || elapsed >= (unsigned long)time)
      break;
    _labPlatformPumpEvents((int)((unsigned long)time - elapsed));
  }
  _labPlatformPumpEvents(0);
  s_lab.lastPump = _labPlatformTicks();
}

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Публичный API: графика
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

int LabGetWidth(void)
{
  LABASSERT_INIT();
  return s_lab.width;
}

int LabGetHeight(void)
{
  LABASSERT_INIT();
  return s_lab.height;
}

void LabClear(void)
{
  LabClearWith(LABCOLOR_BLACK);
}

void LabClearWith(labcolor_t color)
{
  labpixel_t value;
  labpixel_t* p;
  labpixel_t* end;

  LABASSERT_INIT();
  LABASSERT(color >= 0 && color < LABCOLOR_COUNT);
  if (color < 0 || color >= LABCOLOR_COUNT)
    return;

  value = s_palette[color];
  p = s_lab.pixels;
  end = p + (size_t)s_lab.width * (size_t)s_lab.height;
  if (value == 0)
    memset(p, 0, (size_t)(end - p) * sizeof(labpixel_t));
  else
    while (p != end)
      *p++ = value;
}

void LabSetColor(labcolor_t color)
{
  LABASSERT_INIT();
  LABASSERT(color >= 0 && color < LABCOLOR_COUNT);
  if (color < 0 || color >= LABCOLOR_COUNT)
    return;
  s_lab.penColor = color;
  s_lab.penPixel = s_palette[color];
}

void LabSetColorRGB(int r, int g, int b)
{
  LABASSERT_INIT();
  s_lab.penColor = LABCOLOR_NA;
  s_lab.penPixel = LAB_RGB(r, g, b);
}

labcolor_t LabGetColor(void)
{
  LABASSERT_INIT();
  return s_lab.penColor;
}

void LabDrawLine(int x1, int y1, int x2, int y2)
{
  LABASSERT_INIT();
  if (_labOutsideLimit(x1) || _labOutsideLimit(y1) || _labOutsideLimit(x2) || _labOutsideLimit(y2))
  {
    if (!_labGuardClip(&x1, &y1, &x2, &y2))
      return;
  }
  if (y1 == y2)
  {
    if (x1 < x2)
      _labHLine(x1, x2 - 1, y1, s_lab.penPixel);
    else if (x2 < x1)
      _labHLine(x2 + 1, x1, y1, s_lab.penPixel);
  }
  else if (x1 == x2)
  {
    if (y1 < y2)
      _labVLine(x1, y1, y2 - 1, s_lab.penPixel);
    else
      _labVLine(x1, y2 + 1, y1, s_lab.penPixel);
  }
  else
    _labLine(x1, y1, x2, y2);
}

void LabDrawPoint(int x, int y)
{
  LABASSERT_INIT();
  _labPutPixel(x, y);
}

/* Как GDI Rectangle(): контур занимает [left, right) x [top, bottom). */
static LAB_INLINE int _labClampEdge(long long v, int size)
{
  /* край за пределами буфера остаётся за пределами: -1 и size не видны */
  return v < -1 ? -1 : v > size ? size : (int)v;
}

void LabDrawRectangle(int x1, int y1, int x2, int y2)
{
  int left, right, top, bottom;

  LABASSERT_INIT();
  if (x1 == x2 || y1 == y2)
    return;

  /* последняя закрашиваемая точка — (max - 1); считаем в long long и ограничиваем,
   * чтобы экстремальные координаты не переполнили int */
  left   = _labClampEdge(x1 < x2 ? x1 : x2, s_lab.width);
  right  = _labClampEdge((long long)(x1 < x2 ? x2 : x1) - 1, s_lab.width);
  top    = _labClampEdge(y1 < y2 ? y1 : y2, s_lab.height);
  bottom = _labClampEdge((long long)(y1 < y2 ? y2 : y1) - 1, s_lab.height);
  _labHLine(left, right, top, s_lab.penPixel);
  if (bottom != top)
    _labHLine(left, right, bottom, s_lab.penPixel);
  if (bottom - top > 1)
  {
    _labVLine(left, top + 1, bottom - 1, s_lab.penPixel);
    if (right != left)
      _labVLine(right, top + 1, bottom - 1, s_lab.penPixel);
  }
}

void LabDrawCircle(int x, int y, int radius)
{
  LABASSERT_INIT();
  _labEllipse(x, y, radius, radius);
}

void LabDrawEllipse(int x, int y, int a, int b)
{
  LABASSERT_INIT();
  _labEllipse(x, y, a, b);
}

void LabDrawFlush(void)
{
  LABASSERT_INIT();
  _labPlatformPresent();
  _labPlatformPumpEvents(0);
  s_lab.lastPump = _labPlatformTicks();
}

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Публичный API: ввод
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

labkey_t LabInputKey(void)
{
  LABASSERT_INIT();
  while (_labInputQueueEmpty())
    _labPlatformPumpEvents(-1);
  return (labkey_t)_labInputKeyPop();
}

labbool_t LabInputKeyReady(void)
{
  unsigned long now;

  LABASSERT_INIT();
  now = _labPlatformTicks();
  if (now - s_lab.lastPump >= LAB_PUMP_INTERVAL_MS)
  {
    _labPlatformPumpEvents(0);
    s_lab.lastPump = now;
  }
  return _labInputQueueEmpty() ? LAB_FALSE : LAB_TRUE;
}


/* ================================================================================================
 *   Платформенный слой: Win32
 * ================================================================================================ */

#ifdef LAB_PLATFORM_WIN32

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#ifndef MWMO_INPUTAVAILABLE
#define MWMO_INPUTAVAILABLE 0x0004
#endif

static const TCHAR s_winClassName[] = TEXT("LabWindowClass");
static const TCHAR s_winTitle[] = TEXT("Lab Graphics");

static struct
{
  HWND hwnd;
  BITMAPINFO bmi;
  labbool_t classRegistered;
} s_win;

static void _labWinBlit(HDC hdc)
{
  StretchDIBits(hdc,
    0, 0, s_lab.width * s_lab.scale, s_lab.height * s_lab.scale,
    0, 0, s_lab.width, s_lab.height,
    s_lab.pixels, &s_win.bmi, DIB_RGB_COLORS, SRCCOPY);
}

static void _labWinPushRepeated(int code, LPARAM lParam)
{
  int i;
  int repeat = (int)(lParam & 0xFFFF);
  if (repeat < 1)
    repeat = 1;
  for (i = 0; i < repeat; i++)
    if (!_labInputKeyPush(code))
      break;
}

static LRESULT CALLBACK _labWinProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
  switch (msg)
  {
  case WM_CLOSE:
    return 0; /* окно закрывается только через LabTerm() */

  case WM_SYSCOMMAND:
    /* Alt, F10 и Alt+Пробел включают режим системного меню окна: дальше клавиши
     * уходят в меню, а программа стоит в модальном цикле, пока не нажать Esc.
     * Лабораторному окну меню не нужно, поэтому этот режим отключаем. Остальные
     * системные команды (перемещение, сворачивание) обрабатываются как обычно. */
    if ((wParam & 0xFFF0) == SC_KEYMENU)
      return 0;
    break;

  case WM_ERASEBKGND:
    return 1; /* вся клиентская область рисуется в WM_PAINT */

  case WM_PAINT:
    {
      PAINTSTRUCT ps;
      HDC hdc = BeginPaint(hwnd, &ps);
      if (hdc && s_lab.pixels)
        _labWinBlit(hdc);
      EndPaint(hwnd, &ps);
    }
    return 0;

  case WM_CHAR:
    {
      int code;
      switch (wParam)
      {
      case VK_RETURN: code = LABKEY_ENTER; break;
      case VK_ESCAPE: code = LABKEY_ESC;   break;
      case VK_BACK:   code = LABKEY_BACK;  break;
      case VK_TAB:    code = LABKEY_TAB;   break;
      default:        code = (int)wParam;  break;
      }
      _labWinPushRepeated(code, lParam);
    }
    return 0;

  case WM_KEYDOWN:
    {
      int code;
      switch (wParam)
      {
      case VK_LEFT:  code = LABKEY_LEFT;      break;
      case VK_UP:    code = LABKEY_UP;        break;
      case VK_RIGHT: code = LABKEY_RIGHT;     break;
      case VK_DOWN:  code = LABKEY_DOWN;      break;
      case VK_PRIOR: code = LABKEY_PAGE_UP;   break;
      case VK_NEXT:  code = LABKEY_PAGE_DOWN; break;
      default:       return 0; /* символьные клавиши приходят как WM_CHAR */
      }
      _labWinPushRepeated(code, lParam);
    }
    return 0;
  }
  return DefWindowProc(hwnd, msg, wParam, lParam);
}

static labbool_t _labPlatformInit(void)
{
  WNDCLASSEX wcex;
  RECT rc;
  DWORD style = (WS_OVERLAPPEDWINDOW & ~WS_THICKFRAME & ~WS_MAXIMIZEBOX) | WS_VISIBLE;
  HINSTANCE hInstance = GetModuleHandle(NULL);

  memset(&s_win, 0, sizeof(s_win));

  s_win.bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
  s_win.bmi.bmiHeader.biWidth = s_lab.width;
  s_win.bmi.bmiHeader.biHeight = -s_lab.height; /* строки сверху вниз */
  s_win.bmi.bmiHeader.biPlanes = 1;
  s_win.bmi.bmiHeader.biBitCount = 32;           /* BGRX == 0x00RRGGBB в little-endian */
  s_win.bmi.bmiHeader.biCompression = BI_RGB;

  memset(&wcex, 0, sizeof(wcex));
  wcex.cbSize = sizeof(WNDCLASSEX);
  wcex.style = CS_NOCLOSE; /* отключить кнопку [X] */
  wcex.lpfnWndProc = _labWinProc;
  wcex.hInstance = hInstance;
  wcex.hIcon = LoadIcon(NULL, IDI_APPLICATION);
  wcex.hIconSm = LoadIcon(NULL, IDI_APPLICATION);
  wcex.hCursor = LoadCursor(NULL, IDC_ARROW);
  wcex.lpszClassName = s_winClassName;
  if (!RegisterClassEx(&wcex))
    return LAB_FALSE;
  s_win.classRegistered = LAB_TRUE;

  rc.left = 0;
  rc.top = 0;
  rc.right = s_lab.width * s_lab.scale;
  rc.bottom = s_lab.height * s_lab.scale;
  AdjustWindowRect(&rc, style, FALSE);

  s_win.hwnd = CreateWindow(s_winClassName, s_winTitle, style,
    CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
    NULL, NULL, hInstance, NULL);
  if (!s_win.hwnd)
  {
    UnregisterClass(s_winClassName, hInstance);
    s_win.classRegistered = LAB_FALSE;
    return LAB_FALSE;
  }

  UpdateWindow(s_win.hwnd);
  SetForegroundWindow(s_win.hwnd);
  _labPlatformPumpEvents(0);
  return LAB_TRUE;
}

static void _labPlatformTerm(void)
{
  if (s_win.hwnd)
  {
    DestroyWindow(s_win.hwnd);
    s_win.hwnd = NULL;
  }
  _labPlatformPumpEvents(0);
  if (s_win.classRegistered)
  {
    UnregisterClass(s_winClassName, GetModuleHandle(NULL));
    s_win.classRegistered = LAB_FALSE;
  }
}

static void _labPlatformPresent(void)
{
  HDC hdc = GetDC(s_win.hwnd);
  if (hdc)
  {
    _labWinBlit(hdc);
    ReleaseDC(s_win.hwnd, hdc);
  }
  ValidateRect(s_win.hwnd, NULL);
}

static void _labPlatformPumpEvents(int timeoutMs)
{
  MSG msg;
  if (timeoutMs != 0)
    MsgWaitForMultipleObjectsEx(0, NULL, timeoutMs < 0 ? INFINITE : (DWORD)timeoutMs,
      QS_ALLINPUT, MWMO_INPUTAVAILABLE);
  while (PeekMessage(&msg, NULL, 0, 0, PM_REMOVE))
  {
    TranslateMessage(&msg);
    DispatchMessage(&msg);
  }
}

static unsigned long _labPlatformTicks(void)
{
  return (unsigned long)GetTickCount();
}

static void _labPlatformBeep(void)
{
  MessageBeep(0xFFFFFFFF);
}

#endif /* LAB_PLATFORM_WIN32 */


/* ================================================================================================
 *   Платформенный слой: macOS (Cocoa через Objective-C runtime, на чистом C)
 *   Линковать с: -framework Cocoa
 * ================================================================================================ */

#ifdef LAB_PLATFORM_COCOA

#include <objc/runtime.h>
#include <objc/message.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <pthread.h>
#include <time.h>

/* Константы AppKit (значения стабильны в ABI). */
#define LAB_NSWindowStyleMaskTitled              ((unsigned long)1 << 0)
#define LAB_NSWindowStyleMaskMiniaturizable      ((unsigned long)1 << 2)
#define LAB_NSBackingStoreBuffered               2UL
#define LAB_NSApplicationActivationPolicyRegular 0L
#define LAB_NSEventMaskAny                       (~(unsigned long long)0)
#define LAB_NSEventModifierFlagCommand           ((unsigned long)1 << 20)

/* Типизированные обёртки над objc_msgSend: на arm64 приведение к точному прототипу обязательно. */
#define LAB_SEL(name) sel_registerName(name)
#define LAB_CLS(name) ((id)objc_getClass(name))
#define LAB_MSG0(R, obj, sel) \
  ((R (*)(id, SEL))objc_msgSend)((id)(obj), LAB_SEL(sel))
#define LAB_MSG1(R, obj, sel, T1, a1) \
  ((R (*)(id, SEL, T1))objc_msgSend)((id)(obj), LAB_SEL(sel), a1)

extern void NSBeep(void);

static struct
{
  id app;
  id window;
  id view;
  id mode;              /* NSDefaultRunLoopMode */
  CGColorSpaceRef colorSpace;
} s_mac;

/* -------- LabView: наследник NSView, показывает буфер кадра и принимает клавиши -------- */

/* View работает через слой Core Animation и передаёт каждый кадр как содержимое
 * слоя (неизменяемую копию буфера кадра). Так не нужно рисовать в CABackingStore,
 * который ждёт, пока оконный сервер освободит буферы, и ограничивал LabDrawFlush()
 * несколькими сотнями вызовов в секунду.
 *
 * Картинка помечается цветовым пространством окна, поэтому оконный сервер
 * показывает значения точек как есть, без пересчёта цвета на каждом кадре.
 * Так же поступает GDI на Windows (без управления цветом). */
static void _labViewUpdateLayer(id self, SEL cmd)
{
  id layer;
  id nsColorSpace;
  CGColorSpaceRef colorSpace = NULL;
  CFDataRef data;
  CGDataProviderRef provider;
  CGImageRef image = NULL;
  size_t bytes;

  (void)cmd;
  layer = LAB_MSG0(id, self, "layer");
  if (!s_lab.pixels || !layer)
    return;

  nsColorSpace = s_mac.window ? LAB_MSG0(id, s_mac.window, "colorSpace") : NULL;
  if (nsColorSpace)
    colorSpace = LAB_MSG0(CGColorSpaceRef, nsColorSpace, "CGColorSpace");
  if (!colorSpace)
    colorSpace = s_mac.colorSpace;

  bytes = (size_t)s_lab.width * (size_t)s_lab.height * sizeof(labpixel_t);
  data = CFDataCreate(NULL, (const UInt8*)s_lab.pixels, (CFIndex)bytes);
  if (!data)
    return;
  provider = CGDataProviderCreateWithCFData(data);
  if (provider)
  {
    image = CGImageCreate((size_t)s_lab.width, (size_t)s_lab.height, 8, 32,
      (size_t)s_lab.width * sizeof(labpixel_t), colorSpace,
      (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaNoneSkipFirst,
      provider, NULL, false, kCGRenderingIntentDefault);
    CGDataProviderRelease(provider);
  }
  if (image)
  {
    LAB_MSG1(void, layer, "setContents:", id, (id)image);
    CGImageRelease(image);
  }
  CFRelease(data);
}

static void _labViewKeyDown(id self, SEL cmd, id event)
{
  unsigned short keyCode;
  unsigned long modifiers;
  id chars;
  int code = 0;

  (void)self; (void)cmd;
  modifiers = LAB_MSG0(unsigned long, event, "modifierFlags");
  if (modifiers & LAB_NSEventModifierFlagCommand)
    return;

  keyCode = LAB_MSG0(unsigned short, event, "keyCode");
  switch (keyCode)
  {
  case 36: case 76: code = LABKEY_ENTER;     break; /* Return и Enter на цифровой клавиатуре */
  case 53:          code = LABKEY_ESC;       break;
  case 51:          code = LABKEY_BACK;      break; /* Delete (Backspace) */
  case 48:          code = LABKEY_TAB;       break;
  case 123:         code = LABKEY_LEFT;      break;
  case 124:         code = LABKEY_RIGHT;     break;
  case 125:         code = LABKEY_DOWN;      break;
  case 126:         code = LABKEY_UP;        break;
  case 116:         code = LABKEY_PAGE_UP;   break;
  case 121:         code = LABKEY_PAGE_DOWN; break;
  default:
    chars = LAB_MSG0(id, event, "characters");
    if (chars && LAB_MSG0(unsigned long, chars, "length") > 0)
    {
      unsigned short ch = LAB_MSG1(unsigned short, chars, "characterAtIndex:", unsigned long, 0UL);
      if (ch < 0xF700 || ch > 0xF8FF) /* пропускаем прочие функциональные клавиши, как и Windows */
        code = ch;
    }
    break;
  }
  if (code)
    _labInputKeyPush(code);
}

static BOOL _labViewYes(id self, SEL cmd)
{
  (void)self; (void)cmd;
  return YES;
}

static Class _labViewClass(void)
{
  Class cls = objc_getClass("LabView");
  if (cls)
    return cls;
  cls = objc_allocateClassPair(objc_getClass("NSView"), "LabView", 0);
  if (!cls)
    return NULL;
  class_addMethod(cls, LAB_SEL("wantsUpdateLayer"), (IMP)_labViewYes, "c@:");
  class_addMethod(cls, LAB_SEL("updateLayer"), (IMP)_labViewUpdateLayer, "v@:");
  class_addMethod(cls, LAB_SEL("keyDown:"), (IMP)_labViewKeyDown, "v@:@");
  class_addMethod(cls, LAB_SEL("acceptsFirstResponder"), (IMP)_labViewYes, "c@:");
  class_addMethod(cls, LAB_SEL("isOpaque"), (IMP)_labViewYes, "c@:");
  objc_registerClassPair(cls);
  return cls;
}

/* -------- вспомогательные функции -------- */

static id _labMacPoolPush(void)
{
  return LAB_MSG0(id, LAB_MSG0(id, LAB_CLS("NSAutoreleasePool"), "alloc"), "init");
}

static void _labMacPoolPop(id pool)
{
  LAB_MSG0(void, pool, "drain");
}

static id _labMacString(const char* s)
{
  return LAB_MSG1(id, LAB_CLS("NSString"), "stringWithUTF8String:", const char*, s);
}

/* -------- интерфейс платформенного слоя -------- */

static labbool_t _labPlatformInit(void)
{
  id pool;
  Class viewClass;
  CGRect frame;

  memset(&s_mac, 0, sizeof(s_mac));

  /* AppKit можно использовать только из главного потока; вызов из другого потока
   * роняет программу, поэтому вместо этого отказываемся инициализироваться. */
  LABASSERT("LabInit() must be called from the main thread on macOS" && pthread_main_np());
  if (!pthread_main_np())
    return LAB_FALSE;

  pool = _labMacPoolPush();

  s_mac.app = LAB_MSG0(id, LAB_CLS("NSApplication"), "sharedApplication");
  if (!s_mac.app)
  {
    _labMacPoolPop(pool);
    return LAB_FALSE;
  }
  LAB_MSG1(BOOL, s_mac.app, "setActivationPolicy:", long, LAB_NSApplicationActivationPolicyRegular);

  viewClass = _labViewClass();
  s_mac.colorSpace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  s_mac.mode = (id)kCFRunLoopDefaultMode;

  frame = CGRectMake(0, 0, (CGFloat)(s_lab.width * s_lab.scale), (CGFloat)(s_lab.height * s_lab.scale));

  s_mac.window = ((id (*)(id, SEL, CGRect, unsigned long, unsigned long, BOOL))objc_msgSend)(
    LAB_MSG0(id, LAB_CLS("NSWindow"), "alloc"), LAB_SEL("initWithContentRect:styleMask:backing:defer:"),
    frame, LAB_NSWindowStyleMaskTitled | LAB_NSWindowStyleMaskMiniaturizable,
    LAB_NSBackingStoreBuffered, NO);
  if (viewClass)
    s_mac.view = ((id (*)(id, SEL, CGRect))objc_msgSend)(
      LAB_MSG0(id, (id)viewClass, "alloc"), LAB_SEL("initWithFrame:"), frame);
  if (!s_mac.window || !s_mac.view || !s_mac.colorSpace)
  {
    _labMacPoolPop(pool);
    _labPlatformTerm();
    return LAB_FALSE;
  }

  LAB_MSG1(void, s_mac.window, "setReleasedWhenClosed:", BOOL, NO);
  LAB_MSG1(void, s_mac.window, "setTitle:", id, _labMacString("Lab Graphics"));
  LAB_MSG1(void, s_mac.view, "setWantsLayer:", BOOL, YES);
  LAB_MSG1(void, LAB_MSG0(id, s_mac.view, "layer"), "setMagnificationFilter:", id,
    _labMacString("nearest")); /* kCAFilterNearest: точки остаются чёткими при scale > 1 */
  LAB_MSG1(void, s_mac.window, "setContentView:", id, s_mac.view);
  LAB_MSG0(void, s_mac.window, "center");
  LAB_MSG1(void, s_mac.window, "makeKeyAndOrderFront:", id, (id)NULL);
  LAB_MSG1(BOOL, s_mac.window, "makeFirstResponder:", id, s_mac.view);

  LAB_MSG0(void, s_mac.app, "finishLaunching");
  LAB_MSG1(void, s_mac.app, "activateIgnoringOtherApps:", BOOL, YES);

  _labMacPoolPop(pool);
  _labPlatformPumpEvents(0);
  return LAB_TRUE;
}

static void _labPlatformTerm(void)
{
  id pool = _labMacPoolPush();
  if (s_mac.window)
  {
    LAB_MSG1(void, s_mac.window, "orderOut:", id, (id)NULL);
    LAB_MSG0(void, s_mac.window, "close");
    LAB_MSG0(void, s_mac.window, "release");
    s_mac.window = NULL;
  }
  if (s_mac.view)
  {
    LAB_MSG0(void, s_mac.view, "release");
    s_mac.view = NULL;
  }
  _labMacPoolPop(pool);
  _labPlatformPumpEvents(0);
  if (s_mac.colorSpace)
  {
    CGColorSpaceRelease(s_mac.colorSpace);
    s_mac.colorSpace = NULL;
  }
}

static void _labPlatformPresent(void)
{
  id pool = _labMacPoolPush();
  LAB_MSG1(void, s_mac.view, "setNeedsDisplay:", BOOL, YES);
  LAB_MSG0(void, s_mac.view, "displayIfNeeded");
  LAB_MSG0(void, LAB_CLS("CATransaction"), "flush");
  _labMacPoolPop(pool);
}

static void _labPlatformPumpEvents(int timeoutMs)
{
  id pool;
  id until;
  id event;

  if (!s_mac.app)
    return;

  pool = _labMacPoolPush();
  if (timeoutMs < 0)
    until = LAB_MSG0(id, LAB_CLS("NSDate"), "distantFuture");
  else if (timeoutMs == 0)
    until = LAB_MSG0(id, LAB_CLS("NSDate"), "distantPast");
  else
    until = LAB_MSG1(id, LAB_CLS("NSDate"), "dateWithTimeIntervalSinceNow:", double, timeoutMs / 1000.0);

  for (;;)
  {
    event = ((id (*)(id, SEL, unsigned long long, id, id, BOOL))objc_msgSend)(
      s_mac.app, LAB_SEL("nextEventMatchingMask:untilDate:inMode:dequeue:"),
      LAB_NSEventMaskAny, until, s_mac.mode, YES);
    if (!event)
      break;
    LAB_MSG1(void, s_mac.app, "sendEvent:", id, event);
    until = LAB_MSG0(id, LAB_CLS("NSDate"), "distantPast"); /* остальные события забираем без ожидания */
  }
  LAB_MSG0(void, s_mac.app, "updateWindows");
  _labMacPoolPop(pool);
}

static unsigned long _labPlatformTicks(void)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (unsigned long)ts.tv_sec * 1000UL + (unsigned long)(ts.tv_nsec / 1000000L);
}

static void _labPlatformBeep(void)
{
  NSBeep();
}

#endif /* LAB_PLATFORM_COCOA */

/* Конец файла */
