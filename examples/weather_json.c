/*
 * weather_json.c — Arena-backed weather CLI using json.h DOM parser
 *
 * Same pipeline as weather.c. The only difference is parse_weather:
 * instead of Str-based key scanning, it uses sheredom/json.h which
 * does one malloc for the full DOM, lets us walk it cleanly, then
 * we free(root) — one free covers the entire parsed tree.
 *
 * Allocation contract:
 *
 *   json_parse()  →  one malloc  →  DOM on heap
 *       │
 *       │  walk DOM; obj_str() copies strings we keep into perm arena
 *       ▼
 *   free(root)    →  DOM gone, strings safe in perm
 *
 * Compile (from repo root):
 *   gcc  -Wall -Wextra -o bin/weather_json examples/weather_json.c -lcurl
 *   zig cc -Wall -Wextra -o bin/weather_json examples/weather_json.c -lcurl
 *
 * Usage:
 *   ./bin/weather_json <city>
 *   ./bin/weather_json "New York" --units imperial
 *   ./bin/weather_json London --json
 */

#define ARENA_IMPLEMENTATION
#include "../arena.h"
#include "rusty_utils.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <curl/curl.h>

/* ------------------------------------------------------------------ */
/*  Arena sizes                                                         */
/* ------------------------------------------------------------------ */

#define PERM_SIZE    (64  * 1024)
#define SCRATCH_SIZE (256 * 1024)

/* ------------------------------------------------------------------ */
/*  Domain types                                                        */
/* ------------------------------------------------------------------ */

typedef enum { UNITS_METRIC, UNITS_IMPERIAL } Units;

typedef struct {
    Str   city;
    Units units;
    int   json_output;
} Config;

typedef struct {
    Str city, country, description, wind_dir;
    int temp, feels_like, temp_min, temp_max;
    int humidity, wind_speed, wind_deg;
    int visibility, clouds;
    Str sunrise, sunset;
} Weather;

/* ------------------------------------------------------------------ */
/*  Result types                                                        */
/* ------------------------------------------------------------------ */

typedef RESULT(Config,  Str) ConfigResult;
typedef RESULT(Str,     Str) FetchResult;
typedef RESULT(Weather, Str) WeatherResult;
typedef RESULT(int,     Str) RunResult;

/* ------------------------------------------------------------------ */
/*  Step 1 — parse CLI args                                             */
/* ------------------------------------------------------------------ */

static ConfigResult parse_args(int argc, char **argv, Arena *perm) {
    if (argc < 2)
        return ERR(ConfigResult, str_from(
            "usage: weather_json <city> [--units metric|imperial] [--json]"));

    Config cfg = {
        .city        = str_from(arena_strdup(perm, argv[1])),
        .units       = UNITS_METRIC,
        .json_output = 0,
    };

    const char *env_units = getenv("WEATHER_UNITS");
    if (env_units && strcmp(env_units, "imperial") == 0)
        cfg.units = UNITS_IMPERIAL;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--units") == 0 && i + 1 < argc) {
            i++;
            if      (strcmp(argv[i], "imperial") == 0) cfg.units = UNITS_IMPERIAL;
            else if (strcmp(argv[i], "metric")   == 0) cfg.units = UNITS_METRIC;
            else return ERR(ConfigResult,
                     str_from("unknown units — use: metric or imperial"));
        } else if (strcmp(argv[i], "--json") == 0) {
            cfg.json_output = 1;
        } else {
            return ERR(ConfigResult,
                str_from(arena_sprintf(perm, "unknown flag: %s", argv[i])));
        }
    }

    return OK(ConfigResult, cfg);
}

/* ------------------------------------------------------------------ */
/*  Step 2 — build URL                                                  */
/* ------------------------------------------------------------------ */

