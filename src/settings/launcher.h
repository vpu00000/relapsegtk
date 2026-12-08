#pragma once

#include <glib.h>

/* Retain the path selected by older releases as a migration fallback. */
gboolean launcher_settings_load(char **path, GError **error);
