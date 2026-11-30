#include "file_dialogs.h"

#include <string.h>

enum { MaxContent = 4 * 1024 * 1024, MaxItems = 4096, MaxHandles = 16384 };

typedef struct {
    GFile *file;
    char *name;
    gboolean folder;
} Item;

struct FileDialogs {
    guint refs;
    GWeakRef parent;
    GCancellable *cancel;
    GHashTable *handles, *pending;
    FileDialogResult result;
    gpointer user_data;
    GDestroyNotify destroy;
    gboolean stopped;
};

typedef struct {
    FileDialogs *owner;
    gint64 id;
    char *action;
    JsonObject *options, *response;
    GFile *file;
    GPtrArray *selected, *items;
} Request;

static void item_free(gpointer data)
{
    Item *item = data;
    g_object_unref(item->file);
    g_free(item->name);
    g_free(item);
}

static void unref_dialogs(FileDialogs *dialogs)
{
    if (--dialogs->refs) return;
    g_weak_ref_clear(&dialogs->parent);
    g_object_unref(dialogs->cancel);
    g_hash_table_unref(dialogs->handles);
    g_hash_table_unref(dialogs->pending);
    if (dialogs->destroy) dialogs->destroy(dialogs->user_data);
    g_free(dialogs);
}

static void request_free(gpointer data)
{
    Request *request = data;
    g_hash_table_remove(request->owner->pending, &request->id);
    unref_dialogs(request->owner);
    g_free(request->action);
    json_object_unref(request->options);
    json_object_unref(request->response);
    g_clear_object(&request->file);
    g_ptr_array_unref(request->selected);
    g_ptr_array_unref(request->items);
    g_free(request);
}

static const char *string_option(JsonObject *object, const char *key)
{
    JsonNode *node = json_object_get_member(object, key);
    return node && JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_STRING
        ? json_node_get_string(node) : NULL;
}

static void respond(Request *request, const char *error, gboolean cancelled)
{
    if (error) {
        g_autofree char *valid = g_utf8_make_valid(error, -1);
        json_object_set_string_member(request->response, "error", valid);
    }
    if (cancelled) json_object_set_boolean_member(request->response, "cancelled", TRUE);
    if (!request->owner->stopped)
        request->owner->result(request->response, request->owner->user_data);
}

static gboolean invalid(GError **error, const char *message)
{
    g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_INVALID_ARGUMENT, message);
    return FALSE;
}

static gboolean filename(const char *name)
{
    return name && *name && strlen(name) <= 255 && !strchr(name, '/') && !strchr(name, '\\') &&
        !g_str_equal(name, ".") && !g_str_equal(name, "..");
}

static gboolean extension(const char *value)
{
    if (!value || !*value || strlen(value) > 64) return FALSE;
    for (const char *p = value; *p; ++p)
        if (!g_ascii_isalnum(*p) && *p != '_' && *p != '-') return FALSE;
    return TRUE;
}

static gboolean validate_options(JsonObject *object)
{
    const char *keys[] = { "title", "defaultPath", "suggestedName", "defaultExtension" };
    const gsize limits[] = { 255, 4096, 255, 64 };
    for (guint i = 0; i < G_N_ELEMENTS(keys); ++i) {
        if (!json_object_has_member(object, keys[i])) continue;
        const char *value = string_option(object, keys[i]);
        if (!value || strlen(value) > limits[i]) return FALSE;
        if (i == 2 && *value && !filename(value)) return FALSE;
        if (i == 3 && !extension(value)) return FALSE;
    }
    JsonNode *node = json_object_get_member(object, "extensions");
    if (node) {
        if (!JSON_NODE_HOLDS_ARRAY(node)) return FALSE;
        JsonArray *array = json_node_get_array(node);
        if (json_array_get_length(array) > 32) return FALSE;
        for (guint i = 0; i < json_array_get_length(array); ++i) {
            JsonNode *value = json_array_get_element(array, i);
            if (!JSON_NODE_HOLDS_VALUE(value) || json_node_get_value_type(value) != G_TYPE_STRING ||
                !extension(json_node_get_string(value))) return FALSE;
        }
    }
    node = json_object_get_member(object, "recursive");
    return !node || (JSON_NODE_HOLDS_VALUE(node) && json_node_get_value_type(node) == G_TYPE_BOOLEAN);
}

