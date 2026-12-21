#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <switch.h>

#include "fsutil.h"
#include "log.h"
#include "ori_convert.h"
#include "skyrim_names.h"
#include "sync.h"

#define DATA_DIR "sdmc:/switch/savesync"
#define STATE_DIR DATA_DIR "/state"
#define BACKUP_DIR DATA_DIR "/backups"
#define HISTORY_FILE DATA_DIR "/history.txt"
#define SAVE_DEVICE "save"
#define MAX_CLOUD_FILES 512
#define MAX_SWITCH_FILES 256
#define DEV_PATH_MAX (FS_MAX_PATH + 16)  // chemin relatif + préfixe "save:/"

static CloudFile s_cloud[MAX_CLOUD_FILES];
static char s_switch_files[MAX_SWITCH_FILES][FS_MAX_PATH];
static int s_nswitch_files;

static void sha_hex(const void *data, size_t len, char out[41])
{
    uint8_t sha[SHA1_HASH_SIZE];
    sha1CalculateHash(sha, data, len);
    for (int i = 0; i < SHA1_HASH_SIZE; i++)
        sprintf(out + 2 * i, "%02x", sha[i]);
}

static void free_side(SyncSide *side)
{
    for (int i = 0; i < side->nfiles; i++) {
        free(side->files[i].data);
        free(side->files[i].real);
        free(side->files[i].real2);
    }
    memset(side, 0, sizeof(*side));
}

// Deux fichiers d'une même save sont identifiés par leur ligne map et leur chemin relatif
static bool same_file(const SyncFile *a, const SyncFile *b)
{
    return a->map == b->map && strcmp(a->rel, b->rel) == 0;
}

static int compare_files(const void *a, const void *b)
{
    const SyncFile *x = a, *y = b;
    int c = strcmp(x->map->sw, y->map->sw);
    return c ? c : strcmp(x->rel, y->rel);
}

// Empreinte d'une save : celle du fichier seul (compatible avec les états déjà enregistrés),
// ou pour un dossier, celle de la liste triée "chemin + empreinte" de ses fichiers
static void finish_side(SyncSide *side, bool group)
{
    side->exists = side->nfiles > 0;
    side->total_len = 0;
    side->mtime = 0;
    if (!side->exists)
        return;
    qsort(side->files, side->nfiles, sizeof(SyncFile), compare_files);
    for (int i = 0; i < side->nfiles; i++) {
        side->total_len += side->files[i].len;
        if (side->files[i].mtime > side->mtime)
            side->mtime = side->files[i].mtime;
    }
    if (!group) {
        strcpy(side->sha, side->files[0].sha);
        return;
    }
    Sha1Context ctx;
    sha1ContextCreate(&ctx);
    for (int i = 0; i < side->nfiles; i++) {
        sha1ContextUpdate(&ctx, side->files[i].map->sw, strlen(side->files[i].map->sw) + 1);
        sha1ContextUpdate(&ctx, side->files[i].rel, strlen(side->files[i].rel) + 1);
        sha1ContextUpdate(&ctx, side->files[i].sha, 40);
    }
    uint8_t sha[SHA1_HASH_SIZE];
    sha1ContextGetHash(&ctx, sha);
    for (int i = 0; i < SHA1_HASH_SIZE; i++)
        sprintf(side->sha + 2 * i, "%02x", sha[i]);
}

static SyncFile *add_file(SyncSide *side, const ProfileMap *map, const char *rel)
{
    if (side->nfiles >= SYNC_MAX_FILES)
        return NULL;
    SyncFile *f = &side->files[side->nfiles++];
    memset(f, 0, sizeof(*f));
    f->map = map;
    fsutil_copy_str(f->rel, sizeof(f->rel), rel);
    return f;
}

// ------------------------------------------------------------------ Skyrim : noms de fichiers

// Skyrim garde beaucoup de saves de plusieurs Mo : seules les plus récentes sont traitées
#define SKY_KEEP 6
#define SKY_SW_DIR "Saves/"  // dossier des saves dans la save Switch (le reste : Settings, AmiiboUsage)

static char s_sky_virtual[MAX_SWITCH_FILES][SKY_CANON_MAX];  // nom canonique du .sav0 ("" = ignoré)
static int s_sky_sav1[MAX_SWITCH_FILES];                      // index du .sav1 associé, ou -1
static char s_sky_cutoff[15];                                 // date de la plus ancienne save traitée

