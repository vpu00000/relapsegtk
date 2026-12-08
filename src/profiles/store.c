#define _GNU_SOURCE
#include "store.h"

#include <errno.h>
#include <fcntl.h>
#include <glib/gstdio.h>
#include <json-glib/json-glib.h>
#include <linux/fs.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

gboolean profile_name_valid(const char *name)
{
    if (!name || !*name || strlen(name) > 64 || g_str_equal(name, ".") || g_str_equal(name, ".."))
        return FALSE;
    for (const char *p = name; *p; ++p)
        if (!g_ascii_isalnum(*p) && *p != '.' && *p != '_' && *p != '-')
            return FALSE;
    return TRUE;
}

static char *profiles_directory(void)
{
    return g_build_filename(g_get_user_data_dir(), "relapse", "profiles", NULL);
}

static char *profile_config_file(const char *name)
{
    g_autofree char *directory = g_build_filename(g_get_user_config_dir(), "relapse", "profiles", name, NULL);
    return g_build_filename(directory, "config.json", NULL);
}

char *profile_data_directory(const char *name, GError **error)
{
    if (!profile_name_valid(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, "Invalid profile name.");
        return NULL;
    }
    g_autofree char *directory = profiles_directory();
    g_autofree char *fallback = g_build_filename(directory, name, NULL);
    g_autofree char *path = profile_config_file(name);
    GStatBuf info;
    if (g_stat(path, &info) != 0) {
        if (errno == ENOENT) return g_steal_pointer(&fallback);
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
            "Could not inspect profile configuration: %s", g_strerror(errno));
        return NULL;
    }
    if (!S_ISREG(info.st_mode) || info.st_size > 1024 * 1024) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid profile configuration file.");
        return NULL;
    }
    g_autofree char *contents = NULL;
    gsize size;
    if (!g_file_get_contents(path, &contents, &size, error)) return NULL;
    if (size > 1024 * 1024 || (size && memchr(contents, 0, size))) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Invalid profile configuration file.");
        return NULL;
    }
    g_autoptr(JsonParser) parser = json_parser_new();
    if (!json_parser_load_from_data(parser, contents, size, error)) return NULL;
    JsonNode *root = json_parser_get_root(parser);
    if (!root || !JSON_NODE_HOLDS_OBJECT(root)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Profile configuration must be an object.");
        return NULL;
    }
    JsonNode *data_dir = json_object_get_member(json_node_get_object(root), "dataDir");
    if (!data_dir) return g_steal_pointer(&fallback);
    if (!JSON_NODE_HOLDS_VALUE(data_dir) || json_node_get_value_type(data_dir) != G_TYPE_STRING) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Profile dataDir must be a string.");
        return NULL;
    }
    const char *configured = json_node_get_string(data_dir);
    if (!configured || !*configured || !g_path_is_absolute(configured)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "Profile dataDir must be an absolute path.");
        return NULL;
    }
    return g_strdup(configured);
}

gboolean profile_create(const char *name, GError **error)
{
    if (!profile_name_valid(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "Use 1–64 letters, digits, dots, underscores or hyphens (excluding . and ..).");
        return FALSE;
    }
    g_autofree char *directory = profiles_directory();
    g_autofree char *path = g_build_filename(directory, name, NULL);
    if (g_mkdir_with_parents(directory, 0700) != 0 || g_mkdir(path, 0700) != 0) {
        int failure = errno;
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(failure),
            "Could not add Profile: %s", failure == EEXIST ? "this name already exists" : g_strerror(failure));
        return FALSE;
    }
    return TRUE;
}

