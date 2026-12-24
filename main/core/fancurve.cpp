#include "fancurve.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_POINTS 4

static int parse(const char *s, int t[MAX_POINTS], int p[MAX_POINTS])
{
    if (!s) return 0;
    int n = 0;
    while (*s && n < MAX_POINTS) {
        char *e;
        long a = strtol(s, &e, 10);
        if (e == s || *e != ':') return 0;
        s = e + 1;
        long b = strtol(s, &e, 10);
        if (e == s) return 0;
        if (a < 20 || a > 95 || b < 10 || b > 100) return 0;
        if (n && a <= t[n - 1]) return 0;  // temperatures rising
        t[n] = (int) a;
        p[n] = (int) b;
        n++;
        s = e;
        if (*s == ',') {
            s++;
            if (!*s) return 0;  // reject trailing comma
        } else if (*s) {
            return 0;
        }
    }
    return *s ? 0 : n;
}

namespace fancurve {

bool valid(const char *s)
{
    int t[MAX_POINTS], p[MAX_POINTS];
    return parse(s, t, p) >= 1;
}

float duty(const char *s, float temp)
{
    if (!s || isnan(temp)) return NAN;
    int t[MAX_POINTS], p[MAX_POINTS];
    int n = parse(s, t, p);
    if (n < 1) return NAN;
    if (temp <= t[0]) return p[0];
    for (int i = 1; i < n; i++)
        if (temp <= t[i]) return p[i - 1] + (p[i] - p[i - 1]) * (temp - t[i - 1]) / (float) (t[i] - t[i - 1]);
    return p[n - 1];
}

}
