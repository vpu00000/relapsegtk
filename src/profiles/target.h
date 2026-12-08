#pragma once

/* Borrowed from the live session and valid until the next channel update.
 * The game can be known before a joinable server ID is available in job. */
typedef struct {
    char *place;
    char *job;
    char *title;
} ProfileJoinTarget;