gboolean profile_rename(const char *name, const char *replacement, GError **error)
{
    if (!profile_name_valid(name) || !profile_name_valid(replacement)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "Use 1–64 letters, digits, dots, underscores or hyphens (excluding . and ..).");
        return FALSE;
    }
    g_autofree char *directory = profiles_directory();
    int parent = g_open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, 0);
    int source = parent < 0 ? -1 : openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    int lock = source < 0 ? -1 : openat(source, ".lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    int failure = errno;
    gboolean renamed = FALSE;
    struct stat info;
    if (lock >= 0) {
        if (fstat(lock, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != getuid()) {
            failure = EACCES;
        } else if (flock(lock, LOCK_EX | LOCK_NB) != 0) {
            failure = errno;
        } else if (fstat(source, &info) != 0) {
            failure = errno;
        } else {
            struct stat current;
            if (fstatat(parent, name, &current, AT_SYMLINK_NOFOLLOW) != 0) {
                failure = errno;
            } else if (current.st_dev != info.st_dev || current.st_ino != info.st_ino) {
                failure = ESTALE;
            } else {
                /* The lock moves with its directory. Never replace a name created
                 * by another UI or launcher, even if it appears during this call. */
                renamed = g_str_equal(name, replacement) ||
                    syscall(SYS_renameat2, parent, name, parent, replacement, RENAME_NOREPLACE) == 0;
                failure = errno;
            }
        }
    }
    if (lock >= 0) close(lock);
    if (source >= 0) close(source);
    if (parent >= 0) close(parent);
    if (renamed) return TRUE;
    if (failure == EWOULDBLOCK || failure == EAGAIN)
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "Close this Profile before renaming it.");
    else
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(failure), "Could not rename Profile: %s",
            failure == EEXIST ? "this name already exists" : g_strerror(failure));
    return FALSE;
}

static int open_overlay_work(int profile, GError **error)
{
    int current = dup(profile);
    if (current < 0) {
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno), "Could not inspect profile: %s", g_strerror(errno));
        return -1;
    }
    const char *parts[] = {"state", "assets-work", "work"};
    for (guint i = 0; i < G_N_ELEMENTS(parts); ++i) {
        int next = openat(current, parts[i], O_PATH | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        int failure = errno;
        close(current);
        if (next < 0) {
            if (failure != ENOENT)
                g_set_error(error, G_IO_ERROR, g_io_error_from_errno(failure),
                    "Could not inspect overlay work directory: %s", g_strerror(failure));
            return -1;
        }
        current = next;
    }
    return current;
}

static int set_work_permissions(int fd, mode_t mode)
{
    /* O_PATH opens a mode-000 directory without needing read access. The proc
     * descriptor keeps chmod tied to that inode even after the move to Trash. */
    char path[64];
    g_snprintf(path, sizeof path, "/proc/self/fd/%d", fd);
    return chmod(path, mode);
}

