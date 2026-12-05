#include "mpris.h"
#include <string.h>

#define OBJECT "/org/mpris/MediaPlayer2"
#define ROOT "org.mpris.MediaPlayer2"
#define PLAYER ROOT ".Player"

static const char xml[] =
    "<node>"
    "<interface name='" ROOT "'>"
    "<method name='Raise'/><method name='Quit'/>"
    "<property name='CanQuit' type='b' access='read'/>"
    "<property name='CanRaise' type='b' access='read'/>"
    "<property name='HasTrackList' type='b' access='read'/>"
    "<property name='Identity' type='s' access='read'/>"
    "<property name='DesktopEntry' type='s' access='read'/>"
    "<property name='SupportedUriSchemes' type='as' access='read'/>"
    "<property name='SupportedMimeTypes' type='as' access='read'/>"
    "</interface>"
    "<interface name='" PLAYER "'>"
    "<method name='Next'/><method name='Previous'/><method name='Pause'/>"
    "<method name='PlayPause'/><method name='Stop'/><method name='Play'/>"
    "<method name='Seek'><arg type='x' direction='in'/></method>"
    "<method name='SetPosition'><arg type='o' direction='in'/><arg type='x' direction='in'/></method>"
    "<method name='OpenUri'><arg type='s' direction='in'/></method>"
    "<signal name='Seeked'><arg type='x'/></signal>"
    "<property name='PlaybackStatus' type='s' access='read'/>"
    "<property name='LoopStatus' type='s' access='readwrite'/>"
    "<property name='Rate' type='d' access='readwrite'/>"
    "<property name='Shuffle' type='b' access='readwrite'/>"
    "<property name='Metadata' type='a{sv}' access='read'/>"
    "<property name='Volume' type='d' access='readwrite'/>"
    "<property name='Position' type='x' access='read'><annotation name='org.freedesktop.DBus.Property.EmitsChangedSignal' value='false'/></property>"
    "<property name='MinimumRate' type='d' access='read'/>"
    "<property name='MaximumRate' type='d' access='read'/>"
    "<property name='CanGoNext' type='b' access='read'/>"
    "<property name='CanGoPrevious' type='b' access='read'/>"
    "<property name='CanPlay' type='b' access='read'/>"
    "<property name='CanPause' type='b' access='read'/>"
    "<property name='CanSeek' type='b' access='read'/>"
    "<property name='CanControl' type='b' access='read'/>"
    "</interface></node>";

static void (*command_handler)(const char *, GVariant *);
static GVariant *(*property_handler)(const char *);
static void (*set_handler)(const char *, GVariant *);
static GDBusConnection *bus;
static GDBusNodeInfo *node;
static guint registration[2], owner;
static GHashTable *snapshot;

static char *track_id(const Track *track)
{
    return track ? g_strdup_printf(OBJECT "/track/%" G_GUINT64_FORMAT, track->id)
                 : g_strdup(OBJECT "/TrackList/NoTrack");
}

gboolean mpris_track_matches(const Track *track, const char *id)
{
    g_autofree char *expected = track_id(track);
    return strcmp(expected, id) == 0;
}

GVariant *mpris_metadata(const Track *track)
{
    GVariantBuilder data;
    g_autofree char *id = track_id(track);
    g_variant_builder_init(&data, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&data, "{sv}", "mpris:trackid", g_variant_new_object_path(id));
    if (track) {
        g_autofree char *uri = g_filename_to_uri(track->path, NULL, NULL);
        const char *artists[] = {track->artist, NULL};
        g_variant_builder_add(&data, "{sv}", "xesam:title", g_variant_new_string(track->title));
        if (track->artist)
            g_variant_builder_add(&data, "{sv}", "xesam:artist", g_variant_new_strv(artists, 1));
        if (uri) g_variant_builder_add(&data, "{sv}", "xesam:url", g_variant_new_string(uri));
        g_variant_builder_add(&data, "{sv}", "mpris:length", g_variant_new_int64(track->duration));
    }
    return g_variant_builder_end(&data);
}

static void on_method(GDBusConnection *connection, const char *sender, const char *object,
                      const char *interface, const char *method, GVariant *args,
                      GDBusMethodInvocation *invocation, gpointer data)
{
    (void)connection;
    (void)sender;
    (void)object;
    (void)interface;
    (void)data;
    command_handler(method, args);
    g_dbus_method_invocation_return_value(invocation, NULL);
}

