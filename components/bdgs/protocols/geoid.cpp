#include "geoid.h"

#include <math.h>
#include <stdint.h>

static constexpr float GEOID_STEP_DEG = 2.5f;
static constexpr int GEOID_ROWS = 73;   // 90 S .. 90 N
static constexpr int GEOID_COLS = 144;  // 180 W .. 177.5 E

static const int8_t geoid_table[GEOID_ROWS][GEOID_COLS] = {
#include "geoid_table.inc"
};

float geoid_separation(float lat, float lon) {
  if (!isfinite(lat) || !isfinite(lon)) return 0.0f;
  if (lat > 90.0f) lat = 90.0f;
  if (lat < -90.0f) lat = -90.0f;

  const float y = (lat + 90.0f) / GEOID_STEP_DEG;
  int row = (int)y;
  if (row > GEOID_ROWS - 2) row = GEOID_ROWS - 2;  // the north pole itself

  float x = fmodf(lon + 180.0f, 360.0f);
  if (x < 0.0f) x += 360.0f;
  x /= GEOID_STEP_DEG;
  int col = (int)x;
  if (col > GEOID_COLS - 1) col = GEOID_COLS - 1;
  const int next = (col + 1) % GEOID_COLS;

  const float fy = y - row, fx = x - col;
  const float south = geoid_table[row][col] * (1 - fx) + geoid_table[row][next] * fx;
  const float north = geoid_table[row + 1][col] * (1 - fx) + geoid_table[row + 1][next] * fx;
  return south * (1 - fy) + north * fy;
}
