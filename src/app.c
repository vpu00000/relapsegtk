#include "app.h"
#include "socket/sessions.h"
#include "ui/style.h"
#include "ui/window.h"
#include "ui/console.h"
#include "ui/dialogs.h"
#include "ui/file_dialogs.h"
#include "settings/session.h"
#include "settings/output.h"
#include "socket/bridge.h"
#include "profiles/store.h"
#include "settings/launcher.h"
#include "settings/scripts.h"
#include <string.h>
#ifdef RELAPSEGTK_UPDATE_ENABLED
#include "update/update.h"
#include <errno.h>
#include <unistd.h>
#endif

typedef struct {
    GtkWindow *window;
    Sessions *sessions;
    char *scripts_path;
    char *launcher_path;
    char **socket_paths;
    guint discovery;
    gboolean redirect_output;
    GHashTable *launches;
    GHashTable *consoles;
    GHashTable *dialogs;
    GHashTable *file_dialogs;
} App;

typedef struct {
    App *app;
    char *path;
    GtkWindow *window;
} ConsoleView;

static void free_console_view(gpointer user_data)
{
    ConsoleView *view = user_data;
    gtk_window_destroy(view->window);
    g_free(view->path);
    g_free(view);
}

static void console_answer(gint64 id, const char *text, gpointer user_data)
{
    ConsoleView *view = user_data;
    sessions_console_input(view->app->sessions, view->path, id, text);
}

static void console_closed(gpointer user_data)
{
    ConsoleView *view = user_data;
    sessions_console_closed(view->app->sessions, view->path);
}

static ConsoleView *console_view(App *app, const char *path)
{
    ConsoleView *view = g_hash_table_lookup(app->consoles, path);
    if (view) return view;
    view = g_new0(ConsoleView, 1);
    view->app = app;
    view->path = g_strdup(path);
    view->window = console_window_new(app->window, console_answer, console_closed, view);
    g_hash_table_insert(app->consoles, view->path, view);
    return view;
}

static void console_show(const char *path, gboolean visible, gpointer user_data)
{
    console_window_show(console_view(user_data, path)->window, visible);
}

static void console_title(const char *path, const char *title, gpointer user_data)
{
    console_window_set_title(console_view(user_data, path)->window, title);
}

static void console_clear(const char *path, gpointer user_data)
{
    console_window_clear(console_view(user_data, path)->window);
}

static void console_entry(const char *path, const char *level, const char *text, gpointer user_data)
{
    console_window_append(console_view(user_data, path)->window, level, text);
}

static void console_input(const char *path, gint64 id, gpointer user_data)
{
    console_window_request_input(console_view(user_data, path)->window, id);
}

static void console_destroy(const char *path, gpointer user_data)
{
    App *app = user_data;
    g_hash_table_remove(app->consoles, path);
}

typedef struct {
    App *app;
    char *path;
    gint64 id;
    GtkWindow *window;
} DialogView;

static void free_dialog_view(gpointer user_data)
{
    DialogView *view = user_data;
    gtk_window_destroy(view->window);
    g_free(view->path);
    g_free(view);
}

static void dialog_close(const char *path, gint64 id, gpointer user_data)
{
    App *app = user_data;
    GHashTable *views = g_hash_table_lookup(app->dialogs, path);
    if (views) g_hash_table_remove(views, &id);
}

static void dialog_choice(gint64 id, guint choice, gpointer user_data)
{
    DialogView *view = user_data;
    App *app = view->app;
    g_autofree char *path = g_strdup(view->path);
    dialog_close(path, id, app);
    sessions_dialog_choice(app->sessions, path, id, choice);
}

