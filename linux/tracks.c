#define _POSIX_C_SOURCE 200809L
#include "tracks.h"
#include "audio.h"

#include <glib/gstdio.h>
#include <stdio.h>
#include <string.h>

static const char *extension(const char *path)
{
    const char *dot = strrchr(path, '.');
    return dot ? dot : "";
}

static gboolean is_audio(const char *path)
{
    const char *ext = extension(path);
    return !g_ascii_strcasecmp(ext, ".mp3") || !g_ascii_strcasecmp(ext, ".ogg") ||
           !g_ascii_strcasecmp(ext, ".wav") || !g_ascii_strcasecmp(ext, ".flac");
}

static guint32 tag_number(const unsigned char *p, gboolean synchsafe)
{
    guint32 value = 0;
    for (unsigned i = 0; i < 4; i++)
        value = (value << (synchsafe ? 7 : 8)) | (p[i] & (synchsafe ? 0x7f : 0xff));
    return value;
}

static char *decode_tag(const unsigned char *data, gsize size)
{
    static const char *encodings[] = {"WINDOWS-1252", "UTF-16", "UTF-16BE", "UTF-8"};
    char *text;
    if (size < 2 || data[0] >= G_N_ELEMENTS(encodings)) return NULL;
    if ((data[0] == 1 || data[0] == 2) && (size - 1) % 2) size--;
    text = g_convert((const char *)data + 1, size - 1, "UTF-8", encodings[data[0]],
                     NULL, NULL, NULL);
    if (text && *g_strstrip(text) == '\0') g_clear_pointer(&text, g_free);
    return text;
}

static void mp3_tags(const char *path, char **title, char **artist)
{
    FILE *file = g_fopen(path, "rb");
    unsigned char header[10], frame[10], tail[128];
    if (!file) return;
    if (fread(header, 1, sizeof header, file) == sizeof header &&
        memcmp(header, "ID3", 3) == 0 && (header[3] == 3 || header[3] == 4) &&
        (header[5] & 0xC0) == 0) {
        guint32 left = MIN(tag_number(header + 6, TRUE), 16u * 1024u * 1024u);
        while ((!*title || !*artist) && left >= sizeof frame &&
               fread(frame, 1, sizeof frame, file) == sizeof frame && frame[0]) {
            guint32 bytes = tag_number(frame + 4, header[3] == 4);
            char **field = NULL;
            left -= sizeof frame;
            if (!bytes || bytes > left) break;
            if (!frame[9]) {
                if (!*title && memcmp(frame, "TIT2", 4) == 0) field = title;
                if (!*artist && memcmp(frame, "TPE1", 4) == 0) field = artist;
            }
            if (field && bytes <= 65536) {
                g_autofree unsigned char *data = g_malloc(bytes);
                if (fread(data, 1, bytes, file) != bytes) break;
                *field = decode_tag(data, bytes);
            } else if (fseeko(file, bytes, SEEK_CUR) != 0) break;
            left -= bytes;
        }
    }
    if ((!*title || !*artist) && fseeko(file, -128, SEEK_END) == 0 &&
        fread(tail, 1, sizeof tail, file) == sizeof tail && memcmp(tail, "TAG", 3) == 0) {
        unsigned char field[31] = {0};
        if (!*title) {
            memcpy(field + 1, tail + 3, 30);
            *title = decode_tag(field, sizeof field);
        }
        if (!*artist) {
            memcpy(field + 1, tail + 33, 30);
            *artist = decode_tag(field, sizeof field);
        }
    }
    fclose(file);
}

Track *track_read(const char *path)
{
    static guint64 next_id;
    Track *track = g_new0(Track, 1);
    GStatBuf file_stat;
    if (!audio_probe(path, &track->rate, &track->channels, &track->duration)) {
        track_free(track);
        return NULL;
    }
    track->id = ++next_id;
    track->path = g_strdup(path);
    if (!g_ascii_strcasecmp(extension(path), ".mp3")) mp3_tags(path, &track->title, &track->artist);
    else if (!g_ascii_strcasecmp(extension(path), ".ogg"))
        audio_vorbis_tags(path, &track->title, &track->artist);
    if (!track->title || !*track->title) {
        char *dot;
        g_free(track->title);
        track->title = g_filename_display_basename(path);
        dot = strrchr(track->title, '.');
        if (dot && dot != track->title) *dot = '\0';
    }
    track->label = track->artist && *track->artist
        ? g_strdup_printf("%s — %s", track->artist, track->title) : g_strdup(track->title);
    if (track->duration && g_stat(path, &file_stat) == 0)
        track->bitrate = (guint)((double)file_stat.st_size * 8000 / track->duration);
    return track;
}

void track_free(gpointer ptr)
{
    Track *track = ptr;
    if (!track) return;
    g_free(track->path);
    g_free(track->title);
    g_free(track->artist);
    g_free(track->label);
    g_free(track);
}

void track_collect(GFile *file, GPtrArray *paths, unsigned depth, GCancellable *cancel)
{
    GFileType type;
    g_autoptr(GFileEnumerator) children = NULL;
    if (depth > 64 || paths->len >= 100000 || !g_file_is_native(file)) return;
    type = g_file_query_file_type(file, G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel);
    if (type == G_FILE_TYPE_REGULAR || type == G_FILE_TYPE_SYMBOLIC_LINK) {
        g_autofree char *path = g_file_get_path(file);
        if (path && is_audio(path) && g_file_test(path, G_FILE_TEST_IS_REGULAR))
            g_ptr_array_add(paths, g_steal_pointer(&path));
        return;
    }
    if (type != G_FILE_TYPE_DIRECTORY) return;
    children = g_file_enumerate_children(file, G_FILE_ATTRIBUTE_STANDARD_NAME,
                                        G_FILE_QUERY_INFO_NOFOLLOW_SYMLINKS, cancel, NULL);
    if (!children) return;
    while (paths->len < 100000) {
        GFile *child = NULL;
        if (!g_file_enumerator_iterate(children, NULL, &child, cancel, NULL) || !child) break;
        track_collect(child, paths, depth + 1, cancel);
    }
}

gint track_path_compare(gconstpointer a, gconstpointer b)
{
    const char *one = *(const char *const *)a;
    const char *two = *(const char *const *)b;
    int folded = g_ascii_strcasecmp(one, two);
    return folded ? folded : strcmp(one, two);
}
