/*
 * type.h: letters as outlines instead of bitmaps
 *
 * The display type is stretched to fill its box, so a short name comes out wide
 * and a long one condensed. A bitmap font can't do that well: enlarge it and the
 * edges turn into stairs. These faces are the original curves (typefaces.h),
 * filled at exactly the size and stretch the screen asks for, with every edge
 * pixel weighted by how much of it the letter really covers.
 *
 * Plain C++, no display library involved: typeDraw() writes coverage (0..255)
 * and the sketch lays ink through it.
 *
 * Not reentrant: one task draws text (uiTask; setup() before that starts).
 */
#pragma once
#include <stdint.h>
#include <stddef.h>

struct Typeface {
  uint16_t upem, cap;              // design units per em, height of a capital
  uint16_t count, kerns;
  const uint16_t *code, *start;    // sorted code points; where each outline begins
  const int16_t  *advance, *points;
  const uint16_t *kernPair;        // sorted, first << 8 | second
  const int16_t  *kernBy;
};

// Distances in em, y pointing up from the baseline.
struct TypeExtent {
  float advance = 0;                         // how far the pen travels
  float x0 = 0, y0 = 0, x1 = 0, y1 = 0;      // the ink itself
};

// Text is UTF-8. A capitals-only face draws lowercase as capitals; a character
// the face doesn't have becomes a question mark.
TypeExtent typeMeasure(const Typeface& face, const char* text);

// Fill `cov` (w x h bytes, zeroed by the caller) with the text's coverage. The
// pen starts at (x, baseline) and an em is sx by sy pixels. Whatever falls
// outside is clipped. False if there was no memory to do it in.
bool typeDraw(const Typeface& face, const char* text, float x, float baseline,
              float sx, float sy, uint8_t* cov, int w, int h);
