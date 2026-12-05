#include <gtk/gtk.h>
#include "audio.h"
#include "tracks.h"
#include "mpris.h"

#define APP_ID "io.github.RD1309.MyAmp"
#define MAX_TRACKS 100000u

typedef enum { REPEAT_ALL, REPEAT_ONE, REPEAT_OFF } Repeat;

static GtkApplication *app;
static GtkWindow *player, *playlist;
static GtkWidget *player_box, *playlist_scroll;
static GtkLabel *song, *details, *clock_label, *status_label;
static GtkRange *seek_bar, *volume_bar;
static GtkButton *play_button;
static GtkToggleButton *shuffle_button, *mute_button, *playlist_button;
static GtkStringList *rows;
static GtkMultiSelection *selection;
static GtkCssProvider *scale_css;
static GPtrArray *tracks, *history;
static GHashTable *paths;
static Track *current;
static gboolean current_loaded, shuffle, allow_duplicates, updating, stopped = TRUE;
static gboolean restore_playlist;
static Repeat repeat = REPEAT_ALL;
static guint refresh_timer;
static GQueue imports = G_QUEUE_INIT;
static GCancellable *import_cancel;
/* A later transport command takes priority over a pending file-open request. */
static guint transport_generation;

static void refresh(void);
static void publish_state(void);
static void keep_refreshing(void);
static void next_track(gboolean start);
static void add_files(GFile **files, gsize count, gboolean autoplay);

static Track *track_at(guint index)
{
    return index < tracks->len ? g_ptr_array_index(tracks, index) : NULL;
}

static char *time_text(gint64 time)
{
    gint64 seconds = MAX(time, 0) / G_USEC_PER_SEC;
    return g_strdup_printf("%" G_GINT64_FORMAT ":%02" G_GINT64_FORMAT, seconds / 60, seconds % 60);
}

static void show_status(const char *text)
{
    gtk_label_set_text(status_label, text ? text : "");
    gtk_widget_set_visible(GTK_WIDGET(status_label), text && *text);
}

static void show_track(Track *track, const char *message)
{
    current = track;
    g_autofree char *path = track ? g_filename_display_name(track->path) : NULL;
    show_status(message);
    gtk_label_set_text(song, track ? track->label : "No track loaded");
    gtk_widget_set_tooltip_text(GTK_WIDGET(song), path);
    if (track) {
        const char *layout = track->channels == 1 ? "mono" : track->channels == 2 ? "stereo" : NULL;
        g_autofree char *channels = layout ? g_strdup(layout) : g_strdup_printf("%u channels", track->channels);
        g_autofree char *line = g_strdup_printf("%u kbps   %s   %u Hz", track->bitrate, channels, track->rate);
        gtk_label_set_text(details, line);
    } else gtk_label_set_text(details, "Drop music files or folders here");
    publish_state();
    refresh();
}

static gboolean select_track(Track *track, gboolean remember, gboolean start)
{
    current_loaded = audio_load(track->path, track->duration, repeat == REPEAT_ONE);
    if (!current_loaded) return FALSE;
    track->played = TRUE;
    if (remember && shuffle) {
        if (history->len >= 2048) g_ptr_array_remove_range(history, 0, 1024);
        g_ptr_array_add(history, track);
    }
    if (start) stopped = !audio_start();
    show_track(track, start && stopped ? "The audio output is unavailable. Press Play to retry." : NULL);
    return TRUE;
}

static void play_track(Track *track)
{
    if (track && !select_track(track, TRUE, TRUE)) {
        stopped = TRUE;
        show_track(track, "Could not read this file.");
    }
}

static void stop_playback(void)
{
    stopped = TRUE;
    audio_pause();
    audio_seek(0);
    publish_state();
    refresh();
}

static void toggle_play(void)
{
    if (!current_loaded) {
        play_track(current ? current : track_at(0));
    } else {
        AudioStatus status = audio_status();
        if (status.playing) audio_pause();
        else if (audio_start()) {
            stopped = FALSE;
            show_status(NULL);
        } else show_status("The audio output is unavailable.");
        publish_state();
        refresh();
    }
}

static void seek_to(gint64 position)
{
    if (!current_loaded || !current) return;
    position = CLAMP(position, (gint64)0, current->duration);
    audio_seek(position);
    mpris_seeked(position);
    refresh();
}

static void reset_played(void)
{
    for (guint i = 0; i < tracks->len; i++) track_at(i)->played = FALSE;
}

static gboolean advance_random(gboolean start)
{
    g_autoptr(GPtrArray) choices = g_ptr_array_new();
    guint rounds = repeat == REPEAT_ALL ? 2 : 1;
    for (guint round = 0; round < rounds; round++) {
        if (round) reset_played();
        for (guint i = 0; i < tracks->len; i++) {
            Track *track = track_at(i);
            if (!track->played) g_ptr_array_add(choices, track);
        }
        while (choices->len) {
            guint pick = g_random_int_range(0, choices->len);
            Track *track = g_ptr_array_steal_index_fast(choices, pick);
            if (select_track(track, TRUE, start)) return TRUE;
            track->played = TRUE;
            current = track;
        }
    }
    return FALSE;
}

