/* AConfiguration: minimal locale/screen configuration object. */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct AAssetManager AAssetManager;
typedef struct AConfiguration AConfiguration;

struct AConfiguration {
    char language[8];
    char country[8];
    int32_t screen_width_dp;
    int32_t screen_height_dp;
    int32_t screen_size;      /* 1=small 2=normal 3=large 4=xlarge */
    int32_t screen_long;      /* 0 no 1 yes */
    int32_t nav_hidden;       /* 1 = nav hidden */
    int32_t orientation;      /* 1 portrait 2 landscape */
    int32_t density;          /* 160 = mdpi */
};

static AConfiguration *cfg_new(void) {
    AConfiguration *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    memcpy(c->language, "en", 3);
    memcpy(c->country, "US", 3);
    c->screen_size = 2;
    c->screen_long = 0;
    c->nav_hidden = 1;
    c->orientation = 2;
    c->density = 240;
    c->screen_width_dp = 1280;
    c->screen_height_dp = 720;
    return c;
}

AConfiguration *AConfiguration_new(void) { return cfg_new(); }

void AConfiguration_delete(AConfiguration *c) { free(c); }

AConfiguration *AConfiguration_fromAssetManager(AAssetManager *mgr) {
    (void)mgr;
    return cfg_new();
}

void AConfiguration_getLanguage(AConfiguration *c, char *lang) {
    if (c && lang) memcpy(lang, c->language, 2);
    else if (lang) memcpy(lang, "en", 2);
}

void AConfiguration_getCountry(AConfiguration *c, char *country) {
    if (c && country) memcpy(country, c->country, 2);
    else if (country) memcpy(country, "US", 2);
}

int32_t AConfiguration_getScreenSize(AConfiguration *c) { return c ? c->screen_size : 2; }
int32_t AConfiguration_getScreenWidthDp(AConfiguration *c) {
    return c ? c->screen_width_dp : 1280;
}
int32_t AConfiguration_getScreenHeightDp(AConfiguration *c) {
    return c ? c->screen_height_dp : 720;
}
int32_t AConfiguration_getNavHidden(AConfiguration *c) { return c ? c->nav_hidden : 1; }
