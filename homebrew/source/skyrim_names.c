#include "skyrim_names.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SW_PART1_STEM 59  // longueur du nom d'un .sav0 sans son extension

static bool all_digits(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!isdigit((unsigned char)s[i]))
            return false;
    return n > 0;
}

static bool all_hex(const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!isxdigit((unsigned char)s[i]))
            return false;
    return n > 0;
}

// "Save12" / "Autosave2" / "Quicksave0"
static bool kind_ok(const char *s, size_t n)
{
    static const char *kinds[] = {"Autosave", "Quicksave", "Save"};
    for (int i = 0; i < 3; i++) {
        size_t kl = strlen(kinds[i]);
        if (n > kl && strncmp(s, kinds[i], kl) == 0 && all_digits(s + kl, n - kl))
            return true;
    }
    return false;
}

static bool build_canon(const char *kind, size_t kind_len, const char *id, const char *hexname, size_t hex_len,
                        const char *stamp, const char *lvl, size_t lvl_len, char *out, size_t out_len)
{
    int n = snprintf(out, out_len, "%.*s_%.8s_0_%.*s_%.14s_%.*s.ess", (int)kind_len, kind, id, (int)hex_len, hexname,
                     stamp, (int)lvl_len, lvl);
    return n > 0 && (size_t)n < out_len;
}

bool sky_canon_from_pc(const char *name, char *out, size_t out_len)
{
    // Découpage par '_' : kind, ID, 0, nom hexa, lieu (peut contenir '_'), temps, date, niveau, "1.ess"
    const char *tok[24];
    size_t len[24];
    int n = 0;
    const char *p = name;
    while (n < 24) {
        const char *u = strchr(p, '_');
        tok[n] = p;
        len[n] = u ? (size_t)(u - p) : strlen(p);
        n++;
        if (!u)
            break;
        p = u + 1;
    }
    if (n < 9 || n >= 24 || strcmp(tok[n - 1], "1.ess") != 0)
        return false;
    if (!kind_ok(tok[0], len[0]) || len[1] != 8 || !all_hex(tok[1], 8) || len[2] != 1 || tok[2][0] != '0' ||
        !all_hex(tok[3], len[3]) || (len[3] & 1))
        return false;
    if (len[n - 3] != 14 || !all_digits(tok[n - 3], 14) || len[n - 4] != 6 || !all_digits(tok[n - 4], 6) ||
        !all_digits(tok[n - 2], len[n - 2]))
        return false;
    char stamp[15];
    memcpy(stamp, tok[n - 3], 14);
    stamp[14] = '\0';
    return build_canon(tok[0], len[0], tok[1], tok[3], len[3], stamp, tok[n - 2], len[n - 2], out, out_len);
}

bool sky_canon_from_switch(const char *sav0, const char *sav1, char *out, size_t out_len)
{
    size_t l0 = strlen(sav0);
    if (l0 < 21 || strcmp(sav0 + l0 - 5, ".sav0") != 0 || !all_digits(sav0, 14) || sav0[14] != '_')
        return false;
    char stamp[15];
    memcpy(stamp, sav0, 14);
    stamp[14] = '\0';

    // Corps du nom = fin du .sav0 + fin du .sav1 (après "<date>_")
    char body[256];
    size_t b = (l0 - 5) - 15;
    if (b >= sizeof(body))
        return false;
    memcpy(body, sav0 + 15, b);
    body[b] = '\0';
    if (sav1) {
        size_t l1 = strlen(sav1);
        if (l1 < 20 || strcmp(sav1 + l1 - 5, ".sav1") != 0 || strncmp(sav1, stamp, 14) != 0 || sav1[14] != '_')
            return false;
        size_t extra = (l1 - 5) - 15;
        if (b + extra >= sizeof(body))
            return false;
        memcpy(body + b, sav1 + 15, extra);
        body[b + extra] = '\0';
    }

    // kind+N _ ID _ 0 _ nom hexa _ lieu hexa _ hh.mm.ss _ niveau _ 1
    const char *tok[10];
    size_t len[10];
    int n = 0;
    const char *p = body;
    while (n < 10) {
        const char *u = strchr(p, '_');
        tok[n] = p;
        len[n] = u ? (size_t)(u - p) : strlen(p);
        n++;
        if (!u)
            break;
        p = u + 1;
    }
    if (n != 8 || !kind_ok(tok[0], len[0]) || len[1] != 8 || !all_hex(tok[1], 8) || len[2] != 1 || tok[2][0] != '0' ||
        !all_hex(tok[3], len[3]) || (len[3] & 1) || !all_hex(tok[4], len[4]) || (len[4] & 1) ||
        !all_digits(tok[6], len[6]) || len[7] != 1 || tok[7][0] != '1')
        return false;
    return build_canon(tok[0], len[0], tok[1], tok[3], len[3], stamp, tok[6], len[6], out, out_len);
}