static void advance_from(guint index, gboolean start)
{
    if (shuffle) {
        if (advance_random(start)) return;
    } else {
        for (guint tried = 0; tried < tracks->len; tried++) {
            if (index >= tracks->len) {
                if (repeat != REPEAT_ALL) break;
                index = 0;
            }
            Track *track = track_at(index++);
            if (select_track(track, TRUE, start)) return;
            current = track;
        }
    }
    stop_playback();
    if (current && !current_loaded) show_track(current, "Could not read any of the remaining files.");
    else if (!current) show_track(NULL, NULL);
}

static void next_track(gboolean start)
{
    guint index = 0;
    if (!shuffle && current && g_ptr_array_find(tracks, current, &index)) index++;
    advance_from(index, start);
}

static void previous_track(gboolean start, gboolean rewind_current)
{
    guint index;
    AudioStatus status = audio_status();
    if (rewind_current && current_loaded && status.position > 3 * G_USEC_PER_SEC) {
        seek_to(0);
        return;
    }
    while (shuffle && history->len > 1) {
        g_ptr_array_set_size(history, history->len - 1);
        if (select_track(g_ptr_array_index(history, history->len - 1), FALSE, start)) return;
    }
    if (!current || !g_ptr_array_find(tracks, current, &index)) return;
    for (guint tried = 0; tried < tracks->len; tried++) {
        if (!index && repeat != REPEAT_ALL) break;
        index = index ? index - 1 : tracks->len - 1;
        if (select_track(track_at(index), TRUE, start)) return;
    }
    if (rewind_current && current_loaded) seek_to(0);
    else stop_playback();
}

static void publish_state(void)
{
    if (player) {
        keep_refreshing();
        mpris_changed();
    }
}

static void refresh(void)
{
    AudioStatus status = audio_status();
    gint64 duration = current ? current->duration : 0;
    g_autofree char *position = NULL;
    g_autofree char *length = NULL;
    g_autofree char *time = NULL;
    if (audio_take_output_lost()) {
        transport_generation++;
        GAction *output = g_action_map_lookup_action(G_ACTION_MAP(app), "output");
        g_simple_action_set_state(G_SIMPLE_ACTION(output), g_variant_new_string(""));
        show_status("Audio output disconnected. Press Play to use the system default.");
        publish_state();
    }
    updating = TRUE;
    gtk_widget_set_sensitive(GTK_WIDGET(seek_bar), duration > 0 && current_loaded);
    if (gtk_range_get_value(seek_bar) != (duration ? CLAMP((double)status.position / duration, 0, 1) : 0))
        gtk_range_set_value(seek_bar, duration ? CLAMP((double)status.position / duration, 0, 1) : 0);
    gtk_range_set_value(volume_bar, status.volume);
    gtk_toggle_button_set_active(mute_button, status.muted);
    gtk_button_set_icon_name(play_button, status.playing ? "media-playback-pause-symbolic"
                                                        : "media-playback-start-symbolic");
    position = time_text(MIN(status.position, duration));
    length = time_text(duration);
    time = g_strdup_printf("%s / %s", position, length);
    if (g_strcmp0(gtk_label_get_text(clock_label), time))
        gtk_label_set_text(clock_label, time);
    updating = FALSE;
}

static gboolean refresh_tick(gpointer unused)
{
    AudioStatus status = audio_status();
    (void)unused;
    if (!status.playing) {
        refresh_timer = 0;
        refresh();
        return G_SOURCE_REMOVE;
    }
    if (status.ended && repeat != REPEAT_ONE) next_track(TRUE);
    else refresh();
    return G_SOURCE_CONTINUE;
}

static void audio_changed(void)
{
    refresh();
    publish_state();
}

static void keep_refreshing(void)
{
    if (!refresh_timer && audio_status().playing)
        refresh_timer = g_timeout_add(200, refresh_tick, NULL);
}

static void set_shuffle(gboolean enabled)
{
    if (shuffle == enabled) return;
    shuffle = enabled;
    reset_played();
    g_ptr_array_set_size(history, 0);
    if (current) {
        current->played = TRUE;
        g_ptr_array_add(history, current);
    }
    gtk_toggle_button_set_active(shuffle_button, enabled);
    publish_state();
}

static void set_repeat(Repeat mode)
{
    GtkWidget *button = g_object_get_data(G_OBJECT(player), "repeat");
    static const char *labels[] = {"●●", "●", "○"};
    static const char *tips[] = {"Repeat playlist", "Repeat current track", "Repeat off"};
    repeat = mode;
    audio_loop(mode == REPEAT_ONE);
    gtk_button_set_label(GTK_BUTTON(button), labels[repeat]);
    gtk_widget_set_tooltip_text(button, tips[repeat]);
    publish_state();
}

static void seek_changed(GtkRange *range, gpointer data)
{
    (void)data;
    if (!updating && current) seek_to((gint64)(current->duration * gtk_range_get_value(range)));
}

static void volume_changed(GtkRange *range, gpointer data)
{
    (void)data;
    if (!updating) {
        audio_set_volume(gtk_range_get_value(range), FALSE);
        publish_state();
    }
}

static void mute_changed(GtkToggleButton *button, gpointer data)
{
    (void)data;
    if (!updating) {
        audio_set_volume(gtk_range_get_value(volume_bar), gtk_toggle_button_get_active(button));
        publish_state();
    }
}