static void dialog_open(const char *path, gint64 id, const char *title, const char *text,
                        const char *const *buttons, const char *icon, guint default_button, gpointer user_data)
{
    App *app = user_data;
    GHashTable *views = g_hash_table_lookup(app->dialogs, path);
    if (!views) {
        views = g_hash_table_new_full(g_int64_hash, g_int64_equal, NULL, free_dialog_view);
        g_hash_table_insert(app->dialogs, g_strdup(path), views);
    }
    DialogView *view = g_new0(DialogView, 1);
    view->app = app;
    view->path = g_strdup(path);
    view->id = id;
    view->window = dialog_window_new(app->window, id, title, text, buttons, icon, default_button, dialog_choice, view);
    g_hash_table_insert(views, &view->id, view);
    gtk_window_present(view->window);
}

static void dialogs_reset(const char *path, gpointer user_data)
{
    App *app = user_data;
    g_hash_table_remove(app->dialogs, path);
    g_hash_table_remove(app->file_dialogs, path);
}

typedef struct {
    App *app;
    char *path;
} FileDialogSession;

static void file_dialog_session_free(gpointer data)
{
    FileDialogSession *session = data;
    g_free(session->path);
    g_free(session);
}

static void file_result(JsonObject *result, gpointer data)
{
    FileDialogSession *session = data;
    sessions_file_result(session->app->sessions, session->path, result);
}

static void file_request(const char *path, JsonObject *request, gpointer data)
{
    App *app = data;
    FileDialogs *dialogs = g_hash_table_lookup(app->file_dialogs, path);
    if (!dialogs) {
        FileDialogSession *session = g_new0(FileDialogSession, 1);
        session->app = app;
        session->path = g_strdup(path);
        dialogs = file_dialogs_new(app->window, file_result, session, file_dialog_session_free);
        g_hash_table_insert(app->file_dialogs, g_strdup(path), dialogs);
    }
    file_dialogs_request(dialogs, request);
}

static void update_connection_status(App *app);

static void ready_changed(const char *path, gpointer user_data)
{
    App *app = user_data;
    if (app->window && app->socket_paths && g_strv_contains((const char *const *)app->socket_paths, path))
        update_connection_status(app);
}

#ifdef RELAPSEGTK_UPDATE_ENABLED
typedef struct {
    GWeakRef window;
    UpdateInfo *info;
} UpdateChoice;

static void free_update_choice(UpdateChoice *choice)
{
    g_weak_ref_clear(&choice->window);
    update_info_free(choice->info);
    g_free(choice);
}

static void update_install_finished(const char *error, gpointer user_data)
{
    UpdateChoice *choice = user_data;
    g_autoptr(GtkWindow) window = g_weak_ref_get(&choice->window);
    if (window) {
        App *app = g_object_get_data(G_OBJECT(window), "app");
        if (error) {
            update_connection_status(app);
            g_autoptr(GtkAlertDialog) alert = gtk_alert_dialog_new("Could not install the update");
            gtk_alert_dialog_set_detail(alert, error);
            gtk_alert_dialog_show(alert, window);
        } else {
            const char *image = g_getenv("APPIMAGE");
            char *const arguments[] = {(char *)image, NULL};
            execv(image, arguments);
            int failure = errno;
            update_connection_status(app);
            g_autoptr(GtkAlertDialog) alert = gtk_alert_dialog_new("Update installed, but restart failed");
            gtk_alert_dialog_set_detail(alert, g_strerror(failure));
            gtk_alert_dialog_show(alert, window);
        }
    }
    free_update_choice(choice);
}

static void update_choice_finished(GObject *dialog, GAsyncResult *result, gpointer user_data)
{
    UpdateChoice *choice = user_data;
    int index = gtk_alert_dialog_choose_finish(GTK_ALERT_DIALOG(dialog), result, NULL);
    g_autoptr(GtkWindow) window = g_weak_ref_get(&choice->window);
    if (index == 1 && window) {
        window_set_status(window, "Updating", "Downloading and verifying the update…", FALSE);
        update_install_async(choice->info, update_install_finished, choice);
        return;
    }
    free_update_choice(choice);
}