static const char *base_name(const char *path)
{
    const char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static int compare_stamps_desc(const void *a, const void *b)
{
    return strcmp((const char *)b, (const char *)a);
}

// Nomme chaque save de la Switch (par son .sav0) et retient la date limite des plus récentes
static void sky_prepare(int ncloud)
{
    static char stamps[MAX_CLOUD_FILES + MAX_SWITCH_FILES][15];
    int n = 0;
    char canon[SKY_CANON_MAX];

    for (int i = 0; i < s_nswitch_files; i++) {
        s_sky_virtual[i][0] = '\0';
        s_sky_sav1[i] = -1;
        const char *path = s_switch_files[i];
        size_t len = strlen(path);
        if (len < 5 || strcmp(path + len - 5, ".sav0") != 0 || strncmp(path, SKY_SW_DIR, 6) != 0 ||
            strchr(path + 6, '/'))
            continue;
        const char *name = path + 6;
        for (int j = 0; j < s_nswitch_files; j++) {
            size_t lj = strlen(s_switch_files[j]);
            if (lj > 11 && strcmp(s_switch_files[j] + lj - 5, ".sav1") == 0 &&
                strncmp(s_switch_files[j], SKY_SW_DIR, 6) == 0 && strncmp(s_switch_files[j] + 6, name, 15) == 0)
                s_sky_sav1[i] = j;
        }
        if (sky_canon_from_switch(name, s_sky_sav1[i] >= 0 ? s_switch_files[s_sky_sav1[i]] + 6 : NULL, canon,
                                  sizeof(canon))) {
            snprintf(s_sky_virtual[i], SKY_CANON_MAX, "%s", canon);
            if (n < (int)(sizeof(stamps) / sizeof(stamps[0])) && sky_canon_stamp(canon, stamps[n]))
                n++;
        }
    }
    for (int c = 0; c < ncloud; c++)
        if (sky_canon_from_pc(base_name(s_cloud[c].filename), canon, sizeof(canon)) &&
            n < (int)(sizeof(stamps) / sizeof(stamps[0])) && sky_canon_stamp(canon, stamps[n]))
            n++;

    qsort(stamps, n, 15, compare_stamps_desc);
    int distinct = 0;
    s_sky_cutoff[0] = '\0';
    for (int i = 0; i < n; i++)
        if (i == 0 || strcmp(stamps[i], stamps[i - 1]) != 0) {
            distinct++;
            if (distinct == SKY_KEEP) {
                strcpy(s_sky_cutoff, stamps[i]);
                break;
            }
        }
}

static bool sky_recent(const char *canon)
{
    char stamp[15];
    return sky_canon_stamp(canon, stamp) && strcmp(stamp, s_sky_cutoff) >= 0;
}

// Chemin Steam Cloud d'un fichier, tel que les motifs le voient : le nom canonique remplace le
// nom PC. NULL si ce n'est pas une save (ou si elle est trop ancienne).
static const char *sky_cloud_text(int c, char *buf, size_t len)
{
    const char *fn = s_cloud[c].filename;
    const char *base = base_name(fn);
    char canon[SKY_CANON_MAX];
    if (!sky_canon_from_pc(base, canon, sizeof(canon)) || !sky_recent(canon))
        return NULL;
    snprintf(buf, len, "%.*s%s", (int)(base - fn), fn, canon);
    return buf;
}

// Noms Switch (.sav0 / .sav1) à écrire pour cette save, d'après son contenu
static bool sky_switch_target(const SyncPlan *plan, const SyncItem *item, const SyncFile *df, char *n0, char *n1,
                              size_t len)
{
    char canon[SKY_CANON_MAX], loc[64], play[16];
    (void)plan;
    char t0[FS_MAX_PATH], t1[FS_MAX_PATH];
    t1[0] = '\0';
    if (!pattern_expand(df->map->sw, &item->match, df->rel, canon, sizeof(canon)) ||
        !sky_read_header(df->data, df->len, loc, sizeof(loc), play, sizeof(play)) ||
        !sky_switch_names(canon, loc, play, t0, t1, sizeof(t0)))
        return false;
    snprintf(n0, len, SKY_SW_DIR "%s", t0);
    if (t1[0])
        snprintf(n1, len, SKY_SW_DIR "%s", t1);
    else
        n1[0] = '\0';
    return true;
}

// Nom Steam Cloud à écrire : celui de la save Steam existante, sinon un nom PC fabriqué
static bool sky_cloud_target(const SyncItem *item, const SyncFile *df, char *out, size_t len)
{
    for (int i = 0; i < item->st.nfiles; i++)
        if (item->st.files[i].real) {
            snprintf(out, len, "%s", item->st.files[i].real);
            return true;
        }
    char virt[FS_MAX_PATH], pc[SKY_CANON_MAX + 32];
    if (!pattern_expand(df->map->steam, &item->match, df->rel, virt, sizeof(virt)))
        return false;
    const char *base = base_name(virt);
    if (!sky_pc_name(base, pc, sizeof(pc)))
        return false;
    snprintf(out, len, "%.*s%s", (int)(base - virt), virt, pc);
    return true;
}

// ------------------------------------------------------------------ état de la dernière synchro

// Une ligne par save : "<clé>\t<sha Switch>\t<sha Steam>". La clé est le nom cloud du fichier,
// ou le dossier cloud pour une save en plusieurs fichiers.
static void load_state(const GameProfile *profile, SyncItem *item)
{
    char path[128];
    snprintf(path, sizeof(path), STATE_DIR "/%u.txt", profile->appid);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        char *tab1 = strchr(line, '\t');
        char *tab2 = tab1 ? strchr(tab1 + 1, '\t') : NULL;
        if (!tab2)
            continue;
        *tab1 = *tab2 = '\0';
        if (strcmp(line, item->state_key) == 0 && strlen(tab1 + 1) == 40 && strlen(tab2 + 1) == 40) {
            strcpy(item->last_sw, tab1 + 1);
            strcpy(item->last_st, tab2 + 1);
            item->has_state = true;
        }
    }
    fclose(f);
}

// ------------------------------------------------------------------ lecture

static bool read_switch_file(const char *rel_path, SyncFile *out)
{
    char path[DEV_PATH_MAX];
    snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", rel_path);
    FILE *f = fopen(path, "rb");
    if (!f)
        return false;
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    out->data = malloc(len + 1);
    bool ok = out->data && fread(out->data, 1, len, f) == (size_t)len;
    fclose(f);
    if (!ok) {
        free(out->data);
        out->data = NULL;
        return false;
    }
    out->data[len] = '\0';
    out->len = len;
    sha_hex(out->data, len, out->sha);

    // La date n'est pas toujours disponible dans une save Switch
    FsFileSystem *fs = fsdevGetDeviceFileSystem(SAVE_DEVICE);
    char fs_path[DEV_PATH_MAX];
    snprintf(fs_path, sizeof(fs_path), "/%s", rel_path);
    FsTimeStampRaw ts;
    if (fs && R_SUCCEEDED(fsFsGetFileTimeStampRaw(fs, fs_path, &ts)) && ts.is_valid)
        out->mtime = ts.modified;
    return true;
}

// Liste récursive des fichiers de la save montée (chemins relatifs)
static void scan_switch(const char *dir_rel)
{
    char path[DEV_PATH_MAX];
    snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", dir_rel);
    DIR *dir = opendir(path);
    if (!dir)
        return;
    struct dirent *ent;
    while ((ent = readdir(dir)) && s_nswitch_files < MAX_SWITCH_FILES) {
        char rel[DEV_PATH_MAX], full[DEV_PATH_MAX + 16];
        snprintf(rel, sizeof(rel), "%s%s%s", dir_rel, dir_rel[0] ? "/" : "", ent->d_name);
        snprintf(full, sizeof(full), SAVE_DEVICE ":/%s", rel);
        struct stat st;
        if (stat(full, &st) != 0)
            continue;
        if (strlen(rel) >= FS_MAX_PATH)
            continue;
        if (S_ISDIR(st.st_mode))
            scan_switch(rel);
        else
            fsutil_copy_str(s_switch_files[s_nswitch_files++], FS_MAX_PATH, rel);
    }
    closedir(dir);
}