static gboolean trash_profile_directory(const char *path, GCancellable *cancellable, GError **result_error)
{
    g_autofree char *directory = g_path_get_dirname(path);
    g_autofree char *name = g_path_get_basename(path);
    int parent = g_open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW, 0);
    int source = parent < 0 ? -1 : openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    int failure = errno;
    if (source < 0 && failure == ENOENT) {
        if (parent >= 0) close(parent);
        return TRUE;
    }
    int lock = source < 0 ? -1 : openat(source, ".lock", O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (source >= 0) failure = errno;
    gboolean ready = FALSE, deleted = FALSE;
    g_autoptr(GError) error = NULL;
    struct stat info, current;
    if (lock >= 0) {
        if (fstat(lock, &info) != 0 || !S_ISREG(info.st_mode) || info.st_uid != getuid()) {
            failure = EACCES;
        } else if (flock(lock, LOCK_EX | LOCK_NB) != 0) {
            failure = errno;
        } else if (fstat(source, &info) != 0 || fstatat(parent, name, &current, AT_SYMLINK_NOFOLLOW) != 0) {
            failure = errno;
        } else if (info.st_uid != getuid() || current.st_dev != info.st_dev || current.st_ino != info.st_ino) {
            failure = ESTALE;
        } else {
            ready = TRUE;
        }
    }
    int work = -1;
    mode_t work_mode = 0;
    gboolean work_changed = FALSE;
    if (ready) {
        work = open_overlay_work(source, &error);
        if (work >= 0) {
            if (fstat(work, &info) != 0) {
                g_set_error(&error, G_IO_ERROR, g_io_error_from_errno(errno),
                    "Could not inspect overlay work permissions: %s", g_strerror(errno));
            } else if (info.st_uid != getuid()) {
                g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_PERMISSION_DENIED,
                    "The overlay work directory must belong to you.");
            } else {
                work_mode = info.st_mode & 07777;
                if ((work_mode & 0700) != 0700) {
                    if (set_work_permissions(work, work_mode | 0700) == 0) work_changed = TRUE;
                    else g_set_error(&error, G_IO_ERROR, g_io_error_from_errno(errno),
                        "Could not unlock overlay work directory: %s", g_strerror(errno));
                }
            }
        }
    }
    if (ready && !error) {
        g_autoptr(GFile) file = g_file_new_for_path(path);
        deleted = g_file_trash(file, cancellable, &error);
    } else if (!ready && (failure == EWOULDBLOCK || failure == EAGAIN)) {
        g_set_error_literal(&error, G_IO_ERROR, G_IO_ERROR_BUSY, "Close this profile before deleting it.");
    } else if (!ready) {
        g_set_error(&error, G_IO_ERROR, g_io_error_from_errno(failure),
            "Could not delete profile: %s", g_strerror(failure));
    }
    if (!deleted && work_changed && set_work_permissions(work, work_mode) != 0)
        g_prefix_error(&error, "Could not restore overlay work permissions (%s). ", g_strerror(errno));
    if (work >= 0) close(work);
    if (lock >= 0) close(lock);
    if (source >= 0) close(source);
    if (parent >= 0) close(parent);
    if (!deleted) g_propagate_error(result_error, g_steal_pointer(&error));
    return deleted;
}

static gboolean removable_data_directory(const char *path, GError **error)
{
    g_autofree char *resolved = realpath(path, NULL);
    if (!resolved) {
        if (errno == ENOENT) return TRUE;
        g_set_error(error, G_IO_ERROR, g_io_error_from_errno(errno),
            "Could not inspect profile data directory: %s", g_strerror(errno));
        return FALSE;
    }
    g_autoptr(GFile) directory = g_file_new_for_path(resolved);
    g_autofree char *data = profiles_directory();
    g_autofree char *config = g_build_filename(g_get_user_config_dir(), "relapse", "profiles", NULL);
    g_autofree char *sober = g_build_filename(g_get_home_dir(), ".var", "app", "org.vinegarhq.Sober", NULL);
    const char *protected[] = {g_get_home_dir(), data, config, sober};
    for (guint i = 0; i < G_N_ELEMENTS(protected); ++i) {
        g_autofree char *canonical = realpath(protected[i], NULL);
        g_autoptr(GFile) shared = g_file_new_for_path(canonical ? canonical : protected[i]);
        if (g_file_equal(directory, shared) || g_file_has_prefix(shared, directory)) {
            g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
                "The profile data directory includes shared files and cannot be deleted.");
            return FALSE;
        }
    }
    return TRUE;
}

static void delete_profile(GTask *task, gpointer source_object, gpointer task_data, GCancellable *cancellable)
{
    (void)source_object;
    const char *name = task_data;
    g_autoptr(GError) error = NULL;
    g_autofree char *data = profile_data_directory(name, &error);
    if (data && removable_data_directory(data, &error)) {
        g_autofree char *directory = profiles_directory();
        g_autofree char *legacy = g_build_filename(directory, name, NULL);
        g_autofree char *config = g_build_filename(g_get_user_config_dir(), "relapse", "profiles", name, NULL);
        /* Keep configuration until the data is gone, so a failed deletion can
         * still be retried using the configured dataDir. Missing paths are fine. */
        if (trash_profile_directory(data, cancellable, &error) &&
            trash_profile_directory(legacy, cancellable, &error))
            trash_profile_directory(config, cancellable, &error);
    }
    if (error) g_task_return_error(task, g_steal_pointer(&error));
    else g_task_return_boolean(task, TRUE);
}