static gboolean add_item(Request *request, GFile *file, GError **error)
{
    if (request->items->len >= MaxItems) return invalid(error, "Too many items (limit: 4096)");
    g_autoptr(GFileInfo) info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
                                                G_FILE_QUERY_INFO_NONE, request->owner->cancel, error);
    if (!info) return FALSE;
    GFileType type = g_file_info_get_file_type(info);
    if (type != G_FILE_TYPE_REGULAR && type != G_FILE_TYPE_DIRECTORY)
        return invalid(error, "Only regular files and folders are supported");
    Item *item = g_new0(Item, 1);
    item->file = g_object_ref(file);
    item->name = g_file_get_basename(file);
    item->folder = type == G_FILE_TYPE_DIRECTORY;
    g_ptr_array_add(request->items, item);
    return TRUE;
}

static gboolean list_items(Request *request, GFile *folder, gboolean recursive, guint depth, GError **error)
{
    if (depth > 64) return invalid(error, "Folder nesting is too deep");
    g_autoptr(GFileEnumerator) enumerator = g_file_enumerate_children(folder,
        G_FILE_ATTRIBUTE_STANDARD_NAME "," G_FILE_ATTRIBUTE_STANDARD_TYPE,
        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, request->owner->cancel, error);
    if (!enumerator) return FALSE;
    for (;;) {
        g_autoptr(GFileInfo) info = g_file_enumerator_next_file(enumerator, request->owner->cancel, error);
        if (!info) return !*error;
        GFileType type = g_file_info_get_file_type(info);
        // Do not follow links out of the folder selected by the user.
        if (type != G_FILE_TYPE_REGULAR && type != G_FILE_TYPE_DIRECTORY) continue;
        g_autoptr(GFile) child = g_file_get_child(folder, g_file_info_get_name(info));
        if (!add_item(request, child, error)) return FALSE;
        if (recursive && type == G_FILE_TYPE_DIRECTORY && !list_items(request, child, TRUE, depth + 1, error))
            return FALSE;
    }
}

static gboolean delete_item(GFile *file, GCancellable *cancel, guint depth, GError **error)
{
    if (depth > 64) return invalid(error, "Folder nesting is too deep");
    g_autoptr(GFileInfo) info = g_file_query_info(file, G_FILE_ATTRIBUTE_STANDARD_TYPE,
                                                G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, error);
    if (!info) return FALSE;
    if (g_file_info_get_file_type(info) == G_FILE_TYPE_DIRECTORY) {
        g_autoptr(GFileEnumerator) children = g_file_enumerate_children(file, G_FILE_ATTRIBUTE_STANDARD_NAME,
            G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, error);
        if (!children) return FALSE;
        for (;;) {
            g_autoptr(GFileInfo) child = g_file_enumerator_next_file(children, cancel, error);
            if (!child) { if (*error) return FALSE; break; }
            g_autoptr(GFile) path = g_file_get_child(file, g_file_info_get_name(child));
            if (!delete_item(path, cancel, depth + 1, error)) return FALSE;
        }
    }
    return g_file_delete(file, cancel, error);
}

static GBytes *decode_content(JsonObject *options, GError **error)
{
    const char *encoded = string_option(options, "content");
    if (!encoded || strlen(encoded) > ((MaxContent + 2) / 3) * 4) {
        invalid(error, "Content is missing or exceeds 4 MiB");
        return NULL;
    }
    gsize size;
    g_autofree guchar *data = g_base64_decode(encoded, &size);
    g_autofree char *canonical = g_base64_encode(data, size);
    if (size > MaxContent || !g_str_equal(encoded, canonical)) {
        invalid(error, "Invalid base64 content");
        return NULL;
    }
    return g_bytes_new_take(g_steal_pointer(&data), size);
}

static gboolean matches_filter(Request *request, GFile *file)
{
    JsonNode *node = json_object_get_member(request->options, "extensions");
    if (!node) return TRUE;
    JsonArray *extensions = json_node_get_array(node);
    if (!json_array_get_length(extensions)) return TRUE;
    g_autofree char *name = g_file_get_basename(file);
    const char *dot = strrchr(name, '.');
    if (!dot) return FALSE;
    for (guint i = 0; i < json_array_get_length(extensions); ++i)
        if (!g_ascii_strcasecmp(dot + 1, json_array_get_string_element(extensions, i))) return TRUE;
    return FALSE;
}

