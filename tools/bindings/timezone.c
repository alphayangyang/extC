#include <glib.h>
#include <stdint.h>
#include <string.h>
#if !GLIB_CHECK_VERSION(2,68,0)
#error "timezone requires GLib 2.68 or newer"
#endif

void *extcTzLoad(const uint8_t *name, int64_t n) {
    if (!name || n < 1 || n > 255) return NULL;
    char id[256];
    // Named zones only. No system-local fallback or path interpretation.
    for (int64_t i = 0; i < n; i++) {
        unsigned char c = name[i];
        if (c == '/') {
            if (i == 0 || i + 1 == n || name[i-1] == '/') return NULL;
        } else if (!g_ascii_isalnum(c) && c != '_' && c != '-' && c != '+') return NULL;
        id[i] = (char)c;
    }
    id[n] = 0;
    if (!strchr(id, '/') && strcmp(id,"UTC") && strcmp(id,"GMT")) return NULL;
    return g_time_zone_new_identifier(id);
}
void extcTzFree(void *p) { g_time_zone_unref(p); }
int32_t extcTzAt(void *zone, int64_t seconds, int32_t *out) {
    // GLib's civil time is limited to years 1..9999.
    if (seconds < -62135596800LL || seconds > 253402300799LL) return 0;
    GDateTime *utc = g_date_time_new_from_unix_utc(seconds);
    if (!utc) return 0;
    GDateTime *dt = g_date_time_to_timezone(utc, zone);
    g_date_time_unref(utc);
    if (!dt) return 0;
    out[0] = g_date_time_get_year(dt);
    out[1] = g_date_time_get_month(dt);
    out[2] = g_date_time_get_day_of_month(dt);
    out[3] = g_date_time_get_hour(dt);
    out[4] = g_date_time_get_minute(dt);
    out[5] = g_date_time_get_second(dt);
    out[6] = (int32_t)(g_date_time_get_utc_offset(dt) / G_TIME_SPAN_SECOND);
    out[7] = g_date_time_is_daylight_savings(dt);
    g_date_time_unref(dt);
    return 1;
}