void profile_delete_async(const char *name, GCancellable *cancellable,
                          GAsyncReadyCallback callback, gpointer user_data)
{
    g_autoptr(GTask) task = g_task_new(NULL, cancellable, callback, user_data);
    g_task_set_task_data(task, g_strdup(name), g_free);
    /* Report a successful move even if the dialog closes just after it finishes. */
    g_task_set_check_cancellable(task, FALSE);
    g_task_run_in_thread(task, delete_profile);
}

gboolean profile_delete_finish(GAsyncResult *result, GError **error)
{
    return g_task_propagate_boolean(G_TASK(result), error);
}

static gint compare_names(gconstpointer a, gconstpointer b)
{
    return g_strcmp0(*(char *const *)a, *(char *const *)b);
}

static char **finish_list(GPtrArray *items)
{
    g_ptr_array_sort(items, compare_names);
    g_ptr_array_add(items, NULL);
    return (char **)g_ptr_array_free(items, FALSE);
}

static void collect_profiles(const char *directory, GHashTable *names)
{
    g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
    const char *name;
    while (dir && (name = g_dir_read_name(dir))) {
        if (!profile_name_valid(name) || g_hash_table_contains(names, name)) continue;
        g_autofree char *path = g_build_filename(directory, name, NULL);
        struct stat info;
        if (g_lstat(path, &info) == 0 && S_ISDIR(info.st_mode))
            g_hash_table_add(names, g_strdup(name));
    }
}

char **profiles_list(void)
{
    g_autoptr(GHashTable) names = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_autofree char *configured = g_build_filename(g_get_user_config_dir(), "relapse", "profiles", NULL);
    g_autofree char *legacy = profiles_directory();
    collect_profiles(configured, names);
    collect_profiles(legacy, names);
    GPtrArray *items = g_ptr_array_new_with_free_func(g_free);
    GHashTableIter iter;
    gpointer name;
    g_hash_table_iter_init(&iter, names);
    while (g_hash_table_iter_next(&iter, &name, NULL))
        g_ptr_array_add(items, g_strdup(name));
    return finish_list(items);
}

static gboolean socket_is_listening(const char *path)
{
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (g_strlcpy(address.sun_path, path, sizeof address.sun_path) >= sizeof address.sun_path)
        return FALSE;
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return FALSE;
    int result = connect(fd, (struct sockaddr *)&address, sizeof address);
    /* A full Unix accept queue is still a live listener. Never block discovery. */
    gboolean listening = result == 0 || errno == EAGAIN || errno == EINPROGRESS;
    close(fd);
    return listening;
}

char *profile_socket_name(const char *path)
{
    g_autofree char *name = g_path_get_basename(path);
    return g_str_has_prefix(name, "relapse-") && g_str_has_suffix(name, ".sock")
        ? g_strndup(name + 8, strlen(name) - 13) : g_strdup("No Profile");
}

char **profile_sockets_list(const char *directory)
{
    g_autoptr(GDir) dir = g_dir_open(directory, 0, NULL);
    GPtrArray *items = g_ptr_array_new_with_free_func(g_free);
    const char *name;
    while (dir && (name = g_dir_read_name(dir))) {
        if (!g_str_equal(name, "relapse.sock")) {
            if (!g_str_has_prefix(name, "relapse-") || !g_str_has_suffix(name, ".sock")) continue;
            g_autofree char *profile = g_strndup(name + 8, strlen(name) - 13);
            if (!profile_name_valid(profile)) continue;
        }
        g_autofree char *path = g_build_filename(directory, name, NULL);
        struct stat info;
        if (g_lstat(path, &info) == 0 && S_ISSOCK(info.st_mode) && info.st_uid == getuid() &&
            socket_is_listening(path))
            g_ptr_array_add(items, g_steal_pointer(&path));
    }
    return finish_list(items);
}

