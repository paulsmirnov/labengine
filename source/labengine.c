/*
 * LabEngine implementation.
 *
 * The file is split into two layers:
 *
 *   1. Portable core (most of the file). Owns an off-screen 32-bit frame buffer
 *      (0x00RRGGBB per pixel), rasterizes all primitives itself, keeps the
 *      keyboard queue and implements every public Lab*() function. It has no
 *      knowledge of the operating system.
 *
 *   2. Platform layer (small, at the end). Only creates a window, shows the
 *      frame buffer in it, pumps OS events and reports key presses back to the
 *      core through _labInputKeyPush(). Implemented for Win32 (GDI) and macOS
 *      (Cocoa, written in plain C through the Objective-C runtime so that this
 *      file compiles as ordinary C everywhere).
 *
 * Threading model: everything runs on the caller's thread. OS events are
 * processed inside LabDrawFlush(), LabInputKey(), LabInputKeyReady() and
 * LabDelay(). This is the only model that works on macOS (AppKit must run on the
 * main thread) and it is used on Windows too so that behaviour is identical.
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

#define LAB_KEY_QUEUE_SIZE 32 /* capacity of the keyboard queue is (size - 1) */

/* LabInputKeyReady() is often called in tight loops, while asking the OS for
 * events costs microseconds. It pumps events at most once per this many
 * milliseconds (LabDrawFlush(), LabDelay() and LabInputKey() always pump). */
#define LAB_PUMP_INTERVAL_MS 1

typedef unsigned int labpixel_t; /* 0x00RRGGBB, 32 bits on every supported target */

#define LAB_RGB(r, g, b) ((labpixel_t)((((r) & 0xFF) << 16) | (((g) & 0xFF) << 8) | ((b) & 0xFF)))

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Core state
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

typedef struct labkeyqueue_t
{
  int start;                   /* index of first element */
  int end;                     /* index next to the last element */
  int key[LAB_KEY_QUEUE_SIZE]; /* circular buffer */
} labkeyqueue_t;

