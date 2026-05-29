/*
 * weather.c — Arena-backed weather CLI
 *
 * Demonstrates:
 *   arena.h       — perm + scratch arenas; AStr for HTTP response streaming
 *                   and render output; Str slices for zero-copy JSON parsing
 *   rusty_utils.h — Result / Option / TRY for clean error propagation
 *
 * Fetches live weather from wttr.in (no API key required) over HTTPS
 * using libcurl. JSON parsed with lightweight Str helpers — no json.h.
 *
 * Usage:
 *   export WEATHER_UNITS=metric      # or imperial (default: metric)
 *   ./bin/weather <city>
 *   ./bin/weather "New York"
 *   ./bin/weather London --json      # raw JSON passthrough
 *
 * Compile (from repo root):
 *   gcc  -Wall -Wextra -o bin/weather examples/weather.c -lcurl
 *   zig cc -Wall -Wextra -o bin/weather examples/weather.c -lcurl
 */

#define ARENA_IMPLEMENTATION
#include "../arena.h"
#include "rusty_utils.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <time.h>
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
            "usage: weather <city> [--units metric|imperial] [--json]"));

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
/*  Step 2 — build URL (percent-encode city, select JSON format)       */
/* ------------------------------------------------------------------ */

static StrResult build_url(const Config *cfg, Arena *scratch) {
    AStr enc = astr_new(scratch);
    for (size_t i = 0; i < cfg->city.len; i++) {
        unsigned char c = (unsigned char)cfg->city.ptr[i];
        if      (c == ' ')                       astr_push(&enc, "+");
        else if (isalnum(c) || c == '-' || c == '_')
                                                  astr_pushf(&enc, "%c", c);
        else                                      astr_pushf(&enc, "%%%02X", c);
    }

    char *url = arena_sprintf(scratch,
        "https://wttr.in/%s?format=j1", enc.s);

    return OK(StrResult, str_from(url));
}

/* ------------------------------------------------------------------ */
/*  Step 3 — fetch with libcurl, stream body into AStr                 */
/* ------------------------------------------------------------------ */

typedef struct { AStr *builder; } CurlCtx;

static size_t curl_write_cb(char *ptr, size_t size, size_t nmemb, void *ud) {
    size_t   total = size * nmemb;
    CurlCtx *ctx   = ud;
    /* NUL-terminate the chunk before pushing into AStr */
    char *tmp = malloc(total + 1);
    if (!tmp) return 0;
    memcpy(tmp, ptr, total);
    tmp[total] = '\0';
    astr_push(ctx->builder, tmp);
    free(tmp);
    return total;
}

