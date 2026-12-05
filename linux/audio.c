#include "audio.h"

#include <pulse/pulseaudio.h>
#include <string.h>

#include "../vendor/stb_vorbis.c"
#define MA_NO_DEVICE_IO
#define MA_NO_GENERATION
#define MA_NO_ENCODING
#define MINIAUDIO_IMPLEMENTATION
#include "../vendor/miniaudio.h"

#define RATE 48000
#define CHANNELS 2

static ma_engine engine;
static ma_sound sound;
static gboolean engine_ready, loaded, playing, output_lost, muted;
static double volume = 0.78;
static guint sound_rate;
static pa_threaded_mainloop *loop;
static pa_context *context;
static pa_stream *stream;
static char *selected_output;
static uint32_t routed_sink = PA_INVALID_INDEX;
static guint route_epoch;
static gboolean connected;
static void (*changed)(void);
static guint notification_id;

static gboolean dispatch_change(gpointer unused)
{
    (void)unused;
    pa_threaded_mainloop_lock(loop);
    notification_id = 0;
    pa_threaded_mainloop_unlock(loop);
    changed();
    return G_SOURCE_REMOVE;
}

static void notify_change(void)
{
    if (changed && !notification_id)
        notification_id = g_idle_add(dispatch_change, NULL);
}

void audio_on_change(void (*callback)(void))
{
    changed = callback;
}

gboolean audio_probe(const char *path, guint *rate, guint *channels, gint64 *duration)
{
    ma_decoder decoder;
    ma_uint64 frames = 0;
    if (ma_decoder_init_file(path, NULL, &decoder) != MA_SUCCESS) return FALSE;
    *rate = decoder.outputSampleRate;
    *channels = decoder.outputChannels;
    ma_decoder_get_length_in_pcm_frames(&decoder, &frames);
    *duration = *rate ? (gint64)((double)frames * G_USEC_PER_SEC / *rate) : 0;
    ma_decoder_uninit(&decoder);
    return TRUE;
}

void audio_vorbis_tags(const char *path, char **title, char **artist)
{
    stb_vorbis *file = stb_vorbis_open_filename(path, NULL, NULL);
    if (file) {
        stb_vorbis_comment tags = stb_vorbis_get_comment(file);
        for (int i = 0; i < tags.comment_list_length; i++) {
            const char *tag = tags.comment_list[i];
            if (!*title && g_ascii_strncasecmp(tag, "TITLE=", 6) == 0)
                *title = g_utf8_make_valid(tag + 6, -1);
            if (!*artist && g_ascii_strncasecmp(tag, "ARTIST=", 7) == 0)
                *artist = g_utf8_make_valid(tag + 7, -1);
        }
        stb_vorbis_close(file);
    }
}

static void output_disconnected(void);

static void context_state(pa_context *server, void *data)
{
    if (connected && !PA_CONTEXT_IS_GOOD(pa_context_get_state(server))) {
        connected = FALSE;
        output_disconnected();
    }
    pa_threaded_mainloop_signal(data, 0);
}

static void stream_state(pa_stream *output, void *data)
{
    if (connected && !PA_STREAM_IS_GOOD(pa_stream_get_state(output))) {
        connected = FALSE;
        output_disconnected();
    }
    pa_threaded_mainloop_signal(data, 0);
}

static void write_audio(pa_stream *output, size_t bytes, void *unused)
{
    void *buffer = NULL;
    (void)unused;
    if (pa_stream_begin_write(output, &buffer, &bytes) < 0) return;
    if (bytes == 0) {
        pa_stream_cancel_write(output);
        return;
    }
    memset(buffer, 0, bytes);
    if (playing) ma_engine_read_pcm_frames(&engine, buffer, bytes / (sizeof(float) * CHANNELS), NULL);
    pa_stream_write(output, buffer, bytes, NULL, 0, PA_SEEK_RELATIVE);
}

static void drop_operation(pa_operation *operation)
{
    if (operation) pa_operation_unref(operation);
}

static void wait_operation(pa_operation *operation);
static void get_default(pa_context *server, const pa_server_info *info, void *data);
static void move_to_default(pa_context *server, const pa_server_info *info, void *unused);