// ------------------------------------------------------------------ Hollow Knight

static void hk_side_info(SyncSide *side)
{
    if (side->nfiles != 1)
        return;
    SyncFile *f = &side->files[0];
    if (hk_is_pc(f->data, f->len)) {
        char *json;
        size_t json_len;
        if (hk_pc_to_json(f->data, f->len, &json, &json_len)) {
            side->has_info = hk_info(json, &side->info);
            free(json);
        }
    } else {
        side->has_info = hk_info((const char *)f->data, &side->info);
    }
}

// Détails de partie affichés (temps de jeu, progression), selon le jeu
static void side_info(const GameProfile *profile, SyncSide *side)
{
    if (profile->converter == CONV_HOLLOW_KNIGHT)
        hk_side_info(side);
    else if (profile->converter == CONV_ORI && side->nfiles == 1)
        side->has_info = ori_info(side->files[0].data, side->files[0].len, &side->info);
}

// Version à écrire dans une save destinée à la Switch : celle d'une save Switch existante,
// sinon la version du jeu sans suffixe (le jeu s'annonce "1.4.3.2b" mais écrit "1.4.3.2").
static void hk_target_version(const SyncPlan *plan, char *out, size_t len)
{
    for (int i = 0; i < plan->nitems; i++)
        if (plan->items[i].sw.has_info) {
            snprintf(out, len, "%s", plan->items[i].sw.info.version);
            return;
        }
    snprintf(out, len, "%.*s", (int)strspn(plan->switch_version, "0123456789."), plan->switch_version);
}

// Contenu d'un fichier converti pour l'autre côté. *out alloué (à libérer).
static bool convert_file(const SyncPlan *plan, const SyncFile *src, SyncDirection dir, uint8_t **out, size_t *len)
{
    if (plan->profile->converter == CONV_HOLLOW_KNIGHT) {
        if (dir == APPLY_TO_SWITCH) {
            char *json, *converted = NULL;
            size_t json_len, converted_len;
            if (!hk_pc_to_json(src->data, src->len, &json, &json_len))
                return false;
            bool ok = hk_json_for_switch(json, json_len, plan->target_version, &converted, &converted_len);
            free(json);
            *out = (uint8_t *)converted;
            *len = converted_len;
            return ok;
        }
        // Vers Steam : la version de la save est conservée, le jeu PC migre lui-même les saves plus anciennes
        if (!hk_is_pc(src->data, src->len))
            return hk_json_to_pc((const char *)src->data, src->len, out, len);
    }
    if (plan->profile->converter == CONV_ORI)
        return ori_convert(src->data, src->len, dir == APPLY_TO_SWITCH, out, len);
    if (plan->profile->converter == CONV_TRANSFORM)
        return transform_apply(&plan->profile->transform, src->data, src->len, dir == APPLY_TO_SWITCH, out, len);
    *out = malloc(src->len ? src->len : 1);
    if (!*out)
        return false;
    memcpy(*out, src->data, src->len);
    *len = src->len;
    return true;
}

static bool same_bytes(const uint8_t *a, size_t a_len, const uint8_t *b, size_t b_len)
{
    return a_len == b_len && memcmp(a, b, a_len) == 0;
}

// Un fichier Steam et son équivalent Switch ont-ils le même contenu ? Comparé dans les deux
// sens : une recompression (zlib) ne redonne pas forcément les mêmes octets, et retirer un
// remplissage (pad) peut aussi retirer des zéros qui faisaient partie du fichier PC
static bool transform_same(const Transform *t, const SyncFile *st, const SyncFile *sw)
{
    uint8_t *conv;
    size_t len;
    bool same = false;
    if (transform_apply(t, sw->data, sw->len, false, &conv, &len)) {
        same = same_bytes(conv, len, st->data, st->len);
        free(conv);
    }
    if (!same && transform_apply(t, st->data, st->len, true, &conv, &len)) {
        same = same_bytes(conv, len, sw->data, sw->len);
        free(conv);
    }
    return same;
}

// Saves converties fichier par fichier : mêmes fichiers des deux côtés, de contenu équivalent
static bool transform_equivalent(const SyncPlan *plan, const SyncItem *item)
{
    if (item->st.nfiles != item->sw.nfiles)
        return false;
    for (int i = 0; i < item->st.nfiles; i++) {
        const SyncFile *sw = NULL;
        for (int j = 0; j < item->sw.nfiles && !sw; j++)
            if (same_file(&item->st.files[i], &item->sw.files[j]))
                sw = &item->sw.files[j];
        if (!sw || !transform_same(&plan->profile->transform, &item->st.files[i], sw))
            return false;
    }
    return true;
}

// La save Steam, une fois convertie pour la Switch, est-elle identique à la save Switch ?
static bool equivalent(const SyncPlan *plan, const SyncItem *item)
{
    if (!item->sw.exists || !item->st.exists)
        return false;
    if (plan->profile->converter == CONV_NONE || plan->profile->converter == CONV_SKYRIM)
        return strcmp(item->sw.sha, item->st.sha) == 0;
    if (plan->profile->converter == CONV_TRANSFORM)
        return transform_equivalent(plan, item);
    uint8_t *converted;
    size_t len;
    if (!convert_file(plan, &item->st.files[0], APPLY_TO_SWITCH, &converted, &len))
        return false;
    bool same = len == item->sw.files[0].len && memcmp(converted, item->sw.files[0].data, len) == 0;
    free(converted);
    return same;
}

// ------------------------------------------------------------------ décision