static StrResult build_url(const Config *cfg, Arena *scratch) {
    AStr enc = astr_new(scratch);
    for (size_t i = 0; i < cfg->city.len; i++) {
        unsigned char c = (unsigned char)cfg->city.ptr[i];
        if      (c == ' ')                            astr_push(&enc, "+");
        else if (isalnum(c) || c == '-' || c == '_')  astr_pushf(&enc, "%c", c);
        else                                           astr_pushf(&enc, "%%%02X", c);
    }
    return OK(StrResult, str_from(
        arena_sprintf(scratch, "https://wttr.in/%s?format=j1", enc.s)));
}

/* ------------------------------------------------------------------ */
/*  Step 3 — fetch with libcurl                                         */
/* ------------------------------------------------------------------ */

typedef struct { AStr *builder; } CurlCtx;

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    size_t   total = size * nmemb;
    CurlCtx *ctx   = ud;
    char    *tmp   = malloc(total + 1);
    if (!tmp) return 0;
    memcpy(tmp, ptr, total);
    tmp[total] = '\0';
    astr_push(ctx->builder, tmp);
    free(tmp);
    return total;
}

static FetchResult http_get(Str url, Arena *scratch) {
    CURL *curl = curl_easy_init();
    if (!curl) return ERR(FetchResult, str_from("curl_easy_init failed"));

    AStr    body = astr_new(scratch);
    CurlCtx ctx  = { .builder = &body };

    curl_easy_setopt(curl, CURLOPT_URL,            arena_strdup_str(scratch, url));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,   curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,       &ctx);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION,  1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,         10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT,       "arena-weather/1.0");

    CURLcode rc = curl_easy_perform(curl);

    FetchResult result;
    if (rc != CURLE_OK) {
        result = ERR(FetchResult,
            str_from(arena_sprintf(scratch, "curl: %s", curl_easy_strerror(rc))));
    } else {
        long http_code = 0;
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
        if      (http_code == 404) result = ERR(FetchResult, str_from("city not found"));
        else if (http_code != 200) result = ERR(FetchResult,
            str_from(arena_sprintf(scratch, "HTTP %ld", http_code)));
        else
            result = OK(FetchResult, str_from(body.s));
    }

    curl_easy_cleanup(curl);
    return result;
}

/* ------------------------------------------------------------------ */
/*  json.h helper layer                                                 */
/* ------------------------------------------------------------------ */

/* Walk json_object_s linked list — O(n) scan */
static struct json_value_s *obj_get(struct json_object_s *obj, const char *key) {
    for (struct json_object_element_s *el = obj->start; el; el = el->next)
        if (strcmp(el->name->string, key) == 0) return el->value;
    return NULL;
}

/* First element of a JSON array, or NULL */
static struct json_value_s *arr_first(struct json_array_s *arr) {
    return arr && arr->start ? arr->start->value : NULL;
}

/* int from object key, or default — handles quoted numbers ("42") */
static int obj_int(struct json_object_s *obj, const char *key, int def) {
    struct json_value_s *v = obj_get(obj, key);
    if (!v) return def;
    struct json_number_s *n = json_value_as_number(v);
    if (n) return atoi(n->number);
    struct json_string_s *s = json_value_as_string(v);
    if (s) return atoi(s->string);
    return def;
}

/* string from object key — copied into arena, returns "" on miss */
static Str obj_str(struct json_object_s *obj, const char *key, Arena *a) {
    struct json_string_s *s = json_value_as_string(obj_get(obj, key));
    return s ? str_from(arena_strdup_n(a, s->string, s->string_size))
             : str_from("");
}

/* ------------------------------------------------------------------ */
/*  Step 4 — parse_weather using json.h DOM                            */
/* ------------------------------------------------------------------ */