static gboolean perform(Request *request, GError **error)
{
    GCancellable *cancel = request->owner->cancel;
    const char *action = request->action;
    if (g_cancellable_set_error_if_cancelled(cancel, error)) return FALSE;
    if (g_str_equal(action, "open") || g_str_equal(action, "files") || g_str_equal(action, "folder")) {
        for (guint i = 0; i < request->selected->len; ++i) {
            GFile *file = g_ptr_array_index(request->selected, i);
            if (!g_str_equal(action, "folder") && !matches_filter(request, file))
                return invalid(error, "Selected file does not match extensionFilter");
            if (!add_item(request, file, error)) return FALSE;
            Item *item = g_ptr_array_index(request->items, i);
            if (item->folder != g_str_equal(action, "folder"))
                return invalid(error, "Selected item has the wrong type");
        }
        return TRUE;
    }
    if (g_str_equal(action, "delete")) return delete_item(request->file, cancel, 0, error);
    if (g_str_equal(action, "list")) {
        gboolean recursive = json_object_has_member(request->options, "recursive") &&
            json_object_get_boolean_member(request->options, "recursive");
        return list_items(request, request->file, recursive, 0, error);
    }
    if (g_str_equal(action, "mkdir")) {
        const char *name = string_option(request->options, "name");
        if (!filename(name)) return invalid(error, "MakeFolder requires a single folder name");
        g_autoptr(GFile) child = g_file_get_child(request->file, name);
        return g_file_make_directory(child, cancel, error) && add_item(request, child, error);
    }
    if (g_str_equal(action, "read")) {
        g_autoptr(GFileInputStream) input = g_file_read(request->file, cancel, error);
        if (!input) return FALSE;
        g_autofree guchar *data = g_malloc(MaxContent + 1);
        gsize size;
        if (!g_input_stream_read_all(G_INPUT_STREAM(input), data, MaxContent + 1, &size, cancel, error)) return FALSE;
        if (size > MaxContent) return invalid(error, "File exceeds 4 MiB");
        g_autofree char *encoded = g_base64_encode(data, size);
        json_object_set_string_member(request->response, "content", encoded);
        return TRUE;
    }
    g_autoptr(GBytes) bytes = decode_content(request->options, error);
    if (!bytes) return FALSE;
    if (g_str_equal(action, "save") && !matches_filter(request, request->file))
        return invalid(error, "Filename does not match extensionFilter");
    gsize size;
    const char *data = g_bytes_get_data(bytes, &size);
    if (g_str_equal(action, "append")) {
        g_autoptr(GFileOutputStream) output = g_file_append_to(request->file, G_FILE_CREATE_NONE, cancel, error);
        if (!output || !g_output_stream_write_all(G_OUTPUT_STREAM(output), data, size, NULL, cancel, error)) return FALSE;
        return g_output_stream_close(G_OUTPUT_STREAM(output), cancel, error);
    }
    if (!g_file_replace_contents(request->file, data ? data : "", size, NULL, FALSE,
                                  G_FILE_CREATE_NONE, NULL, cancel, error)) return FALSE;
    return !g_str_equal(action, "save") || add_item(request, request->file, error);
}

static void worker(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    (void)source; (void)cancel;
    g_autoptr(GError) error = NULL;
    if (perform(data, &error)) g_task_return_boolean(task, TRUE);
    else g_task_return_error(task, g_steal_pointer(&error));
}

static void worked(GObject *source, GAsyncResult *result, gpointer data)
{
    (void)source; (void)data;
    Request *request = g_task_get_task_data(G_TASK(result));
    FileDialogs *owner = request->owner;
    g_autoptr(GError) error = NULL;
    if (!g_task_propagate_boolean(G_TASK(result), &error)) { respond(request, error->message, FALSE); return; }
    if (owner->stopped) return;
    if (g_hash_table_size(owner->handles) + request->items->len > MaxHandles) {
        respond(request, "Too many file objects in this connection", FALSE);
        return;
    }
    JsonArray *items = json_array_new();
    for (guint i = 0; i < request->items->len; ++i) {
        Item *item = g_ptr_array_index(request->items, i);
        g_autofree char *handle = g_uuid_string_random();
        JsonObject *description = json_object_new();
        json_object_set_string_member(description, "handle", handle);
        g_autofree char *name = g_utf8_make_valid(item->name, -1);
        json_object_set_string_member(description, "name", name);
        json_object_set_boolean_member(description, "folder", item->folder);
        json_array_add_object_element(items, description);
        g_hash_table_insert(owner->handles, g_steal_pointer(&handle), item);
    }
    g_ptr_array_set_free_func(request->items, NULL);
    json_object_set_array_member(request->response, "items", items);
    respond(request, NULL, FALSE);
}

static void run(Request *request)
{
    g_autoptr(GTask) task = g_task_new(NULL, request->owner->cancel, worked, NULL);
    g_task_set_task_data(task, request, request_free);
    g_task_run_in_thread(task, worker);
}