static void decide(SyncItem *item, bool same)
{
    bool sw = item->sw.exists, st = item->st.exists;

    if (sw && st && same) {
        item->status = SYNC_EQUAL;
        item->reason = STR_REASON_IDENTICAL;
        return;
    }
    if (!item->has_state) {
        if (sw && !st) {
            item->status = SYNC_TO_STEAM;
            item->reason = STR_REASON_ONLY_SWITCH;
        } else if (st && !sw) {
            item->status = SYNC_TO_SWITCH;
            item->reason = STR_REASON_ONLY_STEAM;
        } else {
            item->status = SYNC_CONFLICT;
            item->reason = STR_REASON_FIRST_SYNC;
        }
        return;
    }

    // Déjà synchronisé : qui a changé depuis ?
    bool sw_changed = !sw || strcmp(item->sw.sha, item->last_sw) != 0;
    bool st_changed = !st || strcmp(item->st.sha, item->last_st) != 0;
    if (!sw_changed && !st_changed) {
        item->status = SYNC_EQUAL;
        item->reason = STR_REASON_UNCHANGED;
    } else if (sw_changed && !st_changed && sw) {
        item->status = SYNC_TO_STEAM;
        item->reason = STR_REASON_CHANGED_SWITCH;
    } else if (st_changed && !sw_changed && st) {
        item->status = SYNC_TO_SWITCH;
        item->reason = STR_REASON_CHANGED_STEAM;
    } else {
        item->status = SYNC_CONFLICT;
        item->reason = !sw || !st ? STR_REASON_DISAPPEARED : STR_REASON_CHANGED_BOTH;
    }
}

// ------------------------------------------------------------------ plan

static bool same_caps(const PatternMatch *a, const PatternMatch *b)
{
    if (a->ncaps != b->ncaps)
        return false;
    for (int i = 0; i < a->ncaps; i++)
        if (strcmp(a->caps[i], b->caps[i]) != 0)
            return false;
    return true;
}

// Retrouve (ou crée) la save correspondant à ces jokers pour cette ligne map
static SyncItem *item_for(SyncPlan *plan, const ProfileMap *map, const PatternMatch *m)
{
    for (int i = 0; i < plan->nitems; i++)
        if ((plan->profile->combine || plan->items[i].map == map) && same_caps(&plan->items[i].match, m))
            return &plan->items[i];
    if (plan->nitems >= SYNC_MAX_ITEMS)
        return NULL;

    SyncItem *item = &plan->items[plan->nitems++];
    memset(item, 0, sizeof(*item));
    item->map = map;
    item->multi = map->group || plan->profile->combine;
    item->match = *m;
    item->match.rest[0] = '\0';

    // Libellé : numéro d'emplacement si le motif en a un, sinon le premier nom capturé
    for (int i = 0; i < m->ncaps; i++)
        if (m->kinds[i] == '#') {
            snprintf(item->label, sizeof(item->label), "%d", atoi(m->caps[i]) + map->slot_offset);
            item->numbered = true;
            break;
        }
    if (!item->numbered)
        fsutil_copy_str(item->label, sizeof(item->label), m->ncaps ? m->caps[0] : map->sw);
    if (plan->profile->converter == CONV_SKYRIM && m->ncaps)
        sky_label(m->caps[0], item->label, sizeof(item->label));
    return item;
}

static int compare_items(const void *a, const void *b)
{
    const SyncItem *x = a, *y = b;
    if (x->map != y->map)
        return x->map < y->map ? -1 : 1;
    char sx[15], sy[15];
    if (x->match.ncaps && y->match.ncaps && sky_canon_stamp(x->match.caps[0], sx) &&
        sky_canon_stamp(y->match.caps[0], sy))
        return strcmp(sy, sx);  // Skyrim : la plus récente d'abord
    if (x->numbered && y->numbered)
        return atoi(x->label) - atoi(y->label);
    return strcmp(x->label, y->label);
}