static WeatherResult parse_weather(Str body, Arena *perm, Units units) {
    Weather w = {0};

    struct json_value_s *root = json_parse(body.ptr, body.len);
    if (!root) return ERR(WeatherResult, str_from("JSON parse failed"));

    struct json_object_s *top = json_value_as_object(root);
    if (!top) { free(root); return ERR(WeatherResult, str_from("root not object")); }

    /* current_condition[0] */
    struct json_array_s  *cc_arr = json_value_as_array(obj_get(top, "current_condition"));
    struct json_value_s  *cc_v   = arr_first(cc_arr);
    struct json_object_s *cc     = cc_v ? json_value_as_object(cc_v) : NULL;
    if (!cc) { free(root); return ERR(WeatherResult, str_from("missing current_condition")); }

    const char *temp_key  = units == UNITS_METRIC ? "temp_C"        : "temp_F";
    const char *feels_key = units == UNITS_METRIC ? "FeelsLikeC"    : "FeelsLikeF";
    const char *wind_key  = units == UNITS_METRIC ? "windspeedKmph" : "windspeedMiles";
    const char *vis_key   = units == UNITS_METRIC ? "visibility"    : "visibilityMiles";

    w.temp       = obj_int(cc, temp_key,  0);
    w.feels_like = obj_int(cc, feels_key, w.temp);
    w.humidity   = obj_int(cc, "humidity",    0);
    w.wind_speed = obj_int(cc, wind_key,      0);
    w.wind_deg   = obj_int(cc, "winddirDegree", 0);
    w.clouds     = obj_int(cc, "cloudcover",  0);
    w.visibility = obj_int(cc, vis_key,      -1);
    w.wind_dir   = obj_str(cc, "winddir16Point", perm);

    /* weatherDesc[0].value */
    struct json_array_s  *desc_arr = json_value_as_array(obj_get(cc, "weatherDesc"));
    struct json_object_s *desc_obj = json_value_as_object(arr_first(desc_arr));
    w.description = desc_obj ? obj_str(desc_obj, "value", perm) : str_from("unknown");

    /* weather[0] — min/max + astronomy */
    struct json_array_s  *wth_arr = json_value_as_array(obj_get(top, "weather"));
    struct json_object_s *wth     = json_value_as_object(arr_first(wth_arr));
    if (wth) {
        const char *mn = units == UNITS_METRIC ? "mintempC" : "mintempF";
        const char *mx = units == UNITS_METRIC ? "maxtempC" : "maxtempF";
        w.temp_min = obj_int(wth, mn, w.temp);
        w.temp_max = obj_int(wth, mx, w.temp);

        struct json_array_s  *astro_arr = json_value_as_array(obj_get(wth, "astronomy"));
        struct json_object_s *astro     = json_value_as_object(arr_first(astro_arr));
        if (astro) {
            w.sunrise = obj_str(astro, "sunrise", perm);
            w.sunset  = obj_str(astro, "sunset",  perm);
        }
    }

    /* nearest_area[0].areaName[0].value + country[0].value */
    struct json_array_s  *area_arr = json_value_as_array(obj_get(top, "nearest_area"));
    struct json_object_s *area     = json_value_as_object(arr_first(area_arr));
    if (area) {
        struct json_array_s  *an_arr = json_value_as_array(obj_get(area, "areaName"));
        struct json_object_s *an     = json_value_as_object(arr_first(an_arr));
        struct json_array_s  *cn_arr = json_value_as_array(obj_get(area, "country"));
        struct json_object_s *cn     = json_value_as_object(arr_first(cn_arr));
        w.city    = an ? obj_str(an, "value", perm) : str_from("?");
        w.country = cn ? obj_str(cn, "value", perm) : str_from("?");
    } else {
        w.city    = str_from("?");
        w.country = str_from("?");
    }

    free(root);  /* one free — entire DOM gone; strings safe in perm */
    return OK(WeatherResult, w);
}

/* ------------------------------------------------------------------ */
/*  Step 5 — render                                                     */
/* ------------------------------------------------------------------ */

static const char *temp_unit(Units u)  { return u == UNITS_METRIC ? "°C"  : "°F"; }
static const char *speed_unit(Units u) { return u == UNITS_METRIC ? "km/h": "mph"; }
static const char *vis_unit(Units u)   { return u == UNITS_METRIC ? "km"  : "mi"; }