typedef struct labstate_t
{
  labbool_t init;          /* LabInit() succeeded and LabTerm() was not called yet */

  int width;               /* frame buffer width in pixels */
  int height;              /* frame buffer height in pixels */
  int scale;               /* integer zoom factor of the window */

  labpixel_t* pixels;      /* frame buffer, width * height, top-down rows */

  labcolor_t penColor;     /* current palette color or LABCOLOR_NA */
  labpixel_t penPixel;     /* current color as a pixel value */

  labkeyqueue_t keys;      /* pending key presses */
  unsigned long lastPump;  /* _labPlatformTicks() of the last non-waiting event pump */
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
 *   Platform interface (implemented at the end of the file)
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

/* Create the window of size (width * scale) x (height * scale) and show it. */
static labbool_t _labPlatformInit(void);
/* Destroy the window and release all OS resources. */
static void _labPlatformTerm(void);
/* Copy the whole frame buffer to the window right now. */
static void _labPlatformPresent(void);
/* Process pending OS events. timeoutMs < 0: block until at least one event
 * arrives, 0: do not wait, > 0: wait at most that many milliseconds. */
static void _labPlatformPumpEvents(int timeoutMs);
/* Monotonic time in milliseconds. */
static unsigned long _labPlatformTicks(void);
/* Audible signal (keyboard queue overflow). */
static void _labPlatformBeep(void);

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Keyboard queue
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

static labbool_t _labInputQueueEmpty(void)
{
  return (s_lab.keys.start == s_lab.keys.end) ? LAB_TRUE : LAB_FALSE;
}

static labbool_t _labInputQueueFull(void)
{
  return ((s_lab.keys.end + 1) % LAB_KEY_QUEUE_SIZE == s_lab.keys.start) ? LAB_TRUE : LAB_FALSE;
}

/* Called by the platform layer. Returns LAB_FALSE when the queue is full. */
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
 *   Rasterizer
 * //////////////////////////////////////////////////////////////////////////////////////////////// */

static LAB_INLINE void _labPutPixel(int x, int y)
{
  if ((unsigned)x < (unsigned)s_lab.width && (unsigned)y < (unsigned)s_lab.height)
    s_lab.pixels[y * s_lab.width + x] = s_lab.penPixel;
}

/* Horizontal span [x1, x2] inclusive, clipped. */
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

/* Vertical span [y1, y2] inclusive, clipped. */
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

/* floor(a / b) and ceil(a / b) for b > 0 (C division truncates toward zero). */
static LAB_INLINE long long _labFloorDiv(long long a, long long b)
{
  return a >= 0 ? a / b : -((-a + b - 1) / b);
}

static LAB_INLINE long long _labCeilDiv(long long a, long long b)
{
  return -_labFloorDiv(-a, b);
}

/* Bresenham line; like GDI LineTo() the end point is not drawn. Requires
 * x1 != x2 and y1 != y2 (axis-parallel lines go to _labHLine/_labVLine).
 *
 * The classic integer algorithm (err = dx - |dy|, e2 = 2 * err, step x when
 * e2 >= -|dy|, step y when e2 <= dx) always steps along the major axis, and
 * after n major steps it has made exactly
 *
 *   m(n) = floor((2 * minor * n + major) / (2 * major))
 *
 * minor steps. With that closed form the line is clipped to the frame buffer
 * analytically: only the visible part is walked, without per-pixel bounds checks,
 * and the pixels are exactly the same as those of the unclipped loop. */
static void _labLine(int x1, int y1, int x2, int y2)
{
  int dx = x2 > x1 ? x2 - x1 : x1 - x2;
  int dy = y2 > y1 ? y2 - y1 : y1 - y2;
  int sx = x1 < x2 ? 1 : -1;
  int sy = y1 < y2 ? 1 : -1;
  int width = s_lab.width;
  int height = s_lab.height;
  int major, minor;            /* lengths along the major and minor axes */
  int a1, b1, sa, sb, la, lb;  /* start, step and frame size along major (a) and minor (b) axes */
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

  /* Pixel n (0 <= n < major) is at major coordinate a1 + sa * n ... */
  n0 = 0;
  n1 = major - 1;
  lo = sa > 0 ? -(long long)a1 : (long long)a1 - (la - 1);
  hi = sa > 0 ? (long long)(la - 1) - a1 : (long long)a1;
  if (lo > n0) n0 = lo;
  if (hi < n1) n1 = hi;

  /* ... and at minor coordinate b1 + sb * m(n), m(n) is non-decreasing. Keep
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

  /* Start at pixel n0. g >= 0 decides a minor step after the current pixel; it
   * is 2 * minor * (n + 1) - major * (2 * m + 1), the same test as e2 <= dx (or
   * e2 >= dy for steep lines) of the classic loop. */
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

/* Students often pass garbage (uninitialized variables, overflowed math). The
 * integer rasterizers are exact only for moderate values, so lines whose end
 * points are farther than LAB_COORD_LIMIT from the origin are first clipped (in
 * double precision) to the guard box [-LAB_COORD_LIMIT, LAB_COORD_LIMIT]^2, which
 * contains the whole frame buffer. Inside the limit the result is bit-exact.
 * Ellipses with a semi-axis above LAB_MAX_RADIUS are not drawn (their error terms
 * would overflow 64-bit arithmetic and the loop would run for billions of steps). */
#define LAB_COORD_LIMIT  (1 << 24)
#define LAB_MAX_RADIUS   (1 << 20)
#define LAB_MAX_SIZE     16384 /* max frame buffer width/height */
#define LAB_MAX_WINDOW   32767 /* max window width/height in pixels */

/* Liang-Barsky clipping of the segment to the guard box. Returns LAB_FALSE when
 * the segment lies completely outside (then it cannot touch the frame buffer). */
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
  /* axis-parallel segments stay exactly axis-parallel (dx or dy is 0) */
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

/* Ellipse outline with center (xm, ym) and semi-axes a, b (A. Zingl's algorithm). */
static void _labEllipse(int xm, int ym, int ia, int ib)
{
  int x, y, a, b;
  long long a2, b2, err, e2;
  long long left, right, top, bottom;
  int inside;

  /* |INT_MIN| does not fit into int: compare in long long first */
  a2 = ia < 0 ? -(long long)ia : (long long)ia;
  b2 = ib < 0 ? -(long long)ib : (long long)ib;
  if (a2 > LAB_MAX_RADIUS || b2 > LAB_MAX_RADIUS)
    return;
  a = (int)a2;
  b = (int)b2;

  /* All pixels lie in [xm - a, xm + a] x [ym - b, ym + b]. */
  left = (long long)xm - a;
  right = (long long)xm + a;
  top = (long long)ym - b;
  bottom = (long long)ym + b;
  if (right < 0 || bottom < 0 || left >= s_lab.width || top >= s_lab.height)
    return; /* completely outside */
  inside = left >= 0 && top >= 0 && right < s_lab.width && bottom < s_lab.height;

  x = -a;
  y = 0;
  a2 = (long long)a * a;
  b2 = (long long)b * b;
  err = (long long)x * (2 * b2 + x) + b2;

  if (inside)
  {
    /* Completely visible: write through row pointers without bounds checks. */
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

    while (y++ < b) /* finish the tips of very flat ellipses */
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

  while (y++ < b) /* finish the tips of very flat ellipses */
  {
    _labPutPixel(xm, ym + y);
    _labPutPixel(xm, ym - y);
  }
}

/* ////////////////////////////////////////////////////////////////////////////////////////////////
 *   Public API: lifecycle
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
  /* keeps all index arithmetic in int and the window within OS limits */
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
  s_lab.pixels = (labpixel_t*)calloc(count, sizeof(labpixel_t)); /* black */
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
 *   Public API: graphics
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

/* Like GDI Rectangle(): the outline covers [left, right) x [top, bottom). */
static LAB_INLINE int _labClampEdge(long long v, int size)
{
  /* an edge outside the frame buffer stays outside: -1 and size are invisible */
  return v < -1 ? -1 : v > size ? size : (int)v;
}

void LabDrawRectangle(int x1, int y1, int x2, int y2)
{
  int left, right, top, bottom;

  LABASSERT_INIT();
  if (x1 == x2 || y1 == y2)
    return;

  /* last covered pixel is (max - 1); computed in long long and clamped so that
   * extreme coordinates cannot overflow int */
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
 *   Public API: input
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
 *   Platform layer: Win32
 * ================================================================================================ */

#if LAB_PLATFORM_WIN32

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
    return 0; /* the window is closed only by LabTerm() */

  case WM_ERASEBKGND:
    return 1; /* the whole client area is painted in WM_PAINT */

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
      default:       return 0; /* character keys arrive as WM_CHAR */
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
  s_win.bmi.bmiHeader.biHeight = -s_lab.height; /* top-down rows */
  s_win.bmi.bmiHeader.biPlanes = 1;
  s_win.bmi.bmiHeader.biBitCount = 32;           /* BGRX == 0x00RRGGBB little-endian */
  s_win.bmi.bmiHeader.biCompression = BI_RGB;

  memset(&wcex, 0, sizeof(wcex));
  wcex.cbSize = sizeof(WNDCLASSEX);
  wcex.style = CS_NOCLOSE; /* disable [X] */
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
 *   Platform layer: macOS (Cocoa via the Objective-C runtime, plain C)
 *   Link with: -framework Cocoa
 * ================================================================================================ */

#if LAB_PLATFORM_COCOA

#include <objc/runtime.h>
#include <objc/message.h>
#include <CoreFoundation/CoreFoundation.h>
#include <CoreGraphics/CoreGraphics.h>
#include <pthread.h>
#include <time.h>

/* AppKit constants (stable ABI values). */
#define LAB_NSWindowStyleMaskTitled              ((unsigned long)1 << 0)
#define LAB_NSWindowStyleMaskMiniaturizable      ((unsigned long)1 << 2)
#define LAB_NSBackingStoreBuffered               2UL
#define LAB_NSApplicationActivationPolicyRegular 0L
#define LAB_NSEventMaskAny                       (~(unsigned long long)0)
#define LAB_NSEventModifierFlagCommand           ((unsigned long)1 << 20)

/* Typed objc_msgSend wrappers: casting to the exact prototype is mandatory on arm64. */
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

/* -------- LabView: NSView subclass that shows the frame buffer and receives keys -------- */

/* The view is layer-backed and hands every frame to Core Animation as the
 * layer contents (an immutable copy of the frame buffer). This avoids drawing
 * into a CABackingStore, which has to wait for the window server to release
 * its buffers and limited LabDrawFlush() to a few hundred calls per second.
 *
 * The image is tagged with the color space of the window, so the window server
 * shows the pixel values as they are, without color matching on every frame.
 * This is also what GDI does on Windows (no color management). */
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
  case 36: case 76: code = LABKEY_ENTER;     break; /* Return, keypad Enter */
  case 53:          code = LABKEY_ESC;       break;
  case 51:          code = LABKEY_BACK;      break; /* Delete (backspace) */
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
      if (ch < 0xF700 || ch > 0xF8FF) /* skip other function keys, as Windows does */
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

/* -------- helpers -------- */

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

/* -------- platform interface -------- */

static labbool_t _labPlatformInit(void)
{
  id pool;
  Class viewClass;
  CGRect frame;

  memset(&s_mac, 0, sizeof(s_mac));

  /* AppKit may be used only from the main thread; calling it from another one
   * crashes the program, so refuse to initialize instead. */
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
    _labMacString("nearest")); /* kCAFilterNearest: keep pixels sharp when scale > 1 */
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
    until = LAB_MSG0(id, LAB_CLS("NSDate"), "distantPast"); /* drain the rest without waiting */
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

/* End of file */