static void show_playlist(gboolean show)
{
    if (show) gtk_window_present(playlist);
    else gtk_widget_set_visible(GTK_WIDGET(playlist), FALSE);
    if (gtk_toggle_button_get_active(playlist_button) != show)
        gtk_toggle_button_set_active(playlist_button, show);
}

static gboolean playlist_close(GtkWindow *window, gpointer data)
{
    (void)window;
    (void)data;
    show_playlist(FALSE);
    return TRUE;
}

static gboolean player_close(GtkWindow *window, gpointer data)
{
    (void)window;
    (void)data;
    g_application_quit(G_APPLICATION(app));
    return TRUE;
}

static void toplevel_state(GdkToplevel *surface, GParamSpec *property, gpointer data)
{
    gboolean minimized = (gdk_toplevel_get_state(surface) & GDK_TOPLEVEL_STATE_MINIMIZED) != 0;
    static gboolean was_minimized;
    (void)property;
    (void)data;
    if (minimized && !was_minimized) {
        restore_playlist = gtk_widget_get_visible(GTK_WIDGET(playlist));
        if (restore_playlist) gtk_widget_set_visible(GTK_WIDGET(playlist), FALSE);
    } else if (!minimized && was_minimized && restore_playlist) {
        restore_playlist = FALSE;
        gtk_widget_set_visible(GTK_WIDGET(playlist), TRUE);
    }
    was_minimized = minimized;
}

static void player_realized(GtkWidget *widget, gpointer data)
{
    GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(widget));
    (void)data;
    if (GDK_IS_TOPLEVEL(surface))
        g_signal_connect(surface, "notify::state", G_CALLBACK(toplevel_state), NULL);
}

static void control_clicked(GtkButton *button, gpointer action)
{
    const char *name = action;
    if (strcmp(name, "repeat")) transport_generation++;
    if (!strcmp(name, "play")) toggle_play();
    else if (!strcmp(name, "stop")) stop_playback();
    else if (!strcmp(name, "next")) next_track(TRUE);
    else if (!strcmp(name, "previous")) previous_track(TRUE, TRUE);
    else if (!strcmp(name, "repeat")) set_repeat((repeat + 1) % 3);
    (void)button;
}

static void playlist_toggled(GtkToggleButton *button, gpointer unused)
{
    (void)unused;
    show_playlist(gtk_toggle_button_get_active(button));
}

static void shuffle_toggled(GtkToggleButton *button, gpointer unused)
{
    (void)unused;
    set_shuffle(gtk_toggle_button_get_active(button));
}

static void update_rows(guint first)
{
    guint old = g_list_model_get_n_items(G_LIST_MODEL(rows));
    g_autofree const char **labels = g_new0(const char *, tracks->len - first + 1);
    for (guint i = first; i < tracks->len; i++) labels[i - first] = track_at(i)->label;
    gtk_string_list_splice(rows, first, old - first, labels);
}

static void remove_selected(void)
{
    g_autoptr(GtkBitset) selected = gtk_selection_model_get_selection(GTK_SELECTION_MODEL(selection));
    guint first;
    guint current_index;
    Track *following = NULL;
    gboolean remove_current = FALSE;
    if (gtk_bitset_is_empty(selected)) return;
    first = gtk_bitset_get_minimum(selected);
    if (current && g_ptr_array_find(tracks, current, &current_index) &&
        gtk_bitset_contains(selected, current_index)) {
        for (guint i = current_index + 1; i < tracks->len; i++) {
            if (!gtk_bitset_contains(selected, i)) {
                following = track_at(i);
                break;
            }
        }
    }
    for (guint i = tracks->len; i > first; i--) {
        guint index = i - 1;
        if (gtk_bitset_contains(selected, index)) {
            Track *track = track_at(index);
            if (track == current) {
                audio_unload();
                current = NULL;
                current_loaded = FALSE;
                stopped = TRUE;
                remove_current = TRUE;
            }
            while (g_ptr_array_remove(history, track)) { }
            if (g_hash_table_lookup(paths, track->path) == track) g_hash_table_remove(paths, track->path);
            g_ptr_array_remove_index(tracks, index);
        }
    }
    /* A surviving duplicate can become the representative of its path. */
    for (guint i = first; i < tracks->len; i++) {
        Track *track = track_at(i);
        if (!g_hash_table_contains(paths, track->path)) g_hash_table_insert(paths, track->path, track);
    }
    update_rows(first);
    if (remove_current) {
        if (tracks->len && (following || shuffle || repeat == REPEAT_ALL)) {
            guint next = 0;
            if (following && !shuffle) g_ptr_array_find(tracks, following, &next);
            advance_from(next, TRUE);
        }
        else show_track(NULL, NULL);
    }
}

static gboolean playlist_key(GtkEventControllerKey *controller, guint key, guint code,
                             GdkModifierType modifiers, gpointer data)
{
    (void)controller;
    (void)code;
    (void)modifiers;
    (void)data;
    if (key == GDK_KEY_Delete || key == GDK_KEY_KP_Delete) {
        remove_selected();
        return TRUE;
    }
    return FALSE;
}

static void activate_track(GtkListView *view, guint position, gpointer data)
{
    (void)view;
    (void)data;
    transport_generation++;
    play_track(track_at(position));
}