bool sync_build_plan(SteamCM *cm, const GameProfile *profile, const SaveEntry *save, SyncPlan *plan)
{
    memset(plan, 0, sizeof(*plan));
    plan->error = STR_ERR_NONE;
    plan->profile = profile;
    plan->save = *save;
    saves_game_version(profile->title_id, plan->switch_version, sizeof(plan->switch_version));

    // Jeu absent du compte Steam : aucune synchro possible (et surtout pas d'envoi)
    if (cloud_owns_app(cm, profile->appid) == 0) {
        plan->error = STR_ERR_NOT_OWNED;
        log_printf("%s : pas sur ce compte Steam\n", profile->name);
        return false;
    }

    int ncloud = cloud_enumerate(cm, profile->appid, s_cloud, MAX_CLOUD_FILES);
    if (ncloud < 0) {
        plan->error = STR_ERR_CLOUD_LIST;
        log_printf("%s : liste Steam Cloud indisponible\n", profile->name);
        return false;
    }

    Result rc = saves_mount(save, SAVE_DEVICE);
    if (R_FAILED(rc)) {
        plan->error = STR_ERR_SAVE_LOCKED;
        log_printf("%s : save Switch inaccessible (0x%x)\n", profile->name, rc);
        return false;
    }
    s_nswitch_files = 0;
    scan_switch("");
    bool sky = profile->converter == CONV_SKYRIM;
    if (sky)
        sky_prepare(ncloud);

    bool ok = true;
    PatternMatch m;
    for (int k = 0; k < profile->nmaps; k++) {
        const ProfileMap *map = &profile->maps[k];

        // Côté Steam : fichiers cloud correspondant au motif
        for (int c = 0; c < ncloud; c++) {
            SyncItem *item;
            SyncFile *f;
            char vtext[FS_MAX_PATH];
            const char *text = sky ? sky_cloud_text(c, vtext, sizeof(vtext)) : s_cloud[c].filename;
            if (!text || !pattern_match(map->steam, text, &m) || !(item = item_for(plan, map, &m)) ||
                !(f = add_file(&item->st, map, m.rest)))
                continue;
            if (!item->match.var[0])  // variable {…} telle qu'écrite dans le cloud
                snprintf(item->match.var, sizeof(item->match.var), "%s", m.var);
            if (!item->match.root[0])  // racine "%…%" telle qu'écrite dans le cloud
                snprintf(item->match.root, sizeof(item->match.root), "%s", m.root);
            if (!cloud_download(cm, profile->appid, s_cloud[c].filename, &f->data, &f->len)) {
                log_printf("%s : telechargement impossible\n", s_cloud[c].filename);
                plan->error = STR_ERR_DOWNLOAD;
                item->st.nfiles--;
                ok = false;
                continue;
            }
            uint8_t *grown = realloc(f->data, f->len + 1);  // '\0' final
            if (grown) {
                f->data = grown;
                f->data[f->len] = '\0';
            }
            snprintf(f->sha, sizeof(f->sha), "%s", s_cloud[c].sha);
            f->mtime = s_cloud[c].timestamp;
            if (sky)
                f->real = strdup(s_cloud[c].filename);
        }

        // Côté Switch : fichiers de la save correspondant au motif
        for (int i = 0; i < s_nswitch_files; i++) {
            SyncItem *item;
            SyncFile *f;
            const char *text = sky ? s_sky_virtual[i] : s_switch_files[i];
            if (!text[0] || (sky && !sky_recent(text)) || !pattern_match(map->sw, text, &m) ||
                !(item = item_for(plan, map, &m)) || !(f = add_file(&item->sw, map, m.rest)))
                continue;
            if (!read_switch_file(s_switch_files[i], f)) {
                item->sw.nfiles--;
            } else if (sky) {
                f->real = strdup(s_switch_files[i]);
                f->real2 = s_sky_sav1[i] >= 0 ? strdup(s_switch_files[s_sky_sav1[i]]) : NULL;
            }
        }
    }
    saves_unmount(SAVE_DEVICE);

    for (int i = 0; i < plan->nitems; i++) {
        SyncItem *item = &plan->items[i];
        // Save présente seulement sur la Switch : variable {…} reprise d'une autre save du jeu
        for (int j = 0; j < plan->nitems && !item->match.var[0]; j++)
            if (plan->items[j].map == item->map && plan->items[j].match.var[0])
                strcpy(item->match.var, plan->items[j].match.var);
        for (int j = 0; j < plan->nitems && !item->match.root[0]; j++)
            if (plan->items[j].map == item->map && plan->items[j].match.root[0])
                strcpy(item->match.root, plan->items[j].match.root);
        const ProfileMap *key_map = plan->profile->combine ? &profile->maps[0] : item->map;
        if (!pattern_expand(key_map->steam, &item->match, "", item->state_key, sizeof(item->state_key)))
            item->state_key[0] = '\0';
        finish_side(&item->sw, item->multi);
        finish_side(&item->st, item->multi);
        side_info(profile, &item->sw);
        side_info(profile, &item->st);
        load_state(profile, item);
    }
    qsort(plan->items, plan->nitems, sizeof(SyncItem), compare_items);

    // Décision, une fois tout lu (la version cible Hollow Knight en dépend)
    if (profile->converter == CONV_HOLLOW_KNIGHT)
        hk_target_version(plan, plan->target_version, sizeof(plan->target_version));
    for (int i = 0; i < plan->nitems; i++)
        decide(&plan->items[i], equivalent(plan, &plan->items[i]));
    return ok;
}

void sync_plan_free(SyncPlan *plan)
{
    for (int i = 0; i < plan->nitems; i++) {
        free_side(&plan->items[i].sw);
        free_side(&plan->items[i].st);
    }
    plan->nitems = 0;
}

// ------------------------------------------------------------------ application

// Mémorise les empreintes des deux côtés juste après une synchro réussie
static bool save_state(const GameProfile *profile, const char *key, const char *sw_sha, const char *st_sha)
{
    char path[128];
    snprintf(path, sizeof(path), STATE_DIR "/%u.txt", profile->appid);

    // Recopie les autres lignes, remplace celle de cette save
    char *content = NULL;
    size_t content_len = 0;
    FILE *f = fopen(path, "r");
    char line[512];
    size_t key_len = strlen(key);
    while (f && fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, key_len) == 0 && line[key_len] == '\t')
            continue;
        size_t n = strlen(line);
        char *grown = realloc(content, content_len + n + 1);
        if (!grown)
            break;
        content = grown;
        memcpy(content + content_len, line, n + 1);
        content_len += n;
    }
    if (f)
        fclose(f);

    fsutil_mkdirs_for(path);
    f = fopen(path, "w");
    bool ok = f != NULL;
    if (f) {
        if (content)
            fputs(content, f);
        fprintf(f, "%s\t%s\t%s\n", key, sw_sha, st_sha);
        ok = fclose(f) == 0;
    }
    free(content);
    return ok;
}

void sync_append_history(const char *line)
{
    FILE *f = fopen(HISTORY_FILE, "a");
    if (!f)
        return;
    char date[32];
    time_t now = time(NULL);
    strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", localtime(&now));
    fprintf(f, "%s  %s\n", date, line);
    fclose(f);
}

// Dossier de sauvegarde neuf : jamais partagé entre deux opérations, même dans la même seconde,
// pour qu'une sauvegarde ne puisse pas en écraser une autre
void sync_backup_dir(const GameProfile *profile, char *out, size_t len)
{
    char stamp[32];
    time_t now = time(NULL);
    strftime(stamp, sizeof(stamp), "%Y%m%d-%H%M%S", localtime(&now));
    struct stat st;
    snprintf(out, len, BACKUP_DIR "/%u/%s", profile->appid, stamp);
    for (int n = 2; stat(out, &st) == 0; n++)
        snprintf(out, len, BACKUP_DIR "/%u/%s-%d", profile->appid, stamp, n);
    char marker[160];
    snprintf(marker, sizeof(marker), "%s/.", out);
    fsutil_mkdirs_for(marker);  // réserve le dossier tout de suite
}

// Fichiers convertis à écrire de l'autre côté (même `rel` que la source)
static bool convert_side(const SyncPlan *plan, const SyncSide *src, SyncDirection dir, SyncSide *out)
{
    memset(out, 0, sizeof(*out));
    for (int i = 0; i < src->nfiles; i++) {
        SyncFile *f = add_file(out, src->files[i].map, src->files[i].rel);
        if (!f || !convert_file(plan, &src->files[i], dir, &f->data, &f->len)) {
            if (f)
                out->nfiles--;
            free_side(out);
            return false;
        }
        sha_hex(f->data, f->len, f->sha);
    }
    return true;
}

