#ifndef MYAMP_LINUX_TRACKS_H
#define MYAMP_LINUX_TRACKS_H

#include <gio/gio.h>

typedef struct {
    char *path;
    char *title;
    char *artist;
    char *label;
    guint64 id;
    guint rate, channels, bitrate;
    gint64 duration;
    gboolean played;
} Track;

Track *track_read(const char *path);
void track_free(gpointer ptr);
void track_collect(GFile *file, GPtrArray *paths, unsigned depth, GCancellable *cancel);
gint track_path_compare(gconstpointer a, gconstpointer b);

#endif
