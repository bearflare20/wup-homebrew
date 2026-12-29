/* release: see release.h. The JSON is read with jsmn; downloading and unzipping are the catalogue's (catalog.c). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "wup.h"
#include "fs.h"
#include "wup_system.h"
#include "catalog.h"
#include "release.h"
#define JSMN_STATIC
#include "jsmn/jsmn.h"

static int is(const char *js, const jsmntok_t *t, jsmntype_t type, const char *s) {
    return t && t->type == type && (int)strlen(s) == t->end - t->start
        && !strncmp(js + t->start, s, (size_t)(t->end - t->start));
}
static const jsmntok_t *skip(const jsmntok_t *t, const jsmntok_t *end) {
    int offset = t->end;
    while (++t < end && t->start < offset) {}
    return t;
}
static const jsmntok_t *field(const char *js, const jsmntok_t *obj, const jsmntok_t *end, const char *key) {
    if (obj->type != JSMN_OBJECT) return NULL;
    for (const jsmntok_t *t = obj + 1; t < end - 1 && (t + 1)->start < obj->end; t = skip(t + 1, end))
        if (is(js, t, JSMN_STRING, key)) return t + 1;
    return NULL;
}

static int read_release(release_t *rel, const char *js, const jsmntok_t *obj, const jsmntok_t *end) {
    const jsmntok_t *tag = field(js, obj, end, "tag_name");
    if (!tag || tag->type != JSMN_STRING) return CATALOG_EFORMAT;
    int start = tag->start;
    if (js[start] == 'v' || js[start] == 'V') start++;
    size_t n = (size_t)(tag->end - start);
    if (!n || n >= sizeof rel->version) return CATALOG_EFORMAT;
    memcpy(rel->version, js + start, n);
    rel->version[n] = 0;

    const jsmntok_t *assets = field(js, obj, end, "assets");
    if (!assets || assets->type != JSMN_ARRAY) return 0;
    for (const jsmntok_t *a = assets + 1; a < end && a->start < assets->end; a = skip(a, end)) {
        if (!is(js, field(js, a, end, "name"), JSMN_STRING, RELEASE_ASSET)) continue;
        const jsmntok_t *url = field(js, a, end, "browser_download_url");
        if (!url || url->type != JSMN_STRING || url->end - url->start >= (int)sizeof rel->url)
            return CATALOG_EFORMAT;
        n = (size_t)(url->end - url->start);
        memcpy(rel->url, js + url->start, n);
        rel->url[n] = 0;
        const jsmntok_t *size = field(js, a, end, "size");
        if (size && size->type == JSMN_PRIMITIVE) {
            unsigned long bytes = strtoul(js + size->start, NULL, 10);
            rel->size_kb = (uint32_t)(bytes / 1024 + (bytes % 1024 != 0));
        }
        break;
    }
    return 0;
}

#define RELEASES_PER_PAGE 10                       /* keep the list small in the menu's heap */
static int release_page(release_t *rel, const char *url, int *more) {
    char *js; uint32_t len;
    int r = catalog_get_url(url, "Accept: application/vnd.github+json\r\n", &js, &len);
    if (r) return r;
    jsmn_parser jp; jsmn_init(&jp);
    int n = jsmn_parse(&jp, js, len, NULL, 0);
    jsmntok_t *t = n > 0 ? malloc((size_t)n * sizeof *t) : 0;
    if (!t) { free(js); return n > 0 ? CATALOG_ENOMEM : CATALOG_EFORMAT; }
    jsmn_init(&jp); n = jsmn_parse(&jp, js, len, t, (unsigned)n);
    r = CATALOG_EFORMAT;
    if (n > 0 && skip(t, t + n) == t + n) {
        const jsmntok_t *end = t + n;
        if (!more && t->type == JSMN_OBJECT)
            r = read_release(rel, js, t, end);
        else if (more && t->type == JSMN_ARRAY) {
            r = 0;
            *more = t->size == RELEASES_PER_PAGE;
            for (const jsmntok_t *obj = t + 1; obj < end; obj = skip(obj, end)) {
                if (!is(js, field(js, obj, end, "prerelease"), JSMN_PRIMITIVE, "true")
                    || is(js, field(js, obj, end, "draft"), JSMN_PRIMITIVE, "true")) continue;
                r = read_release(rel, js, obj, end);
                break;
            }
        }
    }
    free(t); free(js);
    return r;
}

int release_check(release_t *rel, release_channel channel) {
    memset(rel, 0, sizeof *rel);
    if (channel == RELEASE_LATEST) return release_page(rel, RELEASES_URL, NULL);

    int more;
    for (unsigned page = 1; ; page++) {
        char url[sizeof RELEASES_LIST_URL + 40];
        snprintf(url, sizeof url, "%s?per_page=%d&page=%u", RELEASES_LIST_URL, RELEASES_PER_PAGE, page);
        int r = release_page(rel, url, &more);
        if (r || rel->version[0] || !more) return r;
    }
}

/* the zip's two files into their slots: each one's first 4 KB is its header sector, the rest its image (written as it
   comes); the header is written last, once the image is whole and its CRC agrees (wup_system.h) */
typedef struct { int which, first, done; } slot_t;
static int s_begin(void *arg, const char *path, uint32_t size) {
    slot_t *x = arg;
    x->which = !strcmp(path, "kernel.bin") ? 1 : !strcmp(path, "homebrew_menu.bin") ? 2 : 0;
    x->first = 1;
    return x->which && size < 4096 + 64 ? CATALOG_EDAMAGED : 0;
}
static int s_data(void *arg, const uint8_t *d, uint32_t n) {
    slot_t *x = arg;
    if (!x->which) return 0;
    if (x->first) {                                   /* (pieces are 4 KB: the first is the header sector) */
        x->first = 0;
        if (n != 4096) return CATALOG_EDAMAGED;
        return (x->which == 1 ? wup_kernel_slot_begin(d) : wup_menu_slot_begin(d)) ? CATALOG_EDAMAGED : 0;
    }
    int w = wup_menu_slot_write(d, n);
    if (w) { char l[64]; snprintf(l, sizeof l, "[update] %s: writing failed (%d)\n", x->which == 1 ? "kernel" : "menu", w); wup_log(l); }
    return w ? CATALOG_EWRITE : 0;
}
static int s_end(void *arg) {
    slot_t *x = arg;
    if (!x->which) return 0;
    int e = wup_menu_slot_end();
    { char l[64]; snprintf(l, sizeof l, "[update] %s: %s (%d)\n", x->which == 1 ? "kernel" : "menu", e ? "not written" : "written", e); wup_log(l); }
    if (e) return CATALOG_EWRITE;
    x->done |= x->which;
    return 0;
}
int release_install(const release_t *rel, void (*progress)(int)) {
    int r = catalog_download(rel->url, rel->size_kb, progress);
    { char l[64]; snprintf(l, sizeof l, "[update] download: %d\n", r); wup_log(l); }
    if (r) return r;
    static const catalog_sink sink = { s_begin, s_data, s_end };
    slot_t x = { 0 };
    r = catalog_unzip(&sink, &x);
    { char l[64]; snprintf(l, sizeof l, "[update] unzip: %d (done %d)\n", r, x.done); wup_log(l); }
    if (!r && x.done != 3) r = CATALOG_EDAMAGED;      /* (both, or the release is not one of ours) */
    fs_remove(ZIP_FILE);
    return r;
}