static void overwrite_chosen(GObject *dialog, GAsyncResult *result, gpointer data)
{
    Request *request = data;
    int choice = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dialog), result, NULL);
    if (choice == 1 && !request->owner->stopped) run(request);
    else { respond(request, NULL, TRUE); request_free(request); }
}

static void save_target_checked(GObject *file, GAsyncResult *result, gpointer data)
{
    Request *request = data;
    g_autoptr(GError) error = NULL;
    g_autoptr(GFileInfo) info = g_file_query_info_finish(G_FILE(file), result, &error);
    if (request->owner->stopped) { request_free(request); return; }
    if (!info) {
        if (g_error_matches(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND)) run(request);
        else { respond(request, error->message, FALSE); request_free(request); }
        return;
    }
    // The chooser confirmed the original name; confirm replacement of the suffixed name too.
    g_autofree char *name = g_file_get_basename(request->file);
    g_autoptr(GtkWindow) window = g_weak_ref_get(&request->owner->parent);
    g_autoptr(GtkAlertDialog) alert = gtk_alert_dialog_new("Replace “%s”?", name);
    const char *buttons[] = { "Cancel", "Replace", NULL };
    gtk_alert_dialog_set_buttons(alert, buttons);
    gtk_alert_dialog_set_cancel_button(alert, 0);
    gtk_alert_dialog_set_default_button(alert, 0);
    gtk_alert_dialog_choose(alert, window, request->owner->cancel, overwrite_chosen, request);
}

static void chosen(GObject *dialog, GAsyncResult *result, gpointer data)
{
    Request *request = data;
    g_autoptr(GError) error = NULL;
    if (g_str_equal(request->action, "files")) {
        g_autoptr(GListModel) files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(dialog), result, &error);
        if (files) for (guint i = 0; i < g_list_model_get_n_items(files); ++i)
            g_ptr_array_add(request->selected, g_list_model_get_item(files, i));
    } else {
        request->file = g_str_equal(request->action, "save")
            ? gtk_file_dialog_save_finish(GTK_FILE_DIALOG(dialog), result, &error)
            : g_str_equal(request->action, "folder")
                ? gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(dialog), result, &error)
                : gtk_file_dialog_open_finish(GTK_FILE_DIALOG(dialog), result, &error);
        if (request->file) g_ptr_array_add(request->selected, g_object_ref(request->file));
    }
    if (error || !request->selected->len || request->owner->stopped) {
        gboolean cancelled = !error || g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED) ||
            g_error_matches(error, GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_CANCELLED) ||
            g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED);
        respond(request, cancelled ? NULL : error->message, cancelled);
        request_free(request);
        return;
    }
    const char *ext = string_option(request->options, "defaultExtension");
    if (g_str_equal(request->action, "save") && ext) {
        g_autofree char *name = g_file_get_basename(request->file);
        const char *dot = strrchr(name, '.');
        if (!dot || dot == name || !dot[1]) {
            g_autoptr(GFile) parent = g_file_get_parent(request->file);
            if (!parent) { respond(request, "Invalid save location", FALSE); request_free(request); return; }
            g_autofree char *with_extension = g_strdup_printf("%s%s%s", name, dot && !dot[1] ? "" : ".", ext);
            g_clear_object(&request->file);
            request->file = g_file_get_child(parent, with_extension);
            g_file_query_info_async(request->file, G_FILE_ATTRIBUTE_STANDARD_TYPE, G_FILE_QUERY_INFO_NONE,
                                   G_PRIORITY_DEFAULT, request->owner->cancel, save_target_checked, request);
            return;
        }
    }
    run(request);
}

