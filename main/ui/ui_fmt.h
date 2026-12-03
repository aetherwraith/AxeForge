#pragma once
#include <stdio.h>
#include "lvgl.h"
#include "ui/theme.h"

namespace ui_fmt {

inline void fmt_hash(float ghs, char *val, size_t vl, const char **unit)
{
    if (ghs >= 1000.0f) {
        snprintf(val, vl, "%.2f", ghs / 1000.0f);
        *unit = "TH/s";
    } else {
        snprintf(val, vl, "%.0f", ghs);
        *unit = "GH/s";
    }
}

inline void fmt_diff(double d, char *out, size_t len, int prec = 2)
{
    static const char *const SUF[] = {"", "k", "M", "G", "T", "P", "E"};
    int i = 0;
    while (d >= 1000.0 && i < 6) {
        d /= 1000.0;
        i++;
    }
    if (!i) snprintf(out, len, "%.0f", d);
    else snprintf(out, len, "%.*f%s", prec, d, SUF[i]);
}

inline lv_color_t temp_color(float t, float warn, float hot, lv_color_t ok_col, lv_color_t warn_col, lv_color_t hot_col)
{
    if (t >= hot) return hot_col;
    if (t >= warn) return warn_col;
    return ok_col;
}

inline lv_color_t fee_color(float f)
{
    if (theme::ember()) return lv_color_hex(theme::mempool_fee_rgb(f));
    if (f < 2) return lv_color_hex(0x5b3fd9);
    if (f < 5) return lv_color_hex(0x3d7bff);
    if (f < 10) return lv_color_hex(0x1fbfa0);
    if (f < 20) return lv_color_hex(0x8fd12b);
    if (f < 50) return lv_color_hex(0xffb21c);
    return lv_color_hex(0xff3b5c);
}

inline void hash_markup(const char *h, int per_line, char *out, size_t n, int max_chars = 64)
{
    int o = 0, z = 0;
    while (z < 64 && h[z] == '0') z++;
    bool col = false;
    for (int i = 0; i < max_chars && i < 64 && h[i] && o < (int) n - 12; i++) {
        if (i && i % per_line == 0) {
            if (col) out[o++] = '#';
            out[o++] = '\n';
            col = false;
        }
        if (i < z && !col) {
            o += snprintf(out + o, n - o, "#00e5ff ");
            col = true;
        }
        if (i == z && col) {
            out[o++] = '#';
            col = false;
        }
        out[o++] = h[i];
    }
    if (col) out[o++] = '#';
    out[o] = 0;
}

inline void set_text_if_changed(lv_obj_t *lbl, const char *txt)
{
    if (!lbl || !txt) return;
    const char *cur = lv_label_get_text(lbl);
    if (!cur || strcmp(cur, txt) != 0) lv_label_set_text(lbl, txt);
}

inline void set_text_fmt_if_changed(lv_obj_t *lbl, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
inline void set_text_fmt_if_changed(lv_obj_t *lbl, const char *fmt, ...)
{
    if (!lbl) return;
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    set_text_if_changed(lbl, buf);
}

inline void set_bar_if_changed(lv_obj_t *bar, int32_t val, lv_anim_enable_t anim = LV_ANIM_ON)
{
    if (bar && lv_bar_get_value(bar) != val) lv_bar_set_value(bar, val, anim);
}

inline void refresh_history_chart(lv_obj_t *chart, lv_chart_series_t *ser, const float *hist, int len, uint16_t head)
{
    if (!chart || !ser) return;
    const uintptr_t tag = (uintptr_t) head + 1;
    if ((uintptr_t) lv_obj_get_user_data(chart) == tag) return;
    lv_obj_set_user_data(chart, (void *) tag);
    float vmax = 1;
    for (int i = 0; i < len; i++)
        if (hist[i] > vmax) vmax = hist[i];
    if (vmax > 29000.0f) vmax = 29000.0f;  // lv_coord_t is int16_t; keep below LV_CHART_POINT_NONE (32767)
    lv_chart_set_range(chart, LV_CHART_AXIS_PRIMARY_Y, 0, (lv_coord_t) (vmax * 1.1f));
    for (int i = 0; i < len; i++) {
        float h = hist[(head + i) % len];
        if (h > 32766.0f) h = 32766.0f;
        ser->y_points[i] = h > 0 ? (lv_coord_t) h : LV_CHART_POINT_NONE;
    }
    lv_chart_refresh(chart);
}

} // namespace ui_fmt
