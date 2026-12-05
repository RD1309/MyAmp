#ifndef MYAMP_LINUX_AUDIO_H
#define MYAMP_LINUX_AUDIO_H

#include <glib.h>

typedef struct {
    char *name;
    char *label;
} AudioOutput;

typedef struct {
    gboolean playing;
    gboolean ended;
    gboolean muted;
    double volume;
    gint64 position;
} AudioStatus;

gboolean audio_probe(const char *path, guint *rate, guint *channels, gint64 *duration);
void audio_vorbis_tags(const char *path, char **title, char **artist);
gboolean audio_init(void);
void audio_shutdown(void);
gboolean audio_load(const char *path, gboolean loop);
void audio_unload(void);
gboolean audio_start(void);
void audio_pause(void);
void audio_seek(gint64 position);
void audio_loop(gboolean loop);
AudioStatus audio_status(void);
gboolean audio_take_output_lost(void);
void audio_on_change(void (*callback)(void));
void audio_set_volume(double volume, gboolean muted);
GPtrArray *audio_outputs(void);
gboolean audio_select_output(const char *name);

#endif