gboolean profile_is_running(const char *name)
{
    g_autofree char *directory = profile_data_directory(name, NULL);
    if (!directory) return FALSE;
    g_autofree char *path = g_build_filename(directory, ".lock", NULL);
    int fd = g_open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW, 0);
    if (fd < 0) return FALSE;
    /* Status readers may overlap; only an exclusive launcher/maintenance lock
     * should make the profile appear busy. */
    gboolean busy = flock(fd, LOCK_SH | LOCK_NB) != 0 && (errno == EWOULDBLOCK || errno == EAGAIN);
    close(fd);
    return busy;
}

static void detach_launcher(gpointer user_data)
{
    (void)user_data;
    setsid();
}

char *profile_join_uri(const char *place_id, const char *job_id, GError **error)
{
    g_autofree char *place = g_strdup(place_id ? place_id : "");
    g_autofree char *job = g_strdup(job_id ? job_id : "");
    g_strstrip(place);
    g_strstrip(job);
    if (!*place) {
        if (*job) g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "A Job ID needs a Place ID.");
        return NULL;
    }
    guint64 id;
    if (strspn(place, "0123456789") != strlen(place) ||
        !g_ascii_string_to_unsigned(place, 10, 1, G_MAXINT64, &id, NULL)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "Place ID must be a positive number.");
        return NULL;
    }
    if (*job && !g_uuid_string_is_valid(job)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "Enter a valid Job ID.");
        return NULL;
    }
    return g_strdup_printf("roblox://placeId=%" G_GUINT64_FORMAT "%s%s", id,
        *job ? "&gameInstanceId=" : "", job);
}

GSubprocess *profile_launch(const char *fallback_launcher, const char *name,
                            const char *place_id, const char *job_id, GError **error)
{
    if (!profile_name_valid(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "Use 1–64 letters, digits, dots, underscores or hyphens for the Profile name (excluding . and ..).");
        return NULL;
    }
    g_autofree char *installed = g_build_filename(g_get_home_dir(), ".local", "bin", "relapse-launcher", NULL);
    const char *launcher = fallback_launcher;
    GStatBuf info;
    if (g_lstat(installed, &info) == 0) {
        launcher = installed;
    } else if (errno != ENOENT) {
        g_set_error(error, G_FILE_ERROR, g_file_error_from_errno(errno),
            "Could not inspect launcher: %s", g_strerror(errno));
        return NULL;
    }
    if (!launcher || !*launcher) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND,
            "Relapse launcher not found. Run the latest Relapse launcher once to set it up.");
        return NULL;
    }
    if (!g_path_is_absolute(launcher) ||
        !g_file_test(launcher, G_FILE_TEST_IS_REGULAR) || g_access(launcher, X_OK) != 0) {
        g_set_error(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT,
            "Launcher is not an executable file: %s. Run the latest Relapse launcher once to set it up.", launcher);
        return NULL;
    }
    if (profile_is_running(name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "This Profile is already running or being maintained.");
        return NULL;
    }
    g_autoptr(GError) destination_error = NULL;
    g_autofree char *uri = profile_join_uri(place_id, job_id, &destination_error);
    if (destination_error) {
        g_propagate_error(error, g_steal_pointer(&destination_error));
        return NULL;
    }
    g_autoptr(GSubprocessLauncher) spawn = g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_NONE);
    g_subprocess_launcher_unsetenv(spawn, "LD_PRELOAD");
    g_subprocess_launcher_unsetenv(spawn, "LD_AUDIT");
    g_subprocess_launcher_unsetenv(spawn, "LD_LIBRARY_PATH");
    g_subprocess_launcher_set_child_setup(spawn, detach_launcher, NULL, NULL);
    const char *argv[] = {launcher, "--profile", name, "--no-launch-ui", uri ? "--" : NULL, uri, NULL};
    return g_subprocess_launcher_spawnv(spawn, argv, error);
}