static void update_checked(const UpdateInfo *info, const char *error, gpointer user_data)
{
    (void)error;
    GWeakRef *owner = user_data;
    g_autoptr(GtkWindow) window = g_weak_ref_get(owner);
    if (window && info) {
        g_autofree char *title = g_strdup_printf("RelapseGTK %s is available", info->version);
        g_autofree char *detail = g_strdup_printf(
            "You are running %s.\nSource: %s\n\nRelapseGTK will verify the update and restart automatically.",
            update_current_version(), update_repository());
        g_autoptr(GtkAlertDialog) alert = gtk_alert_dialog_new("%s", title);
        gtk_alert_dialog_set_detail(alert, detail);
        const char *buttons[] = {"Later", "Update", NULL};
        gtk_alert_dialog_set_buttons(alert, buttons);
        gtk_alert_dialog_set_cancel_button(alert, 0);
        gtk_alert_dialog_set_default_button(alert, 0);
        UpdateChoice *choice = g_new0(UpdateChoice, 1);
        g_weak_ref_init(&choice->window, window);
        choice->info = update_info_copy(info);
        gtk_alert_dialog_choose(alert, window, NULL, update_choice_finished, choice);
    }
    g_weak_ref_clear(owner);
    g_free(owner);
}

static void check_updates(App *app)
{
    if (!update_is_configured()) return;
    GWeakRef *owner = g_new0(GWeakRef, 1);
    g_weak_ref_init(owner, app->window);
    update_check_async(update_checked, owner);
}
#endif

static guint count_ready_clients(App *app)
{
    guint ready = 0;
    for (guint i = 0; app->socket_paths && app->socket_paths[i]; ++i)
        if (sessions_can_execute(app->sessions, app->socket_paths[i])) ++ready;
    return ready;
}

static void update_execute(gpointer user_data)
{
    App *app = user_data;
    guint selected = app->socket_paths ? g_strv_length(app->socket_paths) : 0;
    guint ready = count_ready_clients(app);
    window_set_execute_state(app->window, ready > 0 && window_get_buffer(app->window) != NULL, ready, selected);
}

static void output_state_changed(const char *path, OutputState state, const char *detail, gpointer user_data)
{
    App *app = user_data;
    window_set_output_status(app->window, path, detail,
        sessions_is_active(app->sessions, path));
    if (state == OUTPUT_FAILED)
        window_append_output(app->window, path, "error", detail);
    update_connection_status(app);
}

static void output_entry(const char *path, const char *level, const char *text, gpointer user_data)
{
    App *app = user_data;
    window_append_output(app->window, path, level, text);
}

static gboolean save_output(gboolean enabled, GError **error, gpointer user_data)
{
    App *app = user_data;
    app->redirect_output = enabled;
    sessions_set_output_enabled(app->sessions, enabled);
    return output_settings_save(enabled, error);
}

static void open_script(GFile *file, const char *display_name, gpointer user_data)
{
    App *app = user_data;
    window_open_script(app->window, file, display_name);
}

static gboolean save_editor_settings(const EditorSettings *settings, GError **error, gpointer user_data)
{
    (void)user_data;
    return editor_settings_save(settings, error);
}

static gboolean save_restore_tabs(gboolean enabled, GError **error, gpointer user_data)
{
    (void)user_data;
    return session_settings_save(enabled, error);
}

static void update_connection_status(App *app)
{
    guint selected = app->socket_paths ? g_strv_length(app->socket_paths) : 0;
    guint ready = count_ready_clients(app);
    if (selected > 1) {
        g_autofree char *label = g_strdup_printf("%u of %u ready", ready, selected);
        window_set_status(app->window, label, "Execute sends to the selected clients that are ready.", ready > 0);
    } else if (!selected) {
        window_set_status(app->window, NULL, "No target selected. Choose a client beside Execute.", FALSE);
    } else switch (sessions_get_state(app->sessions, app->socket_paths[0])) {
        case SOCKET_CLIENT_READY:
            window_set_status(app->window, ready ? "Ready" : "Starting UI",
                ready ? "Connected. Ready to execute scripts." : "Waiting for the UI helpers to connect.", ready > 0);
            break;
        case SOCKET_CLIENT_WAITING:
            window_set_status(app->window, "Not ready", "Connected. Waiting for a game to be ready.", FALSE);
            break;
        default:
            window_set_status(app->window, "Disconnected", "Waiting for a socket to become available.", FALSE);
            break;
    }
    update_execute(app);
}

