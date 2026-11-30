#pragma once

#include "client.h"
#include "socket/bridge.h"
#include "socket/console.h"
#include "socket/dialogs.h"

typedef struct Sessions Sessions;
typedef struct {
    void (*state_changed)(const char *path, SocketClientState state, const char *detail, gpointer user_data);
    void (*output_changed)(const char *path, OutputState state, const char *detail, gpointer user_data);
    void (*entry)(const char *path, const char *level, const char *text, gpointer user_data);
    void (*result)(const char *path, gint64 id, gboolean submitted, const char *detail, gpointer user_data);
    void (*console_show)(const char *path, gboolean visible, gpointer user_data);
    void (*console_title)(const char *path, const char *title, gpointer user_data);
    void (*console_clear)(const char *path, gpointer user_data);
    void (*console_destroy)(const char *path, gpointer user_data);
    void (*console_entry)(const char *path, const char *level, const char *text, gpointer user_data);
    void (*console_input)(const char *path, gint64 id, gpointer user_data);
    void (*dialog_open)(const char *path, gint64 id, const char *title, const char *text,
                        const char *const *buttons, const char *icon, guint default_button, gpointer user_data);
    void (*dialog_close)(const char *path, gint64 id, gpointer user_data);
    void (*dialogs_reset)(const char *path, gpointer user_data);
    void (*ready_changed)(const char *path, gpointer user_data);
    void (*file_request)(const char *path, JsonObject *request, gpointer user_data);
} SessionHandlers;

Sessions *sessions_new(const SessionHandlers *handlers, gpointer user_data);
void sessions_update(Sessions *sessions, const char *const *paths);
char **sessions_list_active(Sessions *sessions);
gboolean sessions_is_active(Sessions *sessions, const char *path);
const ProfileJoinTarget *sessions_join_target(Sessions *sessions, const char *path);
void sessions_set_output_enabled(Sessions *sessions, gboolean enabled);
SocketClientState sessions_get_state(Sessions *sessions, const char *path);
gboolean sessions_can_execute(Sessions *sessions, const char *path);
SocketClientSendResult sessions_execute(Sessions *sessions, const char *path, const char *name, const char *source);
void sessions_console_input(Sessions *sessions, const char *path, gint64 id, const char *text);
void sessions_console_closed(Sessions *sessions, const char *path);
void sessions_dialog_choice(Sessions *sessions, const char *path, gint64 id, guint choice);
void sessions_file_result(Sessions *sessions, const char *path, JsonObject *result);
void sessions_free(Sessions *sessions);
