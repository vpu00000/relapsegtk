#pragma once

#include <gtk/gtk.h>
#include <json-glib/json-glib.h>

typedef struct FileDialogs FileDialogs;
typedef void (*FileDialogResult)(JsonObject *result, gpointer user_data);

FileDialogs *file_dialogs_new(GtkWindow *parent, FileDialogResult result,
                             gpointer user_data, GDestroyNotify destroy);
void file_dialogs_request(FileDialogs *dialogs, JsonObject *request);
void file_dialogs_free(FileDialogs *dialogs);