static void reveal_file(Track *track)
{
    g_autoptr(GFile) file = g_file_new_for_path(track->path);
    g_autoptr(GFile) folder = g_file_get_parent(file);
    g_autofree char *uri = folder ? g_file_get_uri(folder) : NULL;
    if (uri && !g_app_info_launch_default_for_uri(uri, NULL, NULL))
        show_status("Could not open the track’s folder.");
}

static void dispose_popover(GtkPopover *popover, gpointer data)
{
    (void)data;
    gtk_widget_unparent(GTK_WIDGET(popover));
}

static void row_menu(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    GtkListItem *item = data;
    GtkWidget *row = gtk_list_item_get_child(item);
    guint index = gtk_list_item_get_position(item);
    GtkWidget *popover;
    GdkRectangle point = {(int)x, (int)y, 1, 1};
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GMenuItem) reveal = g_menu_item_new("Go to file location", NULL);
    (void)count;
    if (!track_at(index)) return;
    if (!gtk_selection_model_is_selected(GTK_SELECTION_MODEL(selection), index))
        gtk_selection_model_select_item(GTK_SELECTION_MODEL(selection), index, TRUE);
    g_menu_append(menu, "Remove from playlist", "app.remove");
    g_menu_item_set_action_and_target(reveal, "app.reveal", "s", track_at(index)->path);
    g_menu_append_item(menu, reveal);
    popover = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
    gtk_widget_set_parent(popover, row);
    gtk_popover_set_pointing_to(GTK_POPOVER(popover), &point);
    g_signal_connect(popover, "closed", G_CALLBACK(dispose_popover), NULL);
    gtk_popover_popup(GTK_POPOVER(popover));
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static void row_setup(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    GtkWidget *name = gtk_label_new(NULL), *length = gtk_label_new(NULL);
    GtkGesture *gesture = gtk_gesture_click_new();
    (void)factory;
    (void)data;
    gtk_label_set_xalign(GTK_LABEL(name), 0);
    gtk_label_set_ellipsize(GTK_LABEL(name), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(name, TRUE);
    gtk_widget_add_css_class(box, "track");
    gtk_box_append(GTK_BOX(box), name);
    gtk_box_append(GTK_BOX(box), length);
    gtk_list_item_set_child(item, box);
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(gesture), GDK_BUTTON_SECONDARY);
    g_signal_connect(gesture, "pressed", G_CALLBACK(row_menu), item);
    gtk_widget_add_controller(box, GTK_EVENT_CONTROLLER(gesture));
}

static void row_bind(GtkSignalListItemFactory *factory, GtkListItem *item, gpointer data)
{
    GtkWidget *box = gtk_list_item_get_child(item);
    Track *track = track_at(gtk_list_item_get_position(item));
    (void)factory;
    (void)data;
    if (track) {
        GtkWidget *name = gtk_widget_get_first_child(box);
        g_autofree char *length = time_text(track->duration);
        g_autofree char *path = g_filename_display_name(track->path);
        gtk_label_set_text(GTK_LABEL(name), track->label);
        gtk_label_set_text(GTK_LABEL(gtk_widget_get_next_sibling(name)), length);
        gtk_widget_set_tooltip_text(box, path);
    }
}

typedef struct {
    GPtrArray *files;
    gboolean autoplay, duplicates;
    guint generation;
} Import;

static void free_import(gpointer ptr)
{
    Import *batch = ptr;
    g_ptr_array_unref(batch->files);
    g_free(batch);
}

static void read_import(GTask *task, gpointer source, gpointer data, GCancellable *cancel)
{
    Import *batch = data;
    g_autoptr(GPtrArray) collected = g_ptr_array_new_with_free_func(g_free);
    g_autoptr(GPtrArray) result = g_ptr_array_new_with_free_func(track_free);
    (void)source;
    for (guint i = 0; i < batch->files->len; i++) {
        if (g_task_return_error_if_cancelled(task)) return;
        track_collect(g_ptr_array_index(batch->files, i), collected, 0, cancel);
    }
    g_ptr_array_sort(collected, track_path_compare);
    for (guint i = 0; i < collected->len; i++) {
        const char *path = g_ptr_array_index(collected, i);
        if (g_task_return_error_if_cancelled(task)) return;
        if (!batch->duplicates && i && !strcmp(path, g_ptr_array_index(collected, i - 1))) continue;
        Track *track = track_read(path);
        if (track) g_ptr_array_add(result, track);
    }
    g_task_return_pointer(task, g_steal_pointer(&result), (GDestroyNotify)g_ptr_array_unref);
}

static void start_import(void);

static void import_done(GObject *source, GAsyncResult *async, gpointer unused)
{
    GTask *task = G_TASK(async);
    Import *batch = g_task_get_task_data(task);
    g_autoptr(GPtrArray) result = g_task_propagate_pointer(task, NULL);
    guint first = tracks->len;
    Track *duplicate = NULL, *first_added = NULL;
    (void)source;
    (void)unused;
    if (!result) return;
    for (guint i = 0; i < result->len; i++) {
        Track *track = g_ptr_array_index(result, i);
        Track *existing = g_hash_table_lookup(paths, track->path);
        if (existing && !batch->duplicates) {
            if (!duplicate) duplicate = existing;
            continue;
        }
        if (tracks->len >= MAX_TRACKS) break;
        result->pdata[i] = NULL;
        if (!existing) g_hash_table_insert(paths, track->path, track);
        if (!first_added) first_added = track;
        g_ptr_array_add(tracks, track);
    }
    if (tracks->len != first) update_rows(first);
    if (batch->autoplay && batch->generation == transport_generation && (first_added || duplicate))
        play_track(first_added ? first_added : duplicate);
    else if (!first_added && !duplicate) show_status("No supported local audio files were added.");
    publish_state();
    g_clear_object(&import_cancel);
    start_import();
}

