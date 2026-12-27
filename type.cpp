// type.cpp: see type.h
#include "type.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#ifdef ESP_PLATFORM
#include <esp_heap_caps.h>
#endif

// ── Text → glyphs ────────────────────────────────────────
static uint32_t nextChar(const char*& s) {
  const uint8_t* p = (const uint8_t*)s;
  uint32_t c = *p++;
  int more = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
  if (more) c &= 0x3F >> more;
  while (more-- && (*p & 0xC0) == 0x80) c = c << 6 | (*p++ & 0x3F);
  s = (const char*)p;
  return c;
}

static int find(const uint16_t* sorted, int n, uint32_t what) {
  int lo = 0, hi = n - 1;
  while (lo <= hi) {
    int mid = (lo + hi) / 2;
    if (sorted[mid] == what) return mid;
    if (sorted[mid] < what) lo = mid + 1; else hi = mid - 1;
  }
  return -1;
}

static int glyphFor(const Typeface& f, uint32_t& c) {
  int g = find(f.code, f.count, c);
  if (g < 0 && c >= 'a' && c <= 'z') { c -= 32; g = find(f.code, f.count, c); }
  if (g < 0) { c = '?'; g = find(f.code, f.count, c); }
  return g;
}

// Calls each(glyph, penX) with the pen in design units, kerning included.
template <class Each>
static float layOut(const Typeface& f, const char* text, Each each) {
  int32_t pen = 0;
  uint32_t before = 0;
  while (*text) {
    uint32_t c = nextChar(text);
    int g = glyphFor(f, c);
    if (g < 0) continue;
    if (before && before < 128 && c < 128) {
      int k = find(f.kernPair, f.kerns, before << 8 | c);
      if (k >= 0) pen += f.kernBy[k];
    }
    each(g, pen);
    pen += f.advance[g];
    before = c;
  }
  return (float)pen / f.upem;
}

// Walks an outline: line(x0, y0, x1, y1) and quad(x0, y0, cx, cy, x1, y1), in
// design units. Points are x * 2 + on-curve, y.
template <class Line, class Quad>
static void walk(const Typeface& f, int glyph, Line line, Quad quad) {
  const int16_t* p = f.points + f.start[glyph];
  for (int contours = *p++; contours > 0; contours--) {
    int n = *p++;
    const int16_t* q = p;
    p += 2 * n;
    auto X = [&](int i) { return (float)(q[2 * (i % n)] >> 1); };
    auto Y = [&](int i) { return (float)q[2 * (i % n) + 1]; };
    for (int i = 0; i < n;) {
      bool curve = !(q[2 * ((i + 1) % n)] & 1);
      if (curve) { quad(X(i), Y(i), X(i + 1), Y(i + 1), X(i + 2), Y(i + 2)); i += 2; }
      else       { line(X(i), Y(i), X(i + 1), Y(i + 1)); i++; }
    }
  }
}

TypeExtent typeMeasure(const Typeface& f, const char* text) {
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  auto grow = [&](float x, float y) {
    x0 = fminf(x0, x); x1 = fmaxf(x1, x);
    y0 = fminf(y0, y); y1 = fmaxf(y1, y);
  };
  TypeExtent e;
  e.advance = layOut(f, text, [&](int g, int32_t pen) {
    walk(f, g,
      [&](float ax, float ay, float, float) { grow(pen + ax, ay); },
      [&](float ax, float ay, float cx, float cy, float bx, float by) {
        grow(pen + ax, ay);
        // Where the curve turns: beyond its end points, short of its control.
        float dx = ax - 2 * cx + bx, dy = ay - 2 * cy + by;
        const float turn[2] = {dx ? (ax - cx) / dx : 0, dy ? (ay - cy) / dy : 0};
        for (float t : turn)
          if (t > 0 && t < 1)
            grow(pen + ax + t * (2 * (cx - ax) + t * dx), ay + t * (2 * (cy - ay) + t * dy));
      });
  });
  if (x1 < x0) return e;                     // nothing but spaces
  e.x0 = x0 / f.upem; e.x1 = x1 / f.upem;
  e.y0 = y0 / f.upem; e.y1 = y1 / f.upem;
  return e;
}

// ── Glyphs → pixels ──────────────────────────────────────
// Exact area coverage: every edge writes, for each pixel row it crosses, how
// much area opens up to its right. One running sum along the row then gives the
// coverage, however thin the stroke. No oversampling, no lookup tables.
static float* acc = nullptr;
static size_t accSize = 0;

static bool accReserve(size_t n) {
  if (n > accSize) {
    free(acc);
#ifdef ESP_PLATFORM
    acc = (float*)heap_caps_malloc(n * sizeof(float), MALLOC_CAP_SPIRAM);
    if (!acc)
#endif
    acc = (float*)malloc(n * sizeof(float));
    accSize = acc ? n : 0;
  }
  if (acc) memset(acc, 0, n * sizeof(float));
  return acc != nullptr;
}

