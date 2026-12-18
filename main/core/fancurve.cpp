#include "fancurve.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_POINTS 4

static int parse(const char *s, int t[MAX_POINTS], int p[MAX_POINTS])
{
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
        if (*s == ',') s++;
        else if (*s) return 0;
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
    static char s_last[48];
    static int s_t[MAX_POINTS], s_p[MAX_POINTS], s_n = -1;
    if (s_n < 0 || strcmp(s_last, s) != 0) {
        snprintf(s_last, sizeof(s_last), "%s", s);
        s_n = parse(s, s_t, s_p);
    }
    if (s_n < 1) return NAN;
    if (temp <= s_t[0]) return s_p[0];
    for (int i = 1; i < s_n; i++)
        if (temp <= s_t[i]) return s_p[i - 1] + (s_p[i] - s_p[i - 1]) * (temp - s_t[i - 1]) / (float) (s_t[i] - s_t[i - 1]);
    return s_p[s_n - 1];
}

}