static void start_import(void)
{
    Import *batch = g_queue_pop_head(&imports);
    if (!batch) return;
    import_cancel = g_cancellable_new();
    g_autoptr(GTask) task = g_task_new(NULL, import_cancel, import_done, NULL);
    g_task_set_task_data(task, batch, free_import);
    g_task_run_in_thread(task, read_import);
}

static void add_files(GFile **files, gsize count, gboolean autoplay)
{
    if (count == 1 && !allow_duplicates && !import_cancel) {
        g_autofree char *path = g_file_get_path(files[0]);
        Track *existing = path ? g_hash_table_lookup(paths, path) : NULL;
        if (existing) {
            if (autoplay) play_track(existing);
            return;
        }
    }
    Import *batch = g_new0(Import, 1);
    batch->files = g_ptr_array_new_with_free_func(g_object_unref);
    batch->autoplay = autoplay;
    batch->generation = transport_generation;
    batch->duplicates = allow_duplicates;
    for (gsize i = 0; i < count; i++) g_ptr_array_add(batch->files, g_object_ref(files[i]));
    g_queue_push_tail(&imports, batch);
    if (!import_cancel) start_import();
}

static gboolean drop_files(GtkDropTarget *target, const GValue *value, double x, double y, gpointer data)
{
    GdkFileList *files = g_value_get_boxed(value);
    g_autoptr(GPtrArray) list = g_ptr_array_new();
    (void)target;
    (void)x;
    (void)y;
    (void)data;
    if (!files) return FALSE;
    for (GSList *item = gdk_file_list_get_files(files); item; item = item->next)
        g_ptr_array_add(list, item->data);
    add_files((GFile **)list->pdata, list->len, FALSE);
    return TRUE;
}

static void add_drop_target(GtkWidget *widget)
{
    GtkDropTarget *target = gtk_drop_target_new(GDK_TYPE_FILE_LIST, GDK_ACTION_COPY);
    g_signal_connect(target, "drop", G_CALLBACK(drop_files), NULL);
    gtk_widget_add_controller(widget, GTK_EVENT_CONTROLLER(target));
}

static void file_dialog_done(GObject *dialog, GAsyncResult *result, gpointer folder)
{
    g_autoptr(GListModel) model = folder
        ? gtk_file_dialog_select_multiple_folders_finish(GTK_FILE_DIALOG(dialog), result, NULL)
        : gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(dialog), result, NULL);
    if (model) {
        g_autoptr(GPtrArray) list = g_ptr_array_new_with_free_func(g_object_unref);
        for (guint i = 0; i < g_list_model_get_n_items(model); i++)
            g_ptr_array_add(list, g_list_model_get_item(model, i));
        add_files((GFile **)list->pdata, list->len, FALSE);
    }
}

static void apply_scale(int scale)
{
    g_autofree char *css = g_strdup_printf(".myamp {font-size: %dpx;} "
        ".myamp button {min-width: %dpx; min-height: %dpx;} .track {padding: %dpx %dpx;}",
        14 * scale / 100, 25 * scale / 100, 25 * scale / 100, 4 * scale / 100, 8 * scale / 100);
    gtk_css_provider_load_from_string(scale_css, css);
    gtk_window_set_default_size(player, 460 * scale / 100, -1);
    gtk_window_set_default_size(playlist, 580 * scale / 100, 400 * scale / 100);
    gtk_widget_set_size_request(player_box, 350 * scale / 100, -1);
}

static void action_activate(GSimpleAction *action, GVariant *parameter, gpointer data)
{
    const char *name = g_action_get_name(G_ACTION(action));
    (void)data;
    if (!strcmp(name, "remove")) remove_selected();
    else if (!strcmp(name, "reveal")) {
        Track *track = g_hash_table_lookup(paths, g_variant_get_string(parameter, NULL));
        if (track) reveal_file(track);
    } else if (!strcmp(name, "duplicates")) {
        allow_duplicates = !allow_duplicates;
        g_simple_action_set_state(action, g_variant_new_boolean(allow_duplicates));
    } else if (!strcmp(name, "scale")) {
        int value = g_variant_get_int32(parameter);
        if (value >= 50 && value <= 200) {
            apply_scale(value);
            g_simple_action_set_state(action, parameter);
        }
    } else if (!strcmp(name, "output")) {
        const char *output = g_variant_get_string(parameter, NULL);
        if (audio_select_output(*output ? output : NULL)) {
            g_simple_action_set_state(action, parameter);
            show_status(NULL);
        } else show_status("Could not open the selected audio output.");
    } else {
        g_autoptr(GtkFileDialog) dialog = gtk_file_dialog_new();
        if (!strcmp(name, "folders"))
            gtk_file_dialog_select_multiple_folders(dialog, player, NULL, file_dialog_done, GINT_TO_POINTER(1));
        else
            gtk_file_dialog_open_multiple(dialog, player, NULL, file_dialog_done, NULL);
    }
}