static void socket_state_changed(const char *path, SocketClientState state, const char *detail, gpointer user_data)
{
    (void)detail;
    App *app = user_data;
    gboolean active = sessions_is_active(app->sessions, path);
    if (state != SOCKET_CLIENT_READY) {
        g_hash_table_remove(app->consoles, path);
        window_set_output_status(app->window, path,
            !active ? "Closed" : state == SOCKET_CLIENT_WAITING ? "Waiting for a game" : "Reconnecting…", active);
    }
    if (app->socket_paths && g_strv_contains((const char *const *)app->socket_paths, path)) update_connection_status(app);
}

static void script_result(const char *path, gint64 script_id, gboolean submitted, const char *detail, gpointer user_data)
{
    (void)script_id;
    App *app = user_data;
    if (!submitted)
        window_append_output(app->window, path, "error", detail ? detail : "Script submission failed.");
}

static void select_socket(const char *const *paths, gpointer user_data)
{
    App *app = user_data;
    g_auto(GStrv) selected = g_strdupv((char **)paths);
    g_strfreev(app->socket_paths);
    app->socket_paths = g_steal_pointer(&selected);
    if (paths[0] && !paths[1]) window_set_output_target(app->window, paths[0]);
    update_connection_status(app);
}

static gboolean refresh_profiles(gpointer user_data)
{
    App *app = user_data;
    g_auto(GStrv) names = profiles_list();
    g_auto(GStrv) sockets = profile_sockets_list("/tmp");
    sessions_update(app->sessions, (const char *const *)sockets);
    g_auto(GStrv) active = sessions_list_active(app->sessions);
    window_update_profiles(app->window, (const char *const *)names,
        (const char *const *)active);
    update_connection_status(app);
    return G_SOURCE_CONTINUE;
}

static gboolean save_launcher(const char *path, GError **error, gpointer user_data)
{
    App *app = user_data;
    if (!launcher_settings_save(path, error)) return FALSE;
    g_free(app->launcher_path);
    app->launcher_path = g_strdup(path);
    return TRUE;
}

static gboolean save_scripts_path(const char *path, GError **error, gpointer user_data)
{
    App *app = user_data;
    if (!scripts_settings_save(path, error)) return FALSE;
    g_free(app->scripts_path);
    app->scripts_path = g_strdup(path);
    window_set_scripts_path(app->window, path);
    return TRUE;
}

static const ProfileJoinTarget *profile_session(const char *name, gpointer user_data)
{
    App *app = user_data;
    g_autofree char *path = g_strdup_printf("/tmp/relapse-%s.sock", name);
    return sessions_join_target(app->sessions, path);
}

static gboolean profile_running(const char *name, gpointer user_data)
{
    App *app = user_data;
    return g_hash_table_contains(app->launches, name) || profile_is_running(name);
}

typedef struct {
    GWeakRef window;
    char *name;
} Launch;

static void launch_finished(GObject *process, GAsyncResult *result, gpointer user_data)
{
    Launch *launch = user_data;
    g_autoptr(GError) error = NULL;
    gboolean success = g_subprocess_wait_check_finish(G_SUBPROCESS(process), result, &error);
    g_autoptr(GtkWindow) window = g_weak_ref_get(&launch->window);
    App *app = window ? g_object_get_data(G_OBJECT(window), "app") : NULL;
    if (app && app->window) {
        g_hash_table_remove(app->launches, launch->name);
        refresh_profiles(app);
        if (!success) window_set_profile_launch_error(window, launch->name, error->message);
    }
    g_weak_ref_clear(&launch->window);
    g_free(launch->name);
    g_free(launch);
}