static bool apply_to_switch(SyncPlan *plan, SyncItem *item, SyncSide *data, const char *backup)
{
    Result rc = saves_mount(&plan->save, SAVE_DEVICE);
    if (R_FAILED(rc)) {
        log_printf("Save Switch inaccessible (0x%x). Le jeu est-il ouvert ?\n", rc);
        return false;
    }

    // 1. Sauvegarde de toute la save Switch actuelle
    char dst[FS_MAX_PATH];
    snprintf(dst, sizeof(dst), "%s/switch", backup);
    int copied = fsutil_copy_tree(SAVE_DEVICE ":/", dst);
    if (copied < 0) {
        log_printf("Sauvegarde de la save Switch impossible : rien n'est ecrit.\n");
        saves_unmount(SAVE_DEVICE);
        return false;
    }
    log_printf("  sauvegarde Switch : %d fichier(s) dans %s\n", copied, dst);

    // 2. Écriture des fichiers, validée seulement par le commit
    bool ok = true;
    char rel[FS_MAX_PATH], path[DEV_PATH_MAX];
    char sky0[FS_MAX_PATH], sky1[FS_MAX_PATH];
    bool sky = plan->profile->converter == CONV_SKYRIM;
    for (int i = 0; ok && i < data->nfiles; i++) {
        if (sky) {
            // Skyrim : le .sav0 contient la save, le .sav1 (vide) complète le nom
            sky1[0] = '\0';
            ok = sky_switch_target(plan, item, &data->files[i], sky0, sky1, sizeof(sky0));
            if (!ok) {
                log_printf("Skyrim : en-tete de save illisible, rien n'est ecrit.\n");
                break;
            }
            snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", sky0);
            ok = fsutil_write_verified(path, data->files[i].data, data->files[i].len);
            if (ok && sky1[0]) {
                snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", sky1);
                ok = fsutil_write_verified(path, "", 0);
            }
            // Ancien nom de la même save (le lieu ou le temps de jeu a changé) : retiré
            for (int j = 0; ok && j < item->sw.nfiles; j++) {
                const SyncFile *old = &item->sw.files[j];
                if (old->real && strcmp(old->real, sky0) != 0) {
                    snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", old->real);
                    remove(path);
                    if (old->real2 && strcmp(old->real2, sky1) != 0) {
                        snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", old->real2);
                        remove(path);
                    }
                }
            }
            free(data->files[i].real);
            free(data->files[i].real2);
            data->files[i].real = strdup(sky0);
            data->files[i].real2 = sky1[0] ? strdup(sky1) : NULL;
            continue;
        }
        ok = pattern_expand(data->files[i].map->sw, &item->match, data->files[i].rel, rel, sizeof(rel));
        snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", rel);
        ok = ok && fsutil_write_verified(path, data->files[i].data, data->files[i].len);
    }
    // Pour un dossier : les fichiers qui n'existent plus côté source sont retirés (ils sont sauvegardés)
    for (int i = 0; ok && item->multi && i < item->sw.nfiles; i++) {
        bool kept = false;
        for (int j = 0; j < data->nfiles && !kept; j++)
            kept = same_file(&item->sw.files[i], &data->files[j]);
        if (!kept &&
            pattern_expand(item->sw.files[i].map->sw, &item->match, item->sw.files[i].rel, rel, sizeof(rel))) {
            snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", rel);
            remove(path);
        }
    }
    if (ok) {
        rc = fsdevCommitDevice(SAVE_DEVICE);
        ok = R_SUCCEEDED(rc);
        if (!ok)
            log_printf("Commit de la save refuse (0x%x) : save inchangee.\n", rc);
    } else {
        log_printf("Ecriture dans la save impossible : save inchangee.\n");
    }
    saves_unmount(SAVE_DEVICE);
    if (!ok)
        return false;

    // 3. Relecture après remontage, pour vérifier ce qui a vraiment été enregistré
    SyncSide check = {0};
    ok = R_SUCCEEDED(saves_mount(&plan->save, SAVE_DEVICE));
    for (int i = 0; ok && i < data->nfiles; i++) {
        SyncFile *f = add_file(&check, data->files[i].map, data->files[i].rel);
        if (sky) {
            ok = f && data->files[i].real && read_switch_file(data->files[i].real, f) &&
                 strcmp(f->sha, data->files[i].sha) == 0;
            if (ok) {
                f->real = strdup(data->files[i].real);
                f->real2 = data->files[i].real2 ? strdup(data->files[i].real2) : NULL;
            }
            continue;
        }
        ok = f && pattern_expand(data->files[i].map->sw, &item->match, data->files[i].rel, rel, sizeof(rel)) &&
             read_switch_file(rel, f) && strcmp(f->sha, data->files[i].sha) == 0;
    }
    saves_unmount(SAVE_DEVICE);
    if (!ok) {
        log_printf("Verification apres ecriture : ECHEC (sauvegarde dans %s)\n", backup);
        free_side(&check);
        return false;
    }
    finish_side(&check, item->multi);
    free_side(&item->sw);
    item->sw = check;
    side_info(plan->profile, &item->sw);
    return true;
}

// Les noms des fichiers sauvegardés sont modifiés ('%' et ':' interdits sur la carte SD) :
// le nom cloud exact de chacun est noté dans steam/names.txt, pour pouvoir le restaurer
static bool backup_add_name(const char *backup, const char *file, const ProfileMap *map, const PatternMatch *match,
                            const char *rel, const char *real)
{
    char cloud[FS_MAX_PATH], path[160];
    if (real)
        snprintf(cloud, sizeof(cloud), "%s", real);
    else if (!pattern_expand(map->steam, match, rel, cloud, sizeof(cloud)))
        return false;
    snprintf(path, sizeof(path), "%s/steam/" BACKUP_NAMES, backup);
    FILE *f = fopen(path, "a");
    if (!f)
        return false;
    fprintf(f, "%s\t%s\n", file, cloud);
    return fclose(f) == 0;
}