static GVariant *get_property(GDBusConnection *connection, const char *sender, const char *object,
                              const char *interface, const char *property, GError **error, gpointer data)
{
    static const char *uris[] = {"file", NULL};
    static const char *mime[] = {"audio/mpeg", "audio/ogg", "audio/x-vorbis+ogg", "audio/flac", "audio/x-wav", NULL};
    (void)connection;
    (void)sender;
    (void)object;
    (void)error;
    (void)data;
    if (strcmp(interface, ROOT) == 0) {
        if (!strcmp(property, "Identity")) return g_variant_new_string("MyAmp");
        if (!strcmp(property, "DesktopEntry")) return g_variant_new_string("io.github.RD1309.MyAmp");
        if (!strcmp(property, "SupportedUriSchemes")) return g_variant_new_strv(uris, -1);
        if (!strcmp(property, "SupportedMimeTypes")) return g_variant_new_strv(mime, -1);
        return g_variant_new_boolean(strcmp(property, "HasTrackList") != 0);
    }
    if (!strcmp(property, "Rate") || !strcmp(property, "MinimumRate") || !strcmp(property, "MaximumRate"))
        return g_variant_new_double(1.0);
    if (!strcmp(property, "CanControl")) return g_variant_new_boolean(TRUE);
    return property_handler(property);
}

static gboolean set_property(GDBusConnection *connection, const char *sender, const char *object,
                             const char *interface, const char *property, GVariant *value,
                             GError **error, gpointer data)
{
    (void)connection;
    (void)sender;
    (void)object;
    (void)interface;
    (void)data;
    if (!strcmp(property, "Rate")) {
        if (g_variant_get_double(value) == 1.0) return TRUE;
        g_set_error_literal(error, G_DBUS_ERROR, G_DBUS_ERROR_NOT_SUPPORTED, "Only normal playback speed is supported.");
        return FALSE;
    }
    set_handler(property, value);
    return TRUE;
}

void mpris_changed(void)
{
    static const char *names[] = {"PlaybackStatus", "LoopStatus", "Shuffle", "Metadata", "Volume",
                                  "CanGoNext", "CanGoPrevious", "CanPlay", "CanPause", "CanSeek"};
    GVariantBuilder changed;
    guint count = 0;
    if (!snapshot) return;
    g_variant_builder_init(&changed, G_VARIANT_TYPE_VARDICT);
    for (guint i = 0; i < G_N_ELEMENTS(names); i++) {
        GVariant *value = g_variant_ref_sink(property_handler(names[i]));
        GVariant *old = g_hash_table_lookup(snapshot, names[i]);
        if (!old || !g_variant_equal(value, old)) {
            g_variant_builder_add(&changed, "{sv}", names[i], value);
            g_hash_table_insert(snapshot, (gpointer)names[i], value);
            count++;
        } else g_variant_unref(value);
    }
    if (count)
        g_dbus_connection_emit_signal(bus, NULL, OBJECT, "org.freedesktop.DBus.Properties",
            "PropertiesChanged", g_variant_new("(sa{sv}as)", PLAYER, &changed, NULL), NULL);
    else g_variant_builder_clear(&changed);
}

void mpris_seeked(gint64 position)
{
    if (snapshot)
        g_dbus_connection_emit_signal(bus, NULL, OBJECT, PLAYER, "Seeked",
                                      g_variant_new("(x)", position), NULL);
}

static void stop_mpris(GApplication *application, gpointer data)
{
    (void)application;
    (void)data;
    if (owner) g_bus_unown_name(owner);
    for (guint i = 0; i < G_N_ELEMENTS(registration); i++)
        if (registration[i]) g_dbus_connection_unregister_object(bus, registration[i]);
    g_clear_pointer(&node, g_dbus_node_info_unref);
    g_clear_pointer(&snapshot, g_hash_table_unref);
    g_clear_object(&bus);
}

static void start_mpris(GApplication *application, gpointer data)
{
    static const GDBusInterfaceVTable handlers = {on_method, get_property, set_property, {0}};
    GDBusConnection *connection = g_application_get_dbus_connection(application);
    (void)data;
    if (!connection) return;
    bus = g_object_ref(connection);
    node = g_dbus_node_info_new_for_xml(xml, NULL);
    if (!node) return;
    for (guint i = 0; i < G_N_ELEMENTS(registration); i++)
        registration[i] = g_dbus_connection_register_object(bus, OBJECT, node->interfaces[i],
                                                           &handlers, NULL, NULL, NULL);
    if (registration[0] && registration[1]) {
        snapshot = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, (GDestroyNotify)g_variant_unref);
        owner = g_bus_own_name_on_connection(bus, ROOT ".MyAmp", G_BUS_NAME_OWNER_FLAGS_NONE, NULL, NULL, NULL, NULL);
    }
}

void mpris_configure(GApplication *application,
                     void (*command)(const char *, GVariant *),
                     GVariant *(*property)(const char *),
                     void (*set_volume)(const char *, GVariant *))
{
    command_handler = command;
    property_handler = property;
    set_handler = set_volume;
    g_signal_connect(application, "startup", G_CALLBACK(start_mpris), NULL);
    g_signal_connect(application, "shutdown", G_CALLBACK(stop_mpris), NULL);
}