static gboolean launch_profile(const char *name, const char *place_id, const char *job_id,
                                GError **error, gpointer user_data)
{
    App *app = user_data;
    if (!app->launcher_path || !*app->launcher_path) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_NOT_FOUND, "Choose a launcher in Settings first.");
        return FALSE;
    }
    if (g_hash_table_contains(app->launches, name)) {
        g_set_error_literal(error, G_IO_ERROR, G_IO_ERROR_BUSY, "This profile is already running.");
        return FALSE;
    }
    GSubprocess *process = profile_launch(app->launcher_path, name, place_id, job_id, error);
    if (!process) return FALSE;
    g_hash_table_insert(app->launches, g_strdup(name), process);
    Launch *launch = g_new0(Launch, 1);
    g_weak_ref_init(&launch->window, app->window);
    launch->name = g_strdup(name);
    g_subprocess_wait_check_async(process, NULL, launch_finished, launch);
    refresh_profiles(app);
    return TRUE;
}

static void execute_script(gpointer user_data)
{
    App *app = user_data;
    GtkTextBuffer *buffer = window_get_buffer(app->window);
    if (!buffer || !app->socket_paths || !app->socket_paths[0])
        return;
    GtkTextIter start, end;
    gtk_text_buffer_get_bounds(buffer, &start, &end);
    g_autofree char *source = gtk_text_buffer_get_text(buffer, &start, &end, FALSE);
    g_autofree char *name = g_strdup(window_get_script_name(app->window));
    g_auto(GStrv) targets = g_strdupv(app->socket_paths);
    for (guint i = 0; targets[i]; ++i) {
        const char *failure = NULL;
        SocketClientSendResult result = sessions_can_execute(app->sessions, targets[i])
            ? sessions_execute(app->sessions, targets[i], name, source) : SOCKET_CLIENT_NOT_READY;
        switch (result) {
            case SOCKET_CLIENT_QUEUED: continue;
            case SOCKET_CLIENT_NOT_READY: failure = "Client is not ready; script was not sent."; break;
            case SOCKET_CLIENT_TOO_LARGE: failure = "Script is too large."; break;
            case SOCKET_CLIENT_BACKPRESSURE: failure = "Send queue is full — try again."; break;
            case SOCKET_CLIENT_IDS_EXHAUSTED: failure = "Restart to reset script IDs."; break;
        }
        window_append_output(app->window, targets[i], "error", failure);
        g_printerr("%s: %s\n", targets[i], failure);
    }
}

static void window_destroyed(GtkWidget *window, gpointer user_data)
{
    (void)window;
    App *app = user_data;
    app->window = NULL;
    if (app->discovery) {
        g_source_remove(app->discovery);
        app->discovery = 0;
    }
    g_clear_pointer(&app->sessions, sessions_free);
    g_hash_table_remove_all(app->dialogs);
    g_hash_table_remove_all(app->file_dialogs);
    g_hash_table_remove_all(app->consoles);
}

static void free_app(gpointer user_data)
{
    App *app = user_data;
    window_destroyed(NULL, app);
    g_free(app->scripts_path);
    g_free(app->launcher_path);
    g_strfreev(app->socket_paths);
    g_hash_table_unref(app->launches);
    g_hash_table_unref(app->consoles);
    g_hash_table_unref(app->dialogs);
    g_hash_table_unref(app->file_dialogs);
    g_free(app);
}

static void startup(GtkApplication *application, gpointer user_data)
{
    (void)application;
    (void)user_data;
    style_install(gdk_display_get_default());
}