static void choose(Request *request)
{
    g_autoptr(GtkWindow) parent = g_weak_ref_get(&request->owner->parent);
    g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
    const char *title = string_option(request->options, "title");
    gtk_file_dialog_set_title(dialog, title ? title : "Relapse File Dialog");
    gtk_file_dialog_set_modal(dialog, FALSE);
    const char *path = string_option(request->options, "defaultPath");
    if (path && *path) {
        g_autoptr(GFile) folder = g_file_new_for_path(path);
        gtk_file_dialog_set_initial_folder(dialog, folder);
    }
    const char *name = string_option(request->options, "suggestedName");
    const char *ext = string_option(request->options, "defaultExtension");
    if (g_str_equal(request->action, "save")) {
        if (!name || !*name) name = "Untitled";
        g_autofree char *suggested = ext && !strchr(name, '.') ? g_strdup_printf("%s.%s", name, ext) : g_strdup(name);
        gtk_file_dialog_set_initial_name(dialog, suggested);
    }
    JsonNode *node = json_object_get_member(request->options, "extensions");
    if (node && json_array_get_length(json_node_get_array(node))) {
        JsonArray *extensions = json_node_get_array(node);
        g_autoptr(GtkFileFilter) filter = gtk_file_filter_new();
        gtk_file_filter_set_name(filter, "Allowed files");
        for (guint i = 0; i < json_array_get_length(extensions); ++i)
            gtk_file_filter_add_suffix(filter, json_array_get_string_element(extensions, i));
        g_autoptr(GListStore) filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
        g_list_store_append(filters, filter);
        gtk_file_dialog_set_filters(dialog, G_LIST_MODEL(filters));
        gtk_file_dialog_set_default_filter(dialog, filter);
    }
    if (g_str_equal(request->action, "save"))
        gtk_file_dialog_save(dialog, parent, request->owner->cancel, chosen, request);
    else if (g_str_equal(request->action, "folder"))
        gtk_file_dialog_select_folder(dialog, parent, request->owner->cancel, chosen, request);
    else if (g_str_equal(request->action, "files"))
        gtk_file_dialog_open_multiple(dialog, parent, request->owner->cancel, chosen, request);
    else gtk_file_dialog_open(dialog, parent, request->owner->cancel, chosen, request);
}

FileDialogs *file_dialogs_new(GtkWindow *parent, FileDialogResult result, gpointer data, GDestroyNotify destroy)
{
    FileDialogs *dialogs = g_new0(FileDialogs, 1);
    dialogs->refs = 1;
    g_weak_ref_init(&dialogs->parent, parent);
    dialogs->cancel = g_cancellable_new();
    dialogs->handles = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, item_free);
    dialogs->pending = g_hash_table_new(g_int64_hash, g_int64_equal);
    dialogs->result = result;
    dialogs->user_data = data;
    dialogs->destroy = destroy;
    return dialogs;
}

static Request *request_new(FileDialogs *dialogs, JsonObject *options)
{
    gint64 id = json_object_get_int_member(options, "id");
    Request *request = g_new0(Request, 1);
    request->owner = dialogs;
    dialogs->refs++;
    request->id = id;
    request->options = json_object_ref(options);
    request->response = json_object_new();
    request->selected = g_ptr_array_new_with_free_func(g_object_unref);
    request->items = g_ptr_array_new_with_free_func(item_free);
    request->action = g_strdup(string_option(options, "action"));
    json_object_set_string_member(request->response, "op", "file_result");
    json_object_set_int_member(request->response, "id", id);
    g_hash_table_add(dialogs->pending, &request->id);
    return request;
}

void file_dialogs_request(FileDialogs *dialogs, JsonObject *options)
{
    if (dialogs->stopped) return;
    gint64 id = json_object_get_int_member(options, "id");
    if (g_hash_table_contains(dialogs->pending, &id)) return;
    Request *request = request_new(dialogs, options);
    const char *failure = "Invalid file dialog request";
    if (g_hash_table_size(dialogs->pending) > 64) { failure = "Too many pending file requests"; goto bad; }
    if (!request->action || !validate_options(options)) goto bad;
    if (g_str_equal(request->action, "open") || g_str_equal(request->action, "files") ||
        g_str_equal(request->action, "folder") || g_str_equal(request->action, "save")) {
        if (g_str_equal(request->action, "save")) {
            g_autoptr(GError) error = NULL;
            g_autoptr(GBytes) bytes = decode_content(options, &error);
            if (!bytes) { respond(request, error->message, FALSE); request_free(request); return; }
        }
        choose(request);
        return;
    }
    const char *handle = string_option(options, "handle");
    Item *item = handle ? g_hash_table_lookup(dialogs->handles, handle) : NULL;
    if (!item) { failure = "File object is no longer available"; goto bad; }
    gboolean folder_action = g_str_equal(request->action, "list") || g_str_equal(request->action, "mkdir");
    gboolean file_action = g_str_equal(request->action, "read") || g_str_equal(request->action, "write") ||
        g_str_equal(request->action, "append");
    if (!g_str_equal(request->action, "delete") && !(item->folder ? folder_action : file_action)) goto bad;
    request->file = g_object_ref(item->file);
    run(request);
    return;
bad:
    respond(request, failure, FALSE);
    request_free(request);
}

void file_dialogs_free(FileDialogs *dialogs)
{
    if (!dialogs) return;
    dialogs->stopped = TRUE;
    g_cancellable_cancel(dialogs->cancel);
    unref_dialogs(dialogs);
}