static void edge(int stride, int rows, float ax, float ay, float bx, float by) {
  if (ay == by) return;
  float dir = 1;
  if (ay > by) { float t = ax; ax = bx; bx = t; t = ay; ay = by; by = t; dir = -1; }
  float slope = (bx - ax) / (by - ay), x = ax;
  for (int y = (int)ay; y < rows && y < by; y++) {
    float dy = fminf(y + 1.0f, by) - fmaxf((float)y, ay);
    float xEnd = x + slope * dy, d = dy * dir;
    float l = fmaxf(0, fminf(x, xEnd)), r = fmaxf(0, fmaxf(x, xEnd));
    x = xEnd;
    int first = (int)l, last = (int)ceilf(r);
    if (last > stride - 1) last = stride - 1;
    if (first > stride - 2) first = stride - 2;
    float* a = acc + (size_t)y * stride;
    if (last <= first + 1) {                 // stays within one pixel
      float right = d * (0.5f * (l + r) - first);
      a[first] += d - right;
      a[first + 1] += right;
      continue;
    }
    float s = 1.0f / (r - l), in = 1 - (l - first), out = r - last + 1;
    float a0 = 0.5f * s * in * in, am = 0.5f * s * out * out;
    a[first] += d * a0;
    if (last == first + 2) a[first + 1] += d * (1 - a0 - am);
    else {
      float a1 = s * (in + 0.5f);
      a[first + 1] += d * (a1 - a0);
      for (int i = first + 2; i < last - 1; i++) a[i] += d * s;
      a[last - 1] += d * (1 - a1 - (last - first - 3) * s - am);
    }
    a[last] += d * am;
  }
}

bool typeDraw(const Typeface& f, const char* text, float x, float baseline,
              float sx, float sy, uint8_t* cov, int w, int h) {
  const float ux = sx / f.upem, uy = sy / f.upem;
  bool ok = true;
  layOut(f, text, [&](int g, int32_t pen) {
    // The glyph's own little canvas, control points included.
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    auto grow = [&](float px, float py) {
      x0 = fminf(x0, px); x1 = fmaxf(x1, px);
      y0 = fminf(y0, py); y1 = fmaxf(y1, py);
    };
    walk(f, g, [&](float ax, float ay, float, float) { grow(ax, ay); },
         [&](float ax, float ay, float cx, float cy, float, float) { grow(ax, ay); grow(cx, cy); });
    if (x1 < x0) return;                     // a space
    int left = (int)floorf(x + (pen + x0) * ux), top = (int)floorf(baseline - y1 * uy);
    int gw = (int)ceilf(x + (pen + x1) * ux) - left + 2;
    int gh = (int)ceilf(baseline - y0 * uy) - top + 1;
    if (left >= w || top >= h || left + gw <= 0 || top + gh <= 0) return;
    if (gw > 1024 || gh > 512 || !accReserve((size_t)gw * gh)) { ok = false; return; }

    auto X = [&](float v) { return x + (pen + v) * ux - left; };
    auto Y = [&](float v) { return baseline - v * uy - top; };
    walk(f, g,
      [&](float ax, float ay, float bx, float by) { edge(gw, gh, X(ax), Y(ay), X(bx), Y(by)); },
      [&](float ax, float ay, float cx, float cy, float bx, float by) {
        float px = X(ax), py = Y(ay), qx = X(cx), qy = Y(cy), rx = X(bx), ry = Y(by);
        float dx = px - 2 * qx + rx, dy = py - 2 * qy + ry;
        int n = 1 + (int)sqrtf(sqrtf(dx * dx + dy * dy) * 2.5f);   // within 0.1 px
        float lx = px, ly = py;
        for (int i = 1; i <= n; i++) {
          float t = (float)i / n;
          float nx = i == n ? rx : px + t * (2 * (qx - px) + t * dx);
          float ny = i == n ? ry : py + t * (2 * (qy - py) + t * dy);
          edge(gw, gh, lx, ly, nx, ny);
          lx = nx; ly = ny;
        }
      });

    for (int row = 0; row < gh; row++) {
      int py = top + row;
      if (py < 0 || py >= h) continue;
      const float* a = acc + (size_t)row * gw;
      uint8_t* out = cov + (size_t)py * w;
      float sum = 0;
      for (int col = 0; col < gw; col++) {
        sum += a[col];
        int px = left + col;
        if (px < 0 || px >= w) continue;
        int c = (int)(fabsf(sum) * 255.0f + 0.5f);
        if (c <= 0) continue;
        if (c > 255) c = 255;
        out[px] = (uint8_t)(out[px] + c - out[px] * c / 255);   // letters may touch
      }
    }
  });
  return ok;
}