static gboolean stream_ready(void)
{
    return stream && pa_stream_get_state(stream) == PA_STREAM_READY;
}

static void stream_volume(pa_context *unused, const pa_sink_input_info *info, int end, void *data)
{
    (void)unused;
    (void)data;
    if (!end && info && info->has_volume) {
        double new_volume = CLAMP((double)pa_cvolume_avg(&info->volume) / PA_VOLUME_NORM, 0.0, 1.0);
        gboolean new_mute = info->mute != 0;
        if (volume != new_volume || muted != new_mute) {
            volume = new_volume;
            muted = new_mute;
            notify_change();
        }
    }
}

static void mixer_changed(pa_context *server, pa_subscription_event_type_t event, uint32_t index, void *data)
{
    (void)data;
    if (event == (PA_SUBSCRIPTION_EVENT_SINK | PA_SUBSCRIPTION_EVENT_REMOVE) && index == routed_sink) {
        output_disconnected();
        drop_operation(pa_context_get_server_info(server, move_to_default, NULL));
    } else if ((event & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SERVER && !selected_output)
        drop_operation(pa_context_get_server_info(server, move_to_default, NULL));
    else if ((event & PA_SUBSCRIPTION_EVENT_FACILITY_MASK) == PA_SUBSCRIPTION_EVENT_SINK_INPUT &&
        (event & PA_SUBSCRIPTION_EVENT_TYPE_MASK) == PA_SUBSCRIPTION_EVENT_CHANGE &&
        stream_ready() && index == pa_stream_get_index(stream))
        drop_operation(pa_context_get_sink_input_info(server, index, stream_volume, NULL));
}

static void pause_locked(void)
{
    playing = FALSE;
    if (loaded) ma_sound_stop(&sound);
    if (stream_ready()) {
        drop_operation(pa_stream_cork(stream, 1, NULL, NULL));
        drop_operation(pa_stream_flush(stream, NULL, NULL));
    }
}

static void output_disconnected(void)
{
    ++route_epoch;
    routed_sink = PA_INVALID_INDEX;
    g_clear_pointer(&selected_output, g_free);
    pause_locked();
    output_lost = TRUE;
    notify_change();
}

static void move_to_default(pa_context *server, const pa_server_info *info, void *unused)
{
    (void)unused;
    if (info && info->default_sink_name && stream_ready() && selected_output == NULL &&
        g_strcmp0(pa_stream_get_device_name(stream), info->default_sink_name) != 0)
        drop_operation(pa_context_move_sink_input_by_name(server, pa_stream_get_index(stream),
                                                          info->default_sink_name, NULL, NULL));
}

/* The server can move a stream before it reports the old sink's removal. */
static void check_previous_sink(pa_context *server, const pa_sink_info *info, int end, void *data)
{
    (void)info;
    if (end < 0 && pa_context_errno(server) == PA_ERR_NOENTITY &&
        GPOINTER_TO_UINT(data) == route_epoch && connected) {
        output_disconnected();
        if (stream_ready()) routed_sink = pa_stream_get_device_index(stream);
        drop_operation(pa_context_get_server_info(server, move_to_default, NULL));
    }
}

static void stream_moved(pa_stream *output, void *unused)
{
    uint32_t previous = routed_sink;
    uint32_t target = pa_stream_get_device_index(output);
    (void)unused;
    if (selected_output && g_strcmp0(pa_stream_get_device_name(output), selected_output) != 0) {
        output_disconnected();
        drop_operation(pa_context_get_server_info(context, move_to_default, NULL));
    } else if (!selected_output && previous != PA_INVALID_INDEX && previous != target) {
        drop_operation(pa_context_get_sink_info_by_index(context, previous, check_previous_sink,
                                                          GUINT_TO_POINTER(route_epoch)));
    }
    routed_sink = target;
}

static gboolean init_engine(void)
{
    ma_engine_config config = ma_engine_config_init();
    if (loop) return TRUE;
    config.noDevice = MA_TRUE;
    config.channels = CHANNELS;
    config.sampleRate = RATE;
    if (ma_engine_init(&config, &engine) != MA_SUCCESS) return FALSE;
    engine_ready = TRUE;
    loop = pa_threaded_mainloop_new();
    if (!loop || pa_threaded_mainloop_start(loop) < 0) {
        if (loop) pa_threaded_mainloop_free(loop);
        loop = NULL;
        ma_engine_uninit(&engine);
        engine_ready = FALSE;
        return FALSE;
    }
    return TRUE;
}

static void close_connection(void)
{
    connected = FALSE;
    routed_sink = PA_INVALID_INDEX;
    ++route_epoch;
    if (stream) {
        pa_stream_set_state_callback(stream, NULL, NULL);
        pa_stream_set_moved_callback(stream, NULL, NULL);
        pa_stream_set_write_callback(stream, NULL, NULL);
        pa_stream_disconnect(stream);
        pa_stream_unref(stream);
        stream = NULL;
    }
    if (context) {
        pa_context_set_state_callback(context, NULL, NULL);
        pa_context_disconnect(context);
        pa_context_unref(context);
        context = NULL;
    }
}

/* The decoder and its cursor survive loss of the server. Reconnect on demand. */
static gboolean connect_output(void)
{
    g_autofree char *default_output = NULL;
    pa_sample_spec spec = {PA_SAMPLE_FLOAT32NE, RATE, CHANNELS};
    pa_cvolume initial;
    pa_buffer_attr buffer = {UINT32_MAX, RATE * CHANNELS * sizeof(float) / 10,
                             UINT32_MAX, UINT32_MAX, UINT32_MAX};
    if (!init_engine()) return FALSE;
    pa_threaded_mainloop_lock(loop);
    if (connected) {
        pa_threaded_mainloop_unlock(loop);
        return TRUE;
    }
    close_connection();
    context = pa_context_new(pa_threaded_mainloop_get_api(loop), "MyAmp");
    if (!context) goto unlock_failed;
    pa_context_set_state_callback(context, context_state, loop);
    if (pa_context_connect(context, NULL, PA_CONTEXT_NOAUTOSPAWN, NULL) < 0) goto unlock_failed;
    while (pa_context_get_state(context) != PA_CONTEXT_READY) {
        if (!PA_CONTEXT_IS_GOOD(pa_context_get_state(context))) goto unlock_failed;
        pa_threaded_mainloop_wait(loop);
    }
    wait_operation(pa_context_get_server_info(context, get_default, &default_output));
    stream = pa_stream_new(context, "Music", &spec, NULL);
    if (!stream) goto unlock_failed;
    pa_stream_set_state_callback(stream, stream_state, loop);
    pa_stream_set_write_callback(stream, write_audio, NULL);
    pa_stream_set_moved_callback(stream, stream_moved, NULL);
    pa_cvolume_set(&initial, CHANNELS, (pa_volume_t)(volume * PA_VOLUME_NORM));
    if (pa_stream_connect_playback(stream, default_output, &buffer,
            PA_STREAM_START_CORKED | PA_STREAM_ADJUST_LATENCY |
            (muted ? PA_STREAM_START_MUTED : PA_STREAM_START_UNMUTED), &initial, NULL) < 0) goto unlock_failed;
    while (!stream_ready()) {
        if (!PA_STREAM_IS_GOOD(pa_stream_get_state(stream)) ||
            !PA_CONTEXT_IS_GOOD(pa_context_get_state(context))) goto unlock_failed;
        pa_threaded_mainloop_wait(loop);
    }
    pa_context_set_subscribe_callback(context, mixer_changed, NULL);
    drop_operation(pa_context_subscribe(context, PA_SUBSCRIPTION_MASK_SINK_INPUT |
                                                PA_SUBSCRIPTION_MASK_SINK |
                                                PA_SUBSCRIPTION_MASK_SERVER, NULL, NULL));
    routed_sink = pa_stream_get_device_index(stream);
    connected = TRUE;
    pa_threaded_mainloop_unlock(loop);
    return TRUE;

unlock_failed:
    close_connection();
    pa_threaded_mainloop_unlock(loop);
    return FALSE;
}

void audio_shutdown(void)
{
    if (loop) {
        pa_threaded_mainloop_lock(loop);
        close_connection();
        pa_threaded_mainloop_unlock(loop);
        pa_threaded_mainloop_stop(loop);
        if (notification_id) {
            g_source_remove(notification_id);
            notification_id = 0;
        }
        pa_threaded_mainloop_free(loop);
    }
    if (loaded) ma_sound_uninit(&sound);
    if (engine_ready) ma_engine_uninit(&engine);
    loop = NULL;
    stream = NULL;
    context = NULL;
    loaded = playing = engine_ready = output_lost = FALSE;
    g_clear_pointer(&selected_output, g_free);
}

gboolean audio_load(const char *path, gint64 duration, gboolean repeat)
{
    ma_result result;
    ma_uint64 frames = 0;
    if (!init_engine()) return FALSE;
    audio_unload();
    result = ma_sound_init_from_file(&engine, path,
             MA_SOUND_FLAG_STREAM | MA_SOUND_FLAG_NO_SPATIALIZATION, NULL, NULL, &sound);
    if (result != MA_SUCCESS) return FALSE;
    pa_threaded_mainloop_lock(loop);
    loaded = TRUE;
    sound_rate = RATE;
    ma_sound_get_data_format(&sound, NULL, NULL, &sound_rate, NULL, 0);
    if (!sound_rate) sound_rate = RATE;
    /* A streaming Vorbis decoder may not know the length found by the file probe. */
    ma_sound_get_length_in_pcm_frames(&sound, &frames);
    if (!frames && duration > 0) {
        frames = (ma_uint64)(duration * (double)sound_rate / G_USEC_PER_SEC + 0.5);
        ma_data_source_set_loop_point_in_pcm_frames(ma_sound_get_data_source(&sound), 0, frames);
    }
    ma_sound_set_looping(&sound, repeat);
    pa_threaded_mainloop_unlock(loop);
    return TRUE;
}

void audio_unload(void)
{
    if (!loaded) return;
    pa_threaded_mainloop_lock(loop);
    pause_locked();
    loaded = FALSE;
    pa_threaded_mainloop_unlock(loop);
    ma_sound_uninit(&sound);
}

gboolean audio_start(void)
{
    gboolean started = FALSE;
    if (!loaded || !connect_output()) return FALSE;
    pa_threaded_mainloop_lock(loop);
    if (loaded && stream_ready()) {
        if (ma_sound_at_end(&sound)) ma_sound_seek_to_pcm_frame(&sound, 0);
        started = ma_sound_start(&sound) == MA_SUCCESS;
        playing = started;
        if (started) {
            ++route_epoch;
            drop_operation(pa_stream_cork(stream, 0, NULL, NULL));
        }
    }
    pa_threaded_mainloop_unlock(loop);
    return started;
}

void audio_pause(void)
{
    if (!loop) return;
    pa_threaded_mainloop_lock(loop);
    pause_locked();
    pa_threaded_mainloop_unlock(loop);
}

void audio_seek(gint64 position)
{
    if (!loop) return;
    pa_threaded_mainloop_lock(loop);
    if (loaded) {
        ma_sound_seek_to_pcm_frame(&sound, (ma_uint64)(position * (double)sound_rate / G_USEC_PER_SEC));
        if (stream_ready()) drop_operation(pa_stream_flush(stream, NULL, NULL));
    }
    pa_threaded_mainloop_unlock(loop);
}

void audio_loop(gboolean repeat)
{
    if (!loop) return;
    pa_threaded_mainloop_lock(loop);
    if (loaded) ma_sound_set_looping(&sound, repeat);
    pa_threaded_mainloop_unlock(loop);
}

AudioStatus audio_status(void)
{
    AudioStatus result = {0};
    ma_uint64 cursor = 0;
    if (loop) {
        pa_threaded_mainloop_lock(loop);
        if (loaded) {
            ma_sound_get_cursor_in_pcm_frames(&sound, &cursor);
            result.position = (gint64)((double)cursor * G_USEC_PER_SEC / sound_rate);
            result.ended = ma_sound_at_end(&sound);
        }
        result.playing = playing && stream_ready();
    }
    result.volume = volume;
    result.muted = muted;
    if (loop) pa_threaded_mainloop_unlock(loop);
    return result;
}

gboolean audio_take_output_lost(void)
{
    gboolean lost;
    if (!loop) return FALSE;
    pa_threaded_mainloop_lock(loop);
    lost = output_lost;
    output_lost = FALSE;
    pa_threaded_mainloop_unlock(loop);
    return lost;
}

void audio_set_volume(double level, gboolean mute)
{
    pa_cvolume channels;
    if (loop) pa_threaded_mainloop_lock(loop);
    volume = CLAMP(level, 0.0, 1.0);
    muted = mute;
    if (stream_ready()) {
        uint32_t index = pa_stream_get_index(stream);
        pa_cvolume_set(&channels, CHANNELS, (pa_volume_t)(volume * PA_VOLUME_NORM));
        drop_operation(pa_context_set_sink_input_volume(context, index, &channels, NULL, NULL));
        drop_operation(pa_context_set_sink_input_mute(context, index, muted, NULL, NULL));
    }
    if (loop) pa_threaded_mainloop_unlock(loop);
}

static void output_free(gpointer ptr)
{
    AudioOutput *output = ptr;
    g_free(output->name);
    g_free(output->label);
    g_free(output);
}

static void collect_output(pa_context *server, const pa_sink_info *info, int end, void *data)
{
    (void)server;
    if (end || !info) {
        pa_threaded_mainloop_signal(loop, 0);
    } else {
        AudioOutput *output = g_new0(AudioOutput, 1);
        output->name = g_strdup(info->name);
        output->label = g_utf8_make_valid(info->description ? info->description : info->name, -1);
        g_ptr_array_add(data, output);
    }
}

static void wait_operation(pa_operation *operation)
{
    if (!operation) return;
    while (pa_operation_get_state(operation) == PA_OPERATION_RUNNING &&
           pa_context_get_state(context) == PA_CONTEXT_READY)
        pa_threaded_mainloop_wait(loop);
    if (pa_operation_get_state(operation) == PA_OPERATION_RUNNING) pa_operation_cancel(operation);
    pa_operation_unref(operation);
}

GPtrArray *audio_outputs(void)
{
    GPtrArray *outputs = g_ptr_array_new_with_free_func(output_free);
    if (!connect_output()) return outputs;
    pa_threaded_mainloop_lock(loop);
    wait_operation(pa_context_get_sink_info_list(context, collect_output, outputs));
    pa_threaded_mainloop_unlock(loop);
    return outputs;
}

static void get_default(pa_context *server, const pa_server_info *info, void *data)
{
    (void)server;
    if (info) *(char **)data = g_strdup(info->default_sink_name);
    pa_threaded_mainloop_signal(loop, 0);
}

static void move_finished(pa_context *server, int success, void *data)
{
    (void)server;
    *(gboolean *)data = success != 0;
    pa_threaded_mainloop_signal(loop, 0);
}

gboolean audio_select_output(const char *name)
{
    g_autofree char *target = NULL;
    char *previous;
    gboolean moved = FALSE;
    if (!connect_output()) return FALSE;
    pa_threaded_mainloop_lock(loop);
    if (!stream_ready()) goto done;
    if (name) target = g_strdup(name);
    else wait_operation(pa_context_get_server_info(context, get_default, &target));
    if (!target) goto done;
    ++route_epoch;
    previous = selected_output;
    selected_output = g_strdup(name);
    if (g_strcmp0(pa_stream_get_device_name(stream), target) == 0) moved = TRUE;
    else wait_operation(pa_context_move_sink_input_by_name(context, pa_stream_get_index(stream),
                                                          target, move_finished, &moved));
    if (moved) g_free(previous);
    else {
        g_free(selected_output);
        selected_output = previous;
    }
done:
    pa_threaded_mainloop_unlock(loop);
    return moved;
}