static bool apply_to_steam(SteamCM *cm, SyncPlan *plan, SyncItem *item, SyncSide *data, const char *backup)
{
    uint32_t appid = plan->profile->appid;
    char name[FS_MAX_PATH];

    // 1. Sauvegarde des fichiers Steam actuels (déjà téléchargés et vérifiés pour le plan)
    for (int i = 0; i < item->st.nfiles; i++) {
        char dst[FS_MAX_PATH];
        if (item->st.files[i].real)
            snprintf(name, sizeof(name), "%s", item->st.files[i].real);
        else
            pattern_expand(item->st.files[i].map->steam, &item->match, item->st.files[i].rel, name, sizeof(name));
        for (char *p = name; *p; p++)
            if (*p == '%' || *p == ':')
                *p = '_';
        int n = snprintf(dst, sizeof(dst), "%s/steam/", backup);
        fsutil_copy_str(dst + n, sizeof(dst) - n, name);
        if (!fsutil_write_verified(dst, item->st.files[i].data, item->st.files[i].len) ||
            !backup_add_name(backup, dst + n, item->st.files[i].map, &item->match, item->st.files[i].rel,
                             item->st.files[i].real)) {
            log_printf("Sauvegarde du fichier Steam impossible : rien n'est envoye.\n");
            return false;
        }
    }
    log_printf("  sauvegarde Steam : %d fichier(s) dans %s/steam\n", item->st.nfiles, backup);

    // 2. Envoi de tous les fichiers dans un seul lot
    static char names[SYNC_MAX_FILES][FS_MAX_PATH];
    const char *list[SYNC_MAX_FILES];
    bool sky = plan->profile->converter == CONV_SKYRIM;
    for (int i = 0; i < data->nfiles; i++) {
        if (sky ? !sky_cloud_target(item, &data->files[i], names[i], sizeof(names[i]))
                : !pattern_expand(data->files[i].map->steam, &item->match, data->files[i].rel, names[i],
                                  sizeof(names[i])))
            return false;
        list[i] = names[i];
        if (sky) {
            free(data->files[i].real);
            data->files[i].real = strdup(names[i]);
        }
    }
    uint64_t batch;
    if (!cloud_begin_batch(cm, appid, list, data->nfiles, NULL, 0, &batch))
        return false;
    bool ok = true;
    for (int i = 0; ok && i < data->nfiles; i++)
        ok = cloud_upload(cm, appid, batch, list[i], data->files[i].data, data->files[i].len);
    cloud_complete_batch(cm, appid, batch, ok);
    if (!ok) {
        log_printf("Envoi refuse par Steam.\n");
        return false;
    }

    // 3. Vérification : le cloud doit annoncer le nouveau contenu de chaque fichier
    int n = cloud_enumerate(cm, appid, s_cloud, MAX_CLOUD_FILES);
    for (int i = 0; ok && i < data->nfiles; i++) {
        bool found = false;
        for (int c = 0; c < n && !found; c++)
            found = strcmp(s_cloud[c].filename, list[i]) == 0 && strcmp(s_cloud[c].sha, data->files[i].sha) == 0;
        ok = found;
    }
    if (!ok) {
        log_printf("Verification apres envoi : ECHEC (sauvegarde dans %s)\n", backup);
        return false;
    }

    // Le côté Steam contient maintenant ces fichiers, plus ceux du dossier qui n'existaient que
    // dans le cloud : rien n'y est jamais supprimé, ils font donc toujours partie de la save
    for (int i = 0; i < data->nfiles; i++)
        data->files[i].mtime = time(NULL);
    for (int i = 0; i < item->st.nfiles; i++) {
        bool replaced = false;
        for (int j = 0; j < data->nfiles && !replaced; j++)
            replaced = same_file(&item->st.files[i], &data->files[j]);
        if (!replaced && data->nfiles < SYNC_MAX_FILES) {
            data->files[data->nfiles++] = item->st.files[i];  // le fichier change de propriétaire
            item->st.files[i].data = NULL;
            item->st.files[i].real = NULL;
            item->st.files[i].real2 = NULL;
        }
    }
    free_side(&item->st);
    item->st = *data;
    memset(data, 0, sizeof(*data));
    finish_side(&item->st, item->multi);
    side_info(plan->profile, &item->st);
    return true;
}

bool sync_apply(SteamCM *cm, SyncPlan *plan, int index, SyncDirection dir)
{
    SyncItem *item = &plan->items[index];
    const SyncSide *src = dir == APPLY_TO_SWITCH ? &item->st : &item->sw;
    if (!src->exists) {
        log_printf("Rien a copier : la save source n'existe pas.\n");
        return false;
    }

    SyncSide data;
    if (!convert_side(plan, src, dir, &data)) {
        log_printf("Conversion impossible : rien n'est ecrit.\n");
        return false;
    }

    char backup[128];
    sync_backup_dir(plan->profile, backup, sizeof(backup));
    bool ok = dir == APPLY_TO_SWITCH ? apply_to_switch(plan, item, &data, backup)
                                     : apply_to_steam(cm, plan, item, &data, backup);
    free_side(&data);
    if (!ok)
        return false;

    // Les deux côtés sont maintenant équivalents : on mémorise leurs empreintes
    if (!save_state(plan->profile, item->state_key, item->sw.sha, item->st.sha))
        log_printf("Attention : etat de synchro non enregistre.\n");
    item->has_state = true;
    strcpy(item->last_sw, item->sw.sha);
    strcpy(item->last_st, item->st.sha);
    item->status = SYNC_EQUAL;
    item->reason = STR_REASON_JUST_SYNCED;

    char line[512];
    snprintf(line, sizeof(line), "%s / %s : %s (backup: %s)", plan->profile->name, item->label,
             dir == APPLY_TO_SWITCH ? "Steam -> Switch" : "Switch -> Steam", backup);
    sync_append_history(line);
    return true;
}

// ------------------------------------------------------------------ suppression