static void activate(GtkApplication *application, gpointer user_data)
{
    (void)user_data;
    GtkWindow *existing = gtk_application_get_active_window(application);
    if (existing) {
        gtk_window_present(existing);
        return;
    }

    App *app = g_new0(App, 1);
    app->launches = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_object_unref);
    app->consoles = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, free_console_view);
    app->dialogs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)g_hash_table_unref);
    app->file_dialogs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)file_dialogs_free);
    g_autoptr(GError) settings_error = NULL;
    app->scripts_path = scripts_settings_load(&settings_error);
    if (!app->scripts_path) {
        g_printerr("Could not load script folder preference: %s\n", settings_error->message);
        app->scripts_path = scripts_directory_default();
    }
    WindowHandlers window_handlers = {
        .execute = execute_script, .open_script = open_script, .active_script_changed = update_execute,
        .editor_settings_changed = save_editor_settings, .restore_tabs_changed = save_restore_tabs,
        .output_changed = save_output, .launcher_changed = save_launcher, .scripts_changed = save_scripts_path,
        .socket_selected = select_socket, .launch_profile = launch_profile, .profile_running = profile_running,
        .profile_session = profile_session
    };
    app->window = window_new(application, app->scripts_path, &window_handlers, app);
    EditorSettings settings;
    g_clear_error(&settings_error);
    if (!editor_settings_load(&settings, &settings_error))
        g_printerr("Could not load settings: %s\n", settings_error->message);
    window_set_editor_settings(app->window, &settings);
    gboolean redirect;
    g_clear_error(&settings_error);
    if (!output_settings_load(&redirect, &settings_error))
        g_printerr("Could not load output preference: %s\n", settings_error->message);
    window_set_output_enabled(app->window, redirect);
    app->redirect_output = redirect;
    g_clear_error(&settings_error);
    if (!launcher_settings_load(&app->launcher_path, &settings_error))
        g_printerr("Could not load launcher preference: %s\n", settings_error->message);
    window_set_launcher(app->window, app->launcher_path);
    window_set_status(app->window, "Disconnected", "Waiting for a socket to become available.", FALSE);
    g_object_set_data_full(G_OBJECT(app->window), "app", app, free_app);
    g_signal_connect(app->window, "destroy", G_CALLBACK(window_destroyed), app);
    gboolean restore_tabs;
    g_clear_error(&settings_error);
    if (!session_settings_load(&restore_tabs, &settings_error))
        g_printerr("Could not load session preference: %s\n", settings_error->message);
    g_autoptr(GError) session_error = NULL;
    if (!window_start_session(app->window, restore_tabs, &session_error)) {
        g_printerr("Could not restore tabs: %s\n", session_error->message);
        g_autoptr(GtkAlertDialog) alert = gtk_alert_dialog_new("Could not restore previous tabs");
        g_autofree char *detail = g_strdup_printf("%s\nThe existing session file has been left unchanged.", session_error->message);
        gtk_alert_dialog_set_detail(alert, detail);
        gtk_alert_dialog_show(alert, app->window);
    }
    SessionHandlers session_handlers = {
        .state_changed = socket_state_changed, .output_changed = output_state_changed,
        .entry = output_entry, .result = script_result,
        .console_show = console_show, .console_title = console_title, .console_clear = console_clear,
        .console_entry = console_entry, .console_input = console_input, .console_destroy = console_destroy,
        .dialog_open = dialog_open, .dialog_close = dialog_close, .dialogs_reset = dialogs_reset,
        .ready_changed = ready_changed, .file_request = file_request
    };
    app->sessions = sessions_new(&session_handlers, app);
    sessions_set_output_enabled(app->sessions, app->redirect_output);

    refresh_profiles(app);
    app->discovery = g_timeout_add_seconds(1, refresh_profiles, app);
    gtk_window_present(app->window);
#ifdef RELAPSEGTK_UPDATE_ENABLED
    check_updates(app);
#endif
}

int app_run(int argc, char **argv)
{
    GtkApplication *application = gtk_application_new(
        "org.relapse.RelapseGtk", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(application, "startup", G_CALLBACK(startup), NULL);
    g_signal_connect(application, "activate", G_CALLBACK(activate), NULL);
    int status = g_application_run(G_APPLICATION(application), argc, argv);
    g_object_unref(application);
    return status;
}