static void player_menu(GtkGestureClick *gesture, int count, double x, double y, gpointer data)
{
    static const int scales[] = {50, 75, 100, 125, 150, 200};
    GtkWidget *widget = data, *popover;
    GdkRectangle point = {(int)x, (int)y, 1, 1};
    g_autoptr(GMenu) menu = g_menu_new();
    g_autoptr(GMenu) scale = g_menu_new();
    g_autoptr(GMenu) outputs = g_menu_new();
    g_autoptr(GPtrArray) devices = audio_outputs();
    (void)count;
    g_menu_append(menu, "Add files…", "app.files");
    g_menu_append(menu, "Add folders…", "app.folders");
    g_menu_append(menu, "Allow duplicates", "app.duplicates");
    for (guint i = 0; i < G_N_ELEMENTS(scales); i++) {
        g_autofree char *label = g_strdup_printf("%d%%", scales[i]);
        g_autoptr(GMenuItem) item = g_menu_item_new(label, NULL);
        g_menu_item_set_action_and_target(item, "app.scale", "i", scales[i]);
        g_menu_append_item(scale, item);
    }
    g_menu_append_submenu(menu, "Scale", G_MENU_MODEL(scale));
    {
        g_autoptr(GMenuItem) item = g_menu_item_new("System default", NULL);
        g_menu_item_set_action_and_target(item, "app.output", "s", "");
        g_menu_append_item(outputs, item);
    }
    for (guint i = 0; i < devices->len; i++) {
        AudioOutput *output = g_ptr_array_index(devices, i);
        g_autoptr(GMenuItem) item = g_menu_item_new(output->label, NULL);
        g_menu_item_set_action_and_target(item, "app.output", "s", output->name);
        g_menu_append_item(outputs, item);
    }
    g_menu_append_submenu(menu, "Audio output", G_MENU_MODEL(outputs));
    popover = gtk_popover_menu_new_from_model(G_MENU_MODEL(menu));
    gtk_widget_set_parent(popover, widget);
    gtk_popover_set_pointing_to(GTK_POPOVER(popover), &point);
    g_signal_connect(popover, "closed", G_CALLBACK(dispose_popover), NULL);
    gtk_popover_popup(GTK_POPOVER(popover));
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
}

static GtkWidget *make_button(GtkBox *box, const char *icon, const char *tip, const char *action)
{
    GtkWidget *button = icon ? gtk_button_new_from_icon_name(icon) : gtk_button_new();
    gtk_widget_set_tooltip_text(button, tip);
    gtk_box_append(box, button);
    g_signal_connect(button, "clicked", G_CALLBACK(control_clicked), (gpointer)action);
    return button;
}

static GtkToggleButton *make_toggle(GtkBox *box, const char *icon, const char *tip, GCallback callback)
{
    GtkWidget *button = gtk_toggle_button_new();
    gtk_button_set_icon_name(GTK_BUTTON(button), icon);
    gtk_widget_set_tooltip_text(button, tip);
    gtk_box_append(box, button);
    g_signal_connect(button, "toggled", callback, NULL);
    return GTK_TOGGLE_BUTTON(button);
}

static GtkRange *make_slider(GtkBox *box, const char *label, double step)
{
    GtkWidget *widget = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0, 1, step);
    gtk_accessible_update_property(GTK_ACCESSIBLE(widget), GTK_ACCESSIBLE_PROPERTY_LABEL, label, -1);
    gtk_scale_set_draw_value(GTK_SCALE(widget), FALSE);
    gtk_widget_set_hexpand(widget, TRUE);
    gtk_box_append(box, widget);
    return GTK_RANGE(widget);
}