// Sauvegarde des fichiers Steam actuels (même format que pour une synchro, restaurable)
static bool backup_steam_files(const char *backup, const SyncItem *item)
{
    char name[FS_MAX_PATH], dst[FS_MAX_PATH];
    for (int i = 0; i < item->st.nfiles; i++) {
        const SyncFile *f = &item->st.files[i];
        if (f->real)
            snprintf(name, sizeof(name), "%s", f->real);
        else if (!pattern_expand(f->map->steam, &item->match, f->rel, name, sizeof(name)))
            return false;
        for (char *p = name; *p; p++)
            if (*p == '%' || *p == ':')
                *p = '_';
        int n = snprintf(dst, sizeof(dst), "%s/steam/", backup);
        fsutil_copy_str(dst + n, sizeof(dst) - n, name);
        if (!fsutil_write_verified(dst, f->data, f->len) ||
            !backup_add_name(backup, dst + n, f->map, &item->match, f->rel, f->real))
            return false;
    }
    return true;
}

static bool delete_from_steam(SteamCM *cm, SyncPlan *plan, SyncItem *item, const char *backup)
{
    uint32_t appid = plan->profile->appid;
    if (!backup_steam_files(backup, item)) {
        log_printf("Sauvegarde des fichiers Steam impossible : rien n'est supprime.\n");
        return false;
    }
    static char names[SYNC_MAX_FILES][FS_MAX_PATH];
    const char *list[SYNC_MAX_FILES];
    int n = 0;
    for (int i = 0; i < item->st.nfiles && n < SYNC_MAX_FILES; i++) {
        const SyncFile *f = &item->st.files[i];
        if (f->real)
            snprintf(names[n], sizeof(names[n]), "%s", f->real);
        else if (!pattern_expand(f->map->steam, &item->match, f->rel, names[n], sizeof(names[n])))
            return false;
        list[n] = names[n];
        n++;
    }
    uint64_t batch;
    if (!cloud_begin_batch(cm, appid, NULL, 0, list, n, &batch))
        return false;
    bool ok = true;
    for (int i = 0; ok && i < n; i++)
        ok = cloud_delete(cm, appid, batch, list[i]);
    cloud_complete_batch(cm, appid, batch, ok);
    if (!ok) {
        log_printf("Suppression refusee par Steam.\n");
        return false;
    }
    // Vérification : plus aucun de ces fichiers dans le cloud
    int total = cloud_enumerate(cm, appid, s_cloud, MAX_CLOUD_FILES);
    if (total < 0)
        return false;
    for (int i = 0; i < n; i++)
        for (int c = 0; c < total; c++)
            if (strcmp(s_cloud[c].filename, list[i]) == 0) {
                log_printf("Verification apres suppression : fichier encore present dans le cloud.\n");
                return false;
            }
    return true;
}

static bool delete_from_switch(SyncPlan *plan, SyncItem *item, const char *backup)
{
    Result rc = saves_mount(&plan->save, SAVE_DEVICE);
    if (R_FAILED(rc)) {
        log_printf("Save Switch inaccessible (0x%x). Le jeu est-il ouvert ?\n", rc);
        return false;
    }
    char dst[FS_MAX_PATH];
    snprintf(dst, sizeof(dst), "%s/switch", backup);
    if (fsutil_copy_tree(SAVE_DEVICE ":/", dst) < 0) {
        log_printf("Sauvegarde de la save Switch impossible : rien n'est supprime.\n");
        saves_unmount(SAVE_DEVICE);
        return false;
    }
    bool ok = true;
    char rel[FS_MAX_PATH], path[DEV_PATH_MAX];
    for (int i = 0; ok && i < item->sw.nfiles; i++) {
        const SyncFile *f = &item->sw.files[i];
        if (f->real) {
            snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", f->real);
            ok = remove(path) == 0;
            if (ok && f->real2) {
                snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", f->real2);
                remove(path);
            }
        } else if (pattern_expand(f->map->sw, &item->match, f->rel, rel, sizeof(rel))) {
            snprintf(path, sizeof(path), SAVE_DEVICE ":/%s", rel);
            ok = remove(path) == 0;
        } else {
            ok = false;
        }
    }
    if (ok) {
        rc = fsdevCommitDevice(SAVE_DEVICE);
        ok = R_SUCCEEDED(rc);
        if (!ok)
            log_printf("Commit de la save refuse (0x%x) : save inchangee.\n", rc);
    }
    saves_unmount(SAVE_DEVICE);
    return ok;
}

// Oublie l'état de synchro d'une save supprimée : elle ne sera plus vue comme "disparue"
static void drop_state(const GameProfile *profile, const char *key)
{
    char path[128];
    snprintf(path, sizeof(path), STATE_DIR "/%u.txt", profile->appid);
    FILE *f = fopen(path, "r");
    if (!f)
        return;
    char *content = NULL;
    size_t content_len = 0, key_len = strlen(key);
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, key, key_len) == 0 && line[key_len] == '\t')
            continue;
        size_t n = strlen(line);
        char *grown = realloc(content, content_len + n + 1);
        if (!grown) {
            free(content);
            fclose(f);
            return;
        }
        content = grown;
        memcpy(content + content_len, line, n + 1);
        content_len += n;
    }
    fclose(f);
    f = fopen(path, "w");
    if (f) {
        if (content)
            fputs(content, f);
        fclose(f);
    }
    free(content);
}

bool sync_delete(SteamCM *cm, SyncPlan *plan, int index, bool del_sw, bool del_st)
{
    SyncItem *item = &plan->items[index];
    del_sw = del_sw && item->sw.exists;
    del_st = del_st && item->st.exists;
    if ((!del_sw && !del_st) || (del_st && !cm))
        return false;

    char backup[128];
    sync_backup_dir(plan->profile, backup, sizeof(backup));
    bool ok = true;
    if (del_st)
        ok = delete_from_steam(cm, plan, item, backup);
    if (ok && del_sw)
        ok = delete_from_switch(plan, item, backup);

    char line[512];
    snprintf(line, sizeof(line), "%s / %s : suppression %s%s%s%s (backup: %s)", plan->profile->name, item->label,
             del_sw ? "Switch" : "", del_sw && del_st ? " + " : "", del_st ? "Steam" : "", ok ? "" : " ECHEC",
             backup);
    sync_append_history(line);
    if (ok)
        drop_state(plan->profile, item->state_key);
    return ok;
}
