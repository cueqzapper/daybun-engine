// dgcore – Bildverwaltung: Hash-Suche, Blöcke mit stabilen Zeigern, Sprite-Blätter (siehe dg_img.h).
#include "dg_img.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static uint32_t name_hash(const char *s) {
    uint32_t h = 2166136261u;  // FNV-1a
    for (; *s; s++) h = (h ^ (uint8_t)*s) * 16777619u;
    return h;
}

dg_imgslot *imgreg_at(dg_imgreg *r, int i) {
    return &r->chunks[i / DG_IMG_CHUNK][i % DG_IMG_CHUNK];
}

static const dg_imgslot *slot_c(const dg_imgreg *r, int i) {
    return &r->chunks[i / DG_IMG_CHUNK][i % DG_IMG_CHUNK];
}

int imgreg_find(const dg_imgreg *r, const char *name) {
    if (!r->hcap) return -1;
    uint32_t m = (uint32_t)r->hcap - 1;
    for (uint32_t h = name_hash(name) & m;; h = (h + 1) & m) {
        int i = r->hash[h];
        if (i < 0) return -1;
        if (strcmp(slot_c(r, i)->name, name) == 0) return i;
    }
}

// Tabelle auf cap Plätze (Zweierpotenz) neu aufbauen
static bool rehash(dg_imgreg *r, int cap) {
    int *h = malloc((size_t)cap * sizeof *h);
    if (!h) return false;
    for (int i = 0; i < cap; i++) h[i] = -1;
    uint32_t m = (uint32_t)cap - 1;
    for (int i = 0; i < r->n; i++) {
        uint32_t k = name_hash(slot_c(r, i)->name) & m;
        while (h[k] >= 0) k = (k + 1) & m;
        h[k] = i;
    }
    free(r->hash);
    r->hash = h;
    r->hcap = cap;
    return true;
}

int imgreg_add(dg_imgreg *r, const char *name) {
    if (strlen(name) >= DG_IMG_NAME || r->n >= DG_IMG_MAX) return -1;
    if ((r->n + 1) * 4 > r->hcap * 3 && !rehash(r, r->hcap ? r->hcap * 2 : 256)) return -1;  // Füllgrad ≤ 75 %
    if (r->n / DG_IMG_CHUNK >= r->n_chunks) {
        dg_imgslot **c = realloc(r->chunks, (size_t)(r->n_chunks + 1) * sizeof *c);
        if (!c) return -1;
        r->chunks = c;
        if (!(c[r->n_chunks] = calloc(DG_IMG_CHUNK, sizeof(dg_imgslot)))) return -1;
        r->n_chunks++;
    }
    int i = r->n++;
    dg_imgslot *s = imgreg_at(r, i);
    memset(s, 0, sizeof *s);
    strcpy(s->name, name);
    s->sheet = s->first = s->next = -1;
    uint32_t m = (uint32_t)r->hcap - 1, k = name_hash(name) & m;
    while (r->hash[k] >= 0) k = (k + 1) & m;
    r->hash[k] = i;
    return i;
}

void imgreg_link(dg_imgreg *r, int frame, int sheet, int x, int y, int w, int h) {
    dg_imgslot *f = imgreg_at(r, frame), *s = imgreg_at(r, sheet);
    if (f->sheet != sheet) {  // nur einmal in die Liste des Blatts
        f->sheet = sheet;
        f->next = s->first;
        s->first = frame;
    }
    f->rx = x; f->ry = y; f->rw = w; f->rh = h;
    f->missing = f->hushed = false;
}

void imgreg_free(dg_imgreg *r) {
    for (int i = 0; i < r->n; i++) gfx_free_image(&imgreg_at(r, i)->img);
    for (int c = 0; c < r->n_chunks; c++) free(r->chunks[c]);
    free(r->chunks);
    free(r->hash);
    memset(r, 0, sizeof *r);
}

size_t imgreg_bytes(const dg_imgreg *r, int *loaded) {
    size_t b = 0;
    int n = 0;
    for (int i = 0; i < r->n; i++) {
        const dg_imgslot *s = slot_c(r, i);
        if (s->img.px) { b += (size_t)s->img.w * s->img.h * 4; n++; }
    }
    if (loaded) *loaded = n;
    return b;
}

bool img_cut(const dg_image *src, int x, int y, int w, int h, dg_image *out) {
    if (w <= 0 || h <= 0 || w > 8192 || h > 8192) return false;
    uint32_t *px = calloc((size_t)w * h, 4);  // außerhalb des Blatts: durchsichtig
    if (!px) return false;
    for (int j = 0; j < h; j++) {
        int sy = y + j;
        if (sy < 0 || sy >= src->h) continue;
        int x0 = x < 0 ? -x : 0, x1 = x + w > src->w ? src->w - x : w;
        if (x1 > x0) memcpy(px + (size_t)j * w + x0, src->px + (size_t)sy * src->w + x + x0, (size_t)(x1 - x0) * 4);
    }
    out->w = w; out->h = h; out->px = px;
    return true;
}

bool img_png_size(const char *path, int *w, int *h) {
    FILE *f = fopen(path, "rb");
    if (!f) return false;
    unsigned char b[24];
    size_t n = fread(b, 1, sizeof b, f);
    fclose(f);
    static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
    if (n < 24 || memcmp(b, sig, 8) != 0 || memcmp(b + 12, "IHDR", 4) != 0) return false;
    *w = (int)((uint32_t)b[16] << 24 | (uint32_t)b[17] << 16 | (uint32_t)b[18] << 8 | b[19]);
    *h = (int)((uint32_t)b[20] << 24 | (uint32_t)b[21] << 16 | (uint32_t)b[22] << 8 | b[23]);
    return *w > 0 && *h > 0;
}