static void create_windows(void)
{
    static const char css[] =
        "window.myamp {background: #1c1f22; color: #dbe0dd;}"
        ".display {background: #0c1112; color: #89eb9d; padding: 8px;}"
        ".song {font-family: monospace; font-weight: bold; font-size: 1.15em;}"
        ".controls button:checked {background: #265e40; color: #b7ffc1;}"
        ".queue {background: #0c1112; color: #89eb9d;}"
        ".queue row:nth-child(even) {background: #141a1a;}"
        ".queue row:selected {background: #265e40; color: white;}"
        "scale highlight {background: #318453;} scrollbar slider {background: #318453;}";
    static const GActionEntry actions[] = {
        {"files", action_activate, NULL, NULL, NULL, {0}},
        {"folders", action_activate, NULL, NULL, NULL, {0}},
        {"remove", action_activate, NULL, NULL, NULL, {0}},
        {"reveal", action_activate, "s", NULL, NULL, {0}},
        {"duplicates", action_activate, NULL, "false", NULL, {0}},
        {"scale", action_activate, "i", "100", NULL, {0}},
        {"output", action_activate, "s", "''", NULL, {0}},
    };
    g_autoptr(GtkCssProvider) skin = gtk_css_provider_new();
    GtkWidget *display, *controls, *volume_row, *list, *repeat_button;
    GtkListItemFactory *factory = gtk_signal_list_item_factory_new();
    GtkGesture *menu = gtk_gesture_click_new();
    GtkEventController *keys = gtk_event_controller_key_new();
    player = GTK_WINDOW(gtk_application_window_new(app));
    playlist = GTK_WINDOW(gtk_application_window_new(app));
    gtk_window_set_title(player, "MyAmp " MYAMP_VERSION);
    gtk_window_set_title(playlist, "MyAmp Playlist");
    gtk_window_set_icon_name(player, APP_ID);
    gtk_window_set_icon_name(playlist, APP_ID);
    gtk_widget_add_css_class(GTK_WIDGET(player), "myamp");
    gtk_widget_add_css_class(GTK_WIDGET(playlist), "myamp");
    gtk_css_provider_load_from_string(skin, css);
    gtk_style_context_add_provider_for_display(gtk_widget_get_display(GTK_WIDGET(player)),
        GTK_STYLE_PROVIDER(skin), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    scale_css = gtk_css_provider_new();
    gtk_style_context_add_provider_for_display(gtk_widget_get_display(GTK_WIDGET(player)),
        GTK_STYLE_PROVIDER(scale_css), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 1);
    player_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 5);
    gtk_widget_set_margin_top(player_box, 8);
    gtk_widget_set_margin_bottom(player_box, 8);
    gtk_widget_set_margin_start(player_box, 8);
    gtk_widget_set_margin_end(player_box, 8);
    gtk_window_set_child(player, player_box);
    display = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_add_css_class(display, "display");
    gtk_box_append(GTK_BOX(player_box), display);
    song = GTK_LABEL(gtk_label_new("No track loaded"));
    gtk_label_set_xalign(song, 0);
    gtk_label_set_ellipsize(song, PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(GTK_WIDGET(song), "song");
    gtk_box_append(GTK_BOX(display), GTK_WIDGET(song));
    details = GTK_LABEL(gtk_label_new("Drop music files or folders here"));
    gtk_label_set_xalign(details, 0);
    gtk_box_append(GTK_BOX(display), GTK_WIDGET(details));
    seek_bar = make_slider(GTK_BOX(player_box), "Track position", 0.005);
    g_signal_connect(seek_bar, "value-changed", G_CALLBACK(seek_changed), NULL);
    clock_label = GTK_LABEL(gtk_label_new("0:00 / 0:00"));
    gtk_label_set_xalign(clock_label, 1);
    gtk_box_append(GTK_BOX(player_box), GTK_WIDGET(clock_label));
    controls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_box_set_homogeneous(GTK_BOX(controls), TRUE);
    gtk_widget_add_css_class(controls, "controls");
    gtk_box_append(GTK_BOX(player_box), controls);
    make_button(GTK_BOX(controls), "media-skip-backward-symbolic", "Previous", "previous");
    play_button = GTK_BUTTON(make_button(GTK_BOX(controls), "media-playback-start-symbolic", "Play / Pause", "play"));
    make_button(GTK_BOX(controls), "media-playback-stop-symbolic", "Stop", "stop");
    make_button(GTK_BOX(controls), "media-skip-forward-symbolic", "Next", "next");
    shuffle_button = make_toggle(GTK_BOX(controls), "media-playlist-shuffle-symbolic", "Shuffle", G_CALLBACK(shuffle_toggled));
    repeat_button = make_button(GTK_BOX(controls), NULL, "Repeat playlist", "repeat");
    g_object_set_data(G_OBJECT(player), "repeat", repeat_button);
    playlist_button = make_toggle(GTK_BOX(controls), "view-list-symbolic", "Playlist", G_CALLBACK(playlist_toggled));
    volume_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 3);
    gtk_box_append(GTK_BOX(player_box), volume_row);
    mute_button = make_toggle(GTK_BOX(volume_row), "audio-volume-muted-symbolic", "Mute", G_CALLBACK(mute_changed));
    volume_bar = make_slider(GTK_BOX(volume_row), "MyAmp volume", 0.01);
    g_signal_connect(volume_bar, "value-changed", G_CALLBACK(volume_changed), NULL);
    status_label = GTK_LABEL(gtk_label_new(NULL));
    gtk_label_set_wrap(status_label, TRUE);
    gtk_box_append(GTK_BOX(player_box), GTK_WIDGET(status_label));
    show_status(NULL);
    rows = gtk_string_list_new(NULL);
    selection = gtk_multi_selection_new(G_LIST_MODEL(rows));
    g_signal_connect(factory, "setup", G_CALLBACK(row_setup), NULL);
    g_signal_connect(factory, "bind", G_CALLBACK(row_bind), NULL);
    list = gtk_list_view_new(GTK_SELECTION_MODEL(selection), factory);
    gtk_widget_add_css_class(list, "queue");
    g_signal_connect(list, "activate", G_CALLBACK(activate_track), NULL);
    g_signal_connect(keys, "key-pressed", G_CALLBACK(playlist_key), NULL);
    gtk_widget_add_controller(list, keys);
    playlist_scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(playlist_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(playlist_scroll), list);
    gtk_window_set_child(playlist, playlist_scroll);
    g_action_map_add_action_entries(G_ACTION_MAP(app), actions, G_N_ELEMENTS(actions), NULL);
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(menu), GDK_BUTTON_SECONDARY);
    g_signal_connect(menu, "pressed", G_CALLBACK(player_menu), player_box);
    gtk_widget_add_controller(player_box, GTK_EVENT_CONTROLLER(menu));
    add_drop_target(GTK_WIDGET(player));
    add_drop_target(GTK_WIDGET(playlist));
    g_signal_connect(player, "close-request", G_CALLBACK(player_close), NULL);
    g_signal_connect(player, "realize", G_CALLBACK(player_realized), NULL);
    g_signal_connect(playlist, "close-request", G_CALLBACK(playlist_close), NULL);
    apply_scale(100);
    set_repeat(REPEAT_ALL);
    refresh();
}