static FetchResult http_get(Str url, Arena *scratch) {
    CURL *curl = curl_easy_init();
    if (!curl)
        return ERR(FetchResult, str_from("curl_easy_init failed"));

    AStr    body    = astr_new(scratch);
    CurlCtx ctx     = { .builder = &body };
    char   *url_cstr = arena_strdup_str(scratch, url);

    curl_easy_setopt(curl, CURLOPT_URL,            url_cstr);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION,   curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA,       &ctx);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION,  1L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT,         10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT,       "arena-weather/1.0");

    CURLcode rc = curl_easy_perform(curl);

    FetchResult result;
    if (rc != CURLE_OK) {
        result = ERR(FetchResult,
            str_from(arena_sprintf(scratch, "curl error: %s",
                                   curl_easy_strerror(rc))));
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
/*  Step 4 — lightweight JSON helpers (no external library)            */
/*                                                                      */
/*  Searches for "key": "value" and "key": number patterns.            */
/*  For nested fields, search within a narrowed Str window.            */
/* ------------------------------------------------------------------ */

static OptionStr json_str(Str src, const char *key) {
    char needle[128];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    size_t nlen = strlen(needle);

    for (size_t i = 0; i + nlen <= src.len; i++) {
        if (memcmp(src.ptr + i, needle, nlen) != 0) continue;
        size_t j = i + nlen;
        while (j < src.len && src.ptr[j] == ' ') j++;
        if (j >= src.len || src.ptr[j] != '"') continue;
        size_t start = ++j;
        while (j < src.len && src.ptr[j] != '"') j++;
        return SOME(OptionStr, str_slice(src, start, j));
    }
    return NONE(OptionStr);
}

static OptionInt json_int(Str src, const char *key) {
    char needle[128];
    snprintf(needle, sizeof(needle), "\"%s\":", key);
    size_t nlen = strlen(needle);

    for (size_t i = 0; i + nlen <= src.len; i++) {
        if (memcmp(src.ptr + i, needle, nlen) != 0) continue;
        size_t j = i + nlen;
        while (j < src.len && src.ptr[j] == ' ') j++;
        if (j >= src.len) continue;
        /* value may be a quoted number ("42") or bare (42) */
        if (src.ptr[j] == '"') j++;
        if (j >= src.len || (!isdigit((unsigned char)src.ptr[j]) && src.ptr[j] != '-'))
            continue;
        char tmp[32] = {0};
        size_t k = 0;
        while (j < src.len && k < sizeof(tmp) - 1 &&
               (isdigit((unsigned char)src.ptr[j]) || src.ptr[j] == '-'))
            tmp[k++] = src.ptr[j++];
        return SOME(OptionInt, atoi(tmp));
    }
    return NONE(OptionInt);
}

/* Find the Str window starting after the first occurrence of marker */
static OptionStr json_section(Str src, const char *marker) {
    size_t mlen = strlen(marker);
    for (size_t i = 0; i + mlen <= src.len; i++)
        if (memcmp(src.ptr + i, marker, mlen) == 0)
            return SOME(OptionStr, str_slice(src, i, src.len));
    return NONE(OptionStr);
}

/* ------------------------------------------------------------------ */
/*  Step 4 — parse_weather                                              */
/* ------------------------------------------------------------------ */

static WeatherResult parse_weather(Str body, Arena *perm, Units units) {
    Weather w = {0};

    /* current_condition section */
    OptionStr cc = json_section(body, "\"current_condition\"");
    if (IS_NONE(cc))
        return ERR(WeatherResult, str_from("missing current_condition"));
    Str ccs = UNWRAP(cc);

    const char *temp_key   = units == UNITS_METRIC ? "temp_C"       : "temp_F";
    const char *feels_key  = units == UNITS_METRIC ? "FeelsLikeC"   : "FeelsLikeF";
    const char *wind_key   = units == UNITS_METRIC ? "windspeedKmph": "windspeedMiles";
    const char *vis_key    = units == UNITS_METRIC ? "visibility"    : "visibilityMiles";

    w.temp       = UNWRAP_OR(json_int(ccs, temp_key),  0);
    w.feels_like = UNWRAP_OR(json_int(ccs, feels_key), w.temp);
    w.humidity   = UNWRAP_OR(json_int(ccs, "humidity"), 0);
    w.wind_speed = UNWRAP_OR(json_int(ccs, wind_key),  0);
    w.wind_deg   = UNWRAP_OR(json_int(ccs, "winddirDegree"), 0);
    w.clouds     = UNWRAP_OR(json_int(ccs, "cloudcover"), 0);
    w.visibility = UNWRAP_OR(json_int(ccs, vis_key), -1);

    OptionStr wdir = json_str(ccs, "winddir16Point");
    w.wind_dir = IS_SOME(wdir)
        ? str_from(arena_strdup_str(perm, UNWRAP(wdir)))
        : str_from("?");

    OptionStr desc_sec = json_section(ccs, "\"weatherDesc\"");
    if (IS_SOME(desc_sec)) {
        OptionStr desc = json_str(UNWRAP(desc_sec), "value");
        w.description = IS_SOME(desc)
            ? str_from(arena_strdup_str(perm, UNWRAP(desc)))
            : str_from("unknown");
    } else {
        w.description = str_from("unknown");
    }

    /* min/max temps from weather[0] */
    OptionStr wth = json_section(body, "\"weather\"");
    if (IS_SOME(wth)) {
        Str ws = UNWRAP(wth);
        const char *mn = units == UNITS_METRIC ? "mintempC" : "mintempF";
        const char *mx = units == UNITS_METRIC ? "maxtempC" : "maxtempF";
        w.temp_min = UNWRAP_OR(json_int(ws, mn), w.temp);
        w.temp_max = UNWRAP_OR(json_int(ws, mx), w.temp);

        /* sunrise / sunset from weather[0].astronomy[0] */
        OptionStr astro = json_section(ws, "\"astronomy\"");
        if (IS_SOME(astro)) {
            Str as = UNWRAP(astro);
            OptionStr sr = json_str(as, "sunrise");
            OptionStr ss = json_str(as, "sunset");
            w.sunrise = IS_SOME(sr)
                ? str_from(arena_strdup_str(perm, UNWRAP(sr)))
                : str_from("--");
            w.sunset = IS_SOME(ss)
                ? str_from(arena_strdup_str(perm, UNWRAP(ss)))
                : str_from("--");
        }
    }

    /* nearest_area */
    OptionStr area = json_section(body, "\"nearest_area\"");
    if (IS_SOME(area)) {
        Str as = UNWRAP(area);
        OptionStr aname = json_section(as, "\"areaName\"");
        OptionStr cname = json_section(as, "\"country\"");
        OptionStr av = IS_SOME(aname) ? json_str(UNWRAP(aname), "value") : NONE(OptionStr);
        OptionStr cv = IS_SOME(cname) ? json_str(UNWRAP(cname), "value") : NONE(OptionStr);
        w.city    = IS_SOME(av)
            ? str_from(arena_strdup_str(perm, UNWRAP(av)))
            : str_from("?");
        w.country = IS_SOME(cv)
            ? str_from(arena_strdup_str(perm, UNWRAP(cv)))
            : str_from("?");
    } else {
        w.city    = str_from("?");
        w.country = str_from("?");
    }

    return OK(WeatherResult, w);
}

/* ------------------------------------------------------------------ */
/*  Step 5 — render                                                     */
/* ------------------------------------------------------------------ */

static const char *temp_unit(Units u)  { return u == UNITS_METRIC ? "°C" : "°F"; }
static const char *speed_unit(Units u) { return u == UNITS_METRIC ? "km/h" : "mph"; }
static const char *vis_unit(Units u)   { return u == UNITS_METRIC ? "km" : "mi"; }

static void render_weather(const Weather *w, Units units, Arena *scratch) {
    const char *tu = temp_unit(units);
    const char *su = speed_unit(units);
    const char *vu = vis_unit(units);

    AStr out = astr_new(scratch);

    astr_push(&out,  "\n");
    astr_pushf(&out, "  📍 %.*s, %.*s\n",
        (int)w->city.len, w->city.ptr,
        (int)w->country.len, w->country.ptr);
    astr_pushf(&out, "  %-22s %.*s\n", "Condition:",
        (int)w->description.len, w->description.ptr);
    astr_push(&out,  "  ──────────────────────────────\n");
    astr_pushf(&out, "  %-22s %d%s\n",      "Temperature:",  w->temp,       tu);
    astr_pushf(&out, "  %-22s %d%s\n",      "Feels like:",   w->feels_like, tu);
    astr_pushf(&out, "  %-22s %d / %d%s\n", "Min / Max:",    w->temp_min, w->temp_max, tu);
    astr_pushf(&out, "  %-22s %d%%\n",      "Humidity:",     w->humidity);
    astr_pushf(&out, "  %-22s %d %s %.*s (%d°)\n", "Wind:",
        w->wind_speed, su,
        (int)w->wind_dir.len, w->wind_dir.ptr,
        w->wind_deg);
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
/*  run — pipeline, returns RunResult so errors propagate cleanly      */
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
/*  main — owns arenas, guaranteed cleanup regardless of run() result  */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv) {
    Arena perm    = arena_create(PERM_SIZE);
    Arena scratch = arena_create(SCRATCH_SIZE);

    RunResult result = run(argc, argv, &perm, &scratch);

    arena_destroy(&perm);     /* always reached */
    arena_destroy(&scratch);  /* always reached */

    if (IS_ERR(result)) {
        fprintf(stderr, "error: %.*s\n",
            (int)result.err.len, result.err.ptr);
        return 1;
    }
    return 0;
}
