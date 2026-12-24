#include <dirent.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "log.h"
#include "profiles.h"
#include "saves.h"

static NsApplicationControlData s_control;
static u64 s_control_size;

static bool load_control(u64 application_id)
{
    return R_SUCCEEDED(nsGetApplicationControlData(NsApplicationControlSource_Storage, application_id,
                                                   &s_control, sizeof(s_control), &s_control_size));
}

bool saves_game_icon(u64 application_id, const void **jpeg, size_t *len)
{
    if (!load_control(application_id) || s_control_size <= sizeof(s_control.nacp))
        return false;
    *jpeg = s_control.icon;
    *len = s_control_size - sizeof(s_control.nacp);
    return true;
}

bool saves_game_version(u64 application_id, char *out, size_t out_len)
{
    if (!load_control(application_id) || !s_control.nacp.display_version[0])
        return false;
    snprintf(out, out_len, "%.*s", (int)sizeof(s_control.nacp.display_version), s_control.nacp.display_version);
    return true;
}

static void lookup_name(u64 application_id, char *out)
{
    NacpLanguageEntry *entry = NULL;

    if (load_control(application_id) && R_SUCCEEDED(nacpGetLanguageEntry(&s_control.nacp, &entry)) && entry &&
        entry->name[0]) {
        snprintf(out, SAVE_NAME_MAX, "%s", entry->name);
    } else {
        snprintf(out, SAVE_NAME_MAX, "(inconnu)");
    }
}

int saves_list(AccountUid uid, SaveEntry *out, int max)
{
    FsSaveDataInfoReader reader;
    FsSaveDataInfo info;
    s64 read = 0;
    int count = 0;

    Result rc = fsOpenSaveDataInfoReader(&reader, FsSaveDataSpaceId_User);
    if (R_FAILED(rc)) {
        log_printf("fsOpenSaveDataInfoReader : erreur 0x%x\n", rc);
        return 0;
    }

    while (count < max && R_SUCCEEDED(fsSaveDataInfoReaderRead(&reader, &info, 1, &read)) && read > 0) {
        bool is_user_save = info.save_data_type == FsSaveDataType_Account &&
                            memcmp(&info.uid, &uid, sizeof(uid)) == 0;
        if (!is_user_save && info.save_data_type != FsSaveDataType_Device)
            continue;
        const GameProfile *sdp = profile_for_title(info.application_id);
        if (sdp && sdp->sd_dir[0])
            continue;  // ce jeu garde ses saves en fichiers sur la carte SD (ajoute plus bas)

        SaveEntry *e = &out[count++];
        e->application_id = info.application_id;
        e->uid = info.uid;
        e->type = info.save_data_type;
        lookup_name(info.application_id, e->name);
    }

    fsSaveDataInfoReaderClose(&reader);

    // Jeux dont les saves sont des fichiers sur la carte SD (profil avec sd_dir) : une entree s'ils existent
    for (int i = 0; i < profiles_count() && count < max; i++) {
        const GameProfile *p = profile_at(i);
        if (!p || !p->sd_dir[0])
            continue;
        char root[SAVE_ROOT_MAX];
        snprintf(root, sizeof(root), "sdmc:/%s", p->sd_dir);
        struct stat st;
        if (stat(root, &st) != 0 || !S_ISDIR(st.st_mode))
            continue;

        SaveEntry *e = &out[count++];
        memset(e, 0, sizeof(*e));
        e->application_id = p->title_id;
        e->type = SAVE_TYPE_SDDIR;
        lookup_name(p->title_id, e->name);
        if (strcmp(e->name, "(inconnu)") == 0)
            snprintf(e->name, sizeof(e->name), "%s", p->name);
        snprintf(e->sd_root, sizeof(e->sd_root), "%s", root);
    }
    return count;
}

static char s_root[SAVE_ROOT_MAX + 2] = "save:/";
static char s_root_ns[SAVE_ROOT_MAX + 2] = "save:";
static bool s_sd_mode = false;

const char *saves_root(void)
{
    return s_root;
}

const char *saves_root_noslash(void)
{
    return s_root_ns;
}

Result saves_commit(const char *device)
{
    return s_sd_mode ? 0 : fsdevCommitDevice(device);
}

FsFileSystem *saves_file_fs(const char *rel, char *fs_path, size_t fs_path_len)
{
    if (s_sd_mode) {
        // s_root = "sdmc:/dir/", le chemin du fichier-systeme sdmc commence a "/dir/"
        snprintf(fs_path, fs_path_len, "%s%s", s_root + 5, rel);
        return fsdevGetDeviceFileSystem("sdmc");
    }
    snprintf(fs_path, fs_path_len, "/%s", rel);
    return fsdevGetDeviceFileSystem("save");
}

Result saves_mount(const SaveEntry *save, const char *device)
{
    if (save->type == SAVE_TYPE_SDDIR) {
        // Pas de montage : on travaille directement dans le dossier de la carte SD
        size_t n = strlen(save->sd_root);
        if (n == 0 || n > SAVE_ROOT_MAX - 1)
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        snprintf(s_root_ns, sizeof(s_root_ns), "%s", save->sd_root);
        while (strlen(s_root_ns) > 6 && s_root_ns[strlen(s_root_ns) - 1] == '/')
            s_root_ns[strlen(s_root_ns) - 1] = '\0';
        snprintf(s_root, sizeof(s_root), "%s/", s_root_ns);
        s_sd_mode = true;
        return 0;
    }
    s_sd_mode = false;
    snprintf(s_root, sizeof(s_root), "%s:/", device);
    snprintf(s_root_ns, sizeof(s_root_ns), "%s:", device);
    FsFileSystem fs;
    Result rc = save->type == FsSaveDataType_Device
                    ? fsOpen_DeviceSaveData(&fs, save->application_id)
                    : fsOpen_SaveData(&fs, save->application_id, save->uid);
    if (R_FAILED(rc))
        return rc;
    if (fsdevMountDevice(device, fs) == -1)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    return 0;
}

void saves_unmount(const char *device)
{
    if (!s_sd_mode)
        fsdevUnmountDevice(device);
    s_sd_mode = false;
    snprintf(s_root, sizeof(s_root), "save:/");
    snprintf(s_root_ns, sizeof(s_root_ns), "save:");
}

void saves_print_tree(const char *path, int depth)
{
    DIR *dir = opendir(path);
    if (!dir) {
        log_printf("%*s(impossible d'ouvrir %s)\n", depth * 2, "", path);
        return;
    }

    struct dirent *ent;
    char child[FS_MAX_PATH];
    while ((ent = readdir(dir))) {
        snprintf(child, sizeof(child), "%s%s%s", path,
                 path[strlen(path) - 1] == '/' ? "" : "/", ent->d_name);
        struct stat st;
        if (stat(child, &st) != 0)
            continue;
        if (S_ISDIR(st.st_mode)) {
            log_printf("%*s%s/\n", depth * 2, "", ent->d_name);
            saves_print_tree(child, depth + 1);
        } else {
            log_printf("%*s%s  (%lld o)\n", depth * 2, "", ent->d_name, (long long)st.st_size);
        }
    }
    closedir(dir);
}