static void activate(GtkApplication *application, gpointer data)
{
    (void)application;
    (void)data;
    if (!player) {
        create_windows();
        show_playlist(TRUE);
    }
    gtk_window_present(player);
}

static void open_files(GApplication *application, GFile **files, int count, const char *hint, gpointer data)
{
    (void)hint;
    activate(GTK_APPLICATION(application), data);
    add_files(files, count, TRUE);
}

static void media_command(const char *method, GVariant *args)
{
    AudioStatus status = audio_status();
    if (strcmp(method, "OpenUri") && strcmp(method, "Raise")) transport_generation++;
    if (!strcmp(method, "PlayPause")) toggle_play();
    else if (!strcmp(method, "Play") && !status.playing) toggle_play();
    else if (!strcmp(method, "Pause") && status.playing) toggle_play();
    else if (!strcmp(method, "Stop")) stop_playback();
    else if (!strcmp(method, "Next")) next_track(status.playing);
    else if (!strcmp(method, "Previous")) previous_track(status.playing, FALSE);
    else if (!strcmp(method, "Raise")) gtk_window_present(player);
    else if (!strcmp(method, "Quit")) g_application_quit(G_APPLICATION(app));
    else if (!strcmp(method, "Seek")) {
        gint64 offset;
        g_variant_get(args, "(x)", &offset);
        if (current && current_loaded) {
            if (offset > current->duration - status.position) next_track(status.playing);
            else seek_to(status.position + MAX(offset, -status.position));
        }
    } else if (!strcmp(method, "SetPosition")) {
        const char *id;
        gint64 position;
        g_variant_get(args, "(&ox)", &id, &position);
        if (current && position >= 0 && position <= current->duration && mpris_track_matches(current, id))
            seek_to(position);
    } else if (!strcmp(method, "OpenUri")) {
        const char *uri;
        g_variant_get(args, "(&s)", &uri);
        g_autoptr(GFile) file = g_file_new_for_uri(uri);
        add_files(&file, 1, TRUE);
    }
}

static GVariant *media_property(const char *name)
{
    AudioStatus status = audio_status();
    if (!strcmp(name, "PlaybackStatus")) return g_variant_new_string(status.playing ? "Playing" : stopped ? "Stopped" : "Paused");
    if (!strcmp(name, "LoopStatus")) return g_variant_new_string(repeat == REPEAT_ONE ? "Track" : repeat == REPEAT_ALL ? "Playlist" : "None");
    if (!strcmp(name, "Shuffle")) return g_variant_new_boolean(shuffle);
    if (!strcmp(name, "Volume")) return g_variant_new_double(status.muted ? 0 : status.volume);
    if (!strcmp(name, "Position")) return g_variant_new_int64(status.position);
    if (!strcmp(name, "Metadata")) return mpris_metadata(current);
    if (!strcmp(name, "CanPlay") || !strcmp(name, "CanGoNext") || !strcmp(name, "CanGoPrevious"))
        return g_variant_new_boolean(tracks->len > 0);
    return g_variant_new_boolean(current_loaded);
}

static void media_set(const char *name, GVariant *value)
{
    if (!strcmp(name, "LoopStatus")) {
        const char *mode = g_variant_get_string(value, NULL);
        set_repeat(!strcmp(mode, "Track") ? REPEAT_ONE : !strcmp(mode, "Playlist") ? REPEAT_ALL : REPEAT_OFF);
    } else if (!strcmp(name, "Shuffle")) set_shuffle(g_variant_get_boolean(value));
    else if (!strcmp(name, "Volume")) {
        audio_set_volume(g_variant_get_double(value), FALSE);
        refresh();
        publish_state();
    }
}

int main(int argc, char **argv)
{
    int result;
    app = gtk_application_new(APP_ID, G_APPLICATION_HANDLES_OPEN);
    tracks = g_ptr_array_new_with_free_func(track_free);
    history = g_ptr_array_new();
    paths = g_hash_table_new(g_str_hash, g_str_equal);
    g_signal_connect(app, "activate", G_CALLBACK(activate), NULL);
    g_signal_connect(app, "open", G_CALLBACK(open_files), NULL);
    audio_on_change(audio_changed);
    mpris_configure(G_APPLICATION(app), media_command, media_property, media_set);
    result = g_application_run(G_APPLICATION(app), argc, argv);
    if (import_cancel) g_cancellable_cancel(import_cancel);
    g_clear_object(&import_cancel);
    g_queue_clear_full(&imports, free_import);
    if (refresh_timer) g_source_remove(refresh_timer);
    audio_shutdown();
    g_clear_object(&scale_css);
    g_object_unref(app);
    g_hash_table_unref(paths);
    g_ptr_array_unref(history);
    g_ptr_array_unref(tracks);
    return result;
}
