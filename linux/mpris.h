#ifndef MYAMP_LINUX_MPRIS_H
#define MYAMP_LINUX_MPRIS_H

#include "tracks.h"

void mpris_configure(GApplication *application,
                     void (*command)(const char *, GVariant *),
                     GVariant *(*property)(const char *),
                     void (*set_property)(const char *, GVariant *));
void mpris_changed(void);
void mpris_seeked(gint64 position);
gboolean mpris_track_matches(const Track *track, const char *id);
GVariant *mpris_metadata(const Track *track);

#endif