// Découpe un nom canonique : champs [0]=type+N [1]=ID [2]=0 [3]=nom hexa [4]=date [5]=niveau.ess
static bool split_canon(const char *canon, const char *tok[6], size_t len[6])
{
    const char *p = canon;
    for (int i = 0; i < 6; i++) {
        const char *u = i < 5 ? strchr(p, '_') : strchr(p, '.');
        if (!u)
            return false;
        tok[i] = p;
        len[i] = (size_t)(u - p);
        p = u + 1;
    }
    return true;
}

bool sky_canon_stamp(const char *canon, char out[15])
{
    const char *tok[6];
    size_t len[6];
    if (!split_canon(canon, tok, len) || len[4] != 14)
        return false;
    memcpy(out, tok[4], 14);
    out[14] = '\0';
    return true;
}

static void unhex(const char *s, size_t n, char *out, size_t out_len)
{
    size_t o = 0;
    for (size_t i = 0; i + 1 < n && o + 1 < out_len; i += 2) {
        char b[3] = {s[i], s[i + 1], 0};
        unsigned char c = (unsigned char)strtoul(b, NULL, 16);
        out[o++] = c >= 32 ? (char)c : '?';
    }
    out[o] = '\0';
}

void sky_label(const char *canon, char *out, size_t out_len)
{
    const char *tok[6];
    size_t len[6];
    if (!split_canon(canon, tok, len) || len[4] != 14) {
        snprintf(out, out_len, "%s", canon);
        return;
    }
    char name[40];
    unhex(tok[3], len[3], name, sizeof(name));
    const char *s = tok[4];
    snprintf(out, out_len, "%s - %.*s - lvl %.*s - %.4s-%.2s-%.2s %.2s:%.2s", name, (int)len[0], tok[0], (int)len[5],
             tok[5], s, s + 4, s + 6, s + 8, s + 10);
}

bool sky_pc_name(const char *canon, char *out, size_t out_len)
{
    const char *tok[6];
    size_t len[6];
    if (!split_canon(canon, tok, len))
        return false;
    int n = snprintf(out, out_len, "%.*s_%.*s_0_%.*s_Tamriel_000000_%.*s_%.*s_1.ess", (int)len[0], tok[0], (int)len[1],
                     tok[1], (int)len[3], tok[3], (int)len[4], tok[4], (int)len[5], tok[5]);
    return n > 0 && (size_t)n < out_len;
}

bool sky_read_header(const uint8_t *data, size_t len, char *loc, size_t loc_len, char *play, size_t play_len)
{
    // "TESV_SAVEGAME" | taille d'en-tête (4) | version (4) | n° de sauvegarde (4) |
    // nom (u16 + texte) | niveau (4) | lieu (u16 + texte) | temps de jeu (u16 + texte)
    loc[0] = '\0';
    play[0] = '\0';
    if (len < 64 || memcmp(data, "TESV_SAVEGAME", 13) != 0)
        return false;
    size_t p = 13 + 4 + 4 + 4;
    for (int field = 0; field < 3; field++) {
        if (p + 2 > len)
            return false;
        size_t n = data[p] | (data[p + 1] << 8);
        p += 2;
        if (p + n > len)
            return false;
        if (field == 1 && n < loc_len) {
            memcpy(loc, data + p, n);
            loc[n] = '\0';
        }
        if (field == 2 && n < play_len) {
            memcpy(play, data + p, n);
            play[n] = '\0';
        }
        p += n;
        if (field == 0)
            p += 4;  // niveau
    }
    return true;
}

bool sky_switch_names(const char *canon, const char *loc, const char *play, char *sav0, char *sav1, size_t len)
{
    const char *tok[6];
    size_t tl[6];
    if (!split_canon(canon, tok, tl) || tl[4] != 14)
        return false;
    int h = 0, m = 0, s = 0;
    if (sscanf(play, "%d.%d.%d", &h, &m, &s) != 3)
        return false;

    char hexloc[2 * 64 + 1];
    size_t ll = strlen(loc);
    if (ll == 0 || ll > 64)
        return false;
    for (size_t i = 0; i < ll; i++)
        sprintf(hexloc + 2 * i, "%02X", (unsigned char)loc[i]);

    char body[256];
    int n = snprintf(body, sizeof(body), "%.*s_%.*s_0_%.*s_%s_%02d.%02d.%02d_%.*s_1", (int)tl[0], tok[0], (int)tl[1],
                     tok[1], (int)tl[3], tok[3], hexloc, h, m, s, (int)tl[5], tok[5]);
    if (n <= 0 || (size_t)n >= sizeof(body))
        return false;

    char stamp[15];
    memcpy(stamp, tok[4], 14);
    stamp[14] = '\0';
    size_t first = SW_PART1_STEM - 15;  // 44 caractères du corps dans le .sav0
    if ((size_t)n <= first) {
        return snprintf(sav0, len, "%s_%s.sav0", stamp, body) < (int)len && (sav1[0] = '\0', true);
    }
    int a = snprintf(sav0, len, "%s_%.*s.sav0", stamp, (int)first, body);
    int b = snprintf(sav1, len, "%s_%s.sav1", stamp, body + first);
    return a > 0 && b > 0 && (size_t)a < len && (size_t)b < len;
}