static void render_weather(const Weather *w, Units units, Arena *scratch) {
    const char *tu = temp_unit(units);
    const char *su = speed_unit(units);
    const char *vu = vis_unit(units);

    AStr out = astr_new(scratch);

    astr_push(&out,  "\n");
    astr_pushf(&out, "  📍 %.*s, %.*s\n",
        (int)w->city.len, w->city.ptr, (int)w->country.len, w->country.ptr);
    astr_pushf(&out, "  %-22s %.*s\n", "Condition:",
        (int)w->description.len, w->description.ptr);
    astr_push(&out,  "  ──────────────────────────────\n");
    astr_pushf(&out, "  %-22s %d%s\n",      "Temperature:",  w->temp,       tu);
    astr_pushf(&out, "  %-22s %d%s\n",      "Feels like:",   w->feels_like, tu);
    astr_pushf(&out, "  %-22s %d / %d%s\n", "Min / Max:",    w->temp_min, w->temp_max, tu);
    astr_pushf(&out, "  %-22s %d%%\n",      "Humidity:",     w->humidity);
    astr_pushf(&out, "  %-22s %d %s %.*s (%d°)\n", "Wind:",
        w->wind_speed, su,
        (int)w->wind_dir.len, w->wind_dir.ptr, w->wind_deg);
    if (w->visibility >= 0)
        astr_pushf(&out, "  %-22s %d %s\n", "Visibility:", w->visibility, vu);
    astr_pushf(&out, "  %-22s %d%%\n", "Cloud cover:", w->clouds);
    if (w->sunrise.len > 0) {
        astr_push(&out,  "  ──────────────────────────────\n");
        astr_pushf(&out, "  %-22s %.*s\n", "Sunrise:",
            (int)w->sunrise.len, w->sunrise.ptr);
        astr_pushf(&out, "  %-22s %.*s\n", "Sunset:",
            (int)w->sunset.len, w->sunset.ptr);
    }
    astr_push(&out, "\n");

    fputs(out.s, stdout);
}

/* ------------------------------------------------------------------ */
/*  run — pipeline                                                      */
/* ------------------------------------------------------------------ */

static RunResult run(int argc, char **argv, Arena *perm, Arena *scratch) {
    ConfigResult cfg_r = parse_args(argc, argv, perm);
    if (IS_ERR(cfg_r)) return ERR(RunResult, cfg_r.err);
    Config cfg = UNWRAP_OK(cfg_r);

    StrResult url_r = build_url(&cfg, scratch);
    if (IS_ERR(url_r)) return ERR(RunResult, url_r.err);
    Str url = UNWRAP_OK(url_r);

    fprintf(stderr, "fetching weather for %.*s...\n",
        (int)cfg.city.len, cfg.city.ptr);

    FetchResult fetch_r = http_get(url, scratch);
    if (IS_ERR(fetch_r)) return ERR(RunResult, fetch_r.err);
    Str json = UNWRAP_OK(fetch_r);

    if (cfg.json_output) {
        printf("%.*s\n", (int)json.len, json.ptr);
        return OK(RunResult, 0);
    }

    WeatherResult weather_r = parse_weather(json, perm, cfg.units);
    if (IS_ERR(weather_r)) return ERR(RunResult, weather_r.err);
    Weather w = UNWRAP_OK(weather_r);

    render_weather(&w, cfg.units, scratch);
    return OK(RunResult, 0);
}

/* ------------------------------------------------------------------ */
/*  main — owns arenas, guaranteed cleanup                              */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv) {
    Arena perm    = arena_create(PERM_SIZE);
    Arena scratch = arena_create(SCRATCH_SIZE);

    RunResult result = run(argc, argv, &perm, &scratch);

    arena_destroy(&perm);
    arena_destroy(&scratch);

    if (IS_ERR(result)) {
        fprintf(stderr, "error: %.*s\n",
            (int)result.err.len, result.err.ptr);
        return 1;
    }
    return 0;
}
