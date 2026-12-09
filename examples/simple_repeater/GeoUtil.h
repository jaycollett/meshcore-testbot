// GeoUtil.h -- distance helpers for the test bot.
// Coordinates are integer micro-degrees (the advert format).

#ifndef _GEO_UTIL_H
#define _GEO_UTIL_H

#include <math.h>
#include <stdio.h>
#include <stddef.h>
#include <stdint.h>

// Great-circle distance in metres (haversine).
inline double geoDistanceM(int32_t lat1, int32_t lon1, int32_t lat2, int32_t lon2) {
  const double k = 3.14159265358979323846 / 180.0 / 1e6;
  const double p1 = lat1 * k, p2 = lat2 * k;
  const double dp = (lat2 - lat1) * k, dl = (lon2 - lon1) * k;
  const double a = sin(dp / 2) * sin(dp / 2) + cos(p1) * cos(p2) * sin(dl / 2) * sin(dl / 2);
  return 6371000.0 * 2 * atan2(sqrt(a), sqrt(1 - a));
}

// "12.3mi" / "19.8km" (one decimal, integer math: no printf float needed).
inline void geoFormatDistance(char* out, size_t cap, double metres, bool km) {
  double v = km ? metres / 1000.0 : metres / 1609.344;
  unsigned long tenths = (unsigned long)(v * 10.0 + 0.5);
  snprintf(out, cap, "%lu.%lu%s", tenths / 10, tenths % 10, km ? "km" : "mi");
}

#endif // _GEO_UTIL_H
