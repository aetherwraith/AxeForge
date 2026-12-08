#pragma once

// A fan curve (fan_mode 2): "t:p,t:p,..." with up to 4 points, hottest-chip
// temperature in C rising, duty in %. Straight lines between the points, flat
// before the first and after the last.
namespace fancurve {
bool valid(const char *s);
float duty(const char *s, float temp_c);  // NAN if the curve can't be read
}
