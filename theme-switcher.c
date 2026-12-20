/*
 * theme-switcher.c — XFCE/i3 theme switcher tray applet.  v1.5
 *
 * Build:
 *   make                 XFCE build: SNI tray (ayatana-appindicator),
 *                        libwnck workspace tracking.
 *   make USE_I3=1        i3 build: XEmbed tray (GtkStatusIcon), i3ipc
 *                        workspace tracking (wnck fallback if no i3).
 *   make USE_KVANTUM=1   adds Qt5/6 layer via Kvantum (combine freely).
 *
 * Layers applied per light/dark mode, each shared or per-workspace:
 *   GTK2/3   xsettings Net/ThemeName + ApplicationPreferDarkTheme
 *   GTK4     ~/.config/gtk-4.0/settings.ini
 *   GNOME    org.gnome.desktop.interface (gtk-theme/icon-theme/
 *            cursor-theme/color-scheme) — feeds xdg-desktop-portal-gtk
 *   XFWM     xfwm4 /general/theme
 *   icons    xsettings + GTK4 + GSettings
 *   cursors  xsettings + GTK4 + GSettings + ~/.icons/default/index.theme
 *   Kvantum  ~/.config/Kvantum/kvantum.kvconfig [General] theme=
 *
 * Notes:
 *  - Qt apps must already use the Kvantum style (QT_STYLE_OVERRIDE=kvantum
 *    or qt5ct/qt6ct). Running Qt apps reload on config change only if their
 *    Kvantum version supports it; otherwise on next launch.
 *  - X11 core cursors of already-running apps change on next launch.
 *  - xfce4-panel reads /panels/dark-mode at startup; optional debounced
 *    `xfce4-panel -r` handles the live switch.
 *  - i3 workspaces with identical names on different outputs share config.
 */

#include <gtk/gtk.h>
#include <glib/gstdio.h>
#include <xfconf/xfconf.h>
#include <gio/gio.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* libwnck is explicitly not a stable API/ABI; this define is its opt-in.
 * It MUST precede the libwnck header. */
#define WNCK_I_KNOW_THIS_IS_UNSTABLE 1
#include <libwnck/libwnck.h>

/* WnckHandle API exists since libwnck 43. Fall back to the (deprecated)
 * wnck_screen_get_default() on older libwnck. */
#if defined(__has_include)
#  if __has_include(<libwnck/wnck-handle.h>)
#    define HAVE_WNCK_HANDLE 1
#  endif
#endif

#ifdef USE_I3
#include <i3ipc-glib/i3ipc-glib.h>
#pragma GCC diagnostic ignored "-Wdeprecated-declarations" /* GtkStatusIcon */
#else
#include <libayatana-appindicator/app-indicator.h>
#endif

/* ------------------------------------------------------------------ */
/* Model                                                               */
/* ------------------------------------------------------------------ */

typedef enum {
    TYPE_GTK = 0,
    TYPE_XFWM,
    TYPE_ICONS,
    TYPE_CURSORS,
#ifdef USE_KVANTUM
    TYPE_KVANTUM,
#endif
    TYPE_COUNT
} ThemeType;

static const char *TYPE_KEYS[TYPE_COUNT] = {
    "gtk", "xfwm", "icons", "cursors",
#ifdef USE_KVANTUM
    "kvantum",
#endif
};

static const char *TYPE_LABELS[TYPE_COUNT] = {
    "GTK 2/3/4",
    "Window Manager (XFWM)",
    "Desktop Icons",
    "Mouse Cursors",
#ifdef USE_KVANTUM
    "Qt 5/6 (Kvantum)",
#endif
};

static GApplication  *g_app;
static XfconfChannel *g_our;
static XfconfChannel *g_xsettings;
static XfconfChannel *g_xfwm;
static XfconfChannel *g_shortcuts;
static XfconfChannel *g_panel;
static gboolean       g_xfconf_ok;

static GSettings       *g_iface;
static GSettingsSchema *g_iface_schema;

static GtkWidget *g_tray_menu;
static GtkWidget *g_toggle_item;
static GtkWidget *g_settings_dialog;
static gchar     *g_last_ws_key;

#ifdef USE_I3
static GtkStatusIcon  *g_status_icon;
static gboolean        g_i3_mode;
static i3ipcConnection *g_i3_conn;
#else
static AppIndicator *g_indicator;
#endif

static WnckScreen *g_wnck;
#ifdef HAVE_WNCK_HANDLE
static WnckHandle *g_wnck_handle;
#endif
static guint    g_panel_watch;
static gboolean g_panel_running = TRUE;
static guint    g_panel_reload_id;

/* Forward declarations */
static void apply_saved_for_workspace(const gchar *ws);
static void ensure_tray(void);
static void tray_set_state(const gchar *mode, const gchar *ws);
static void switch_to_workspace(const gchar *key);

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static void warn_err(const gchar *ctx, GError **err)
{
    if (err && *err) {
        g_warning("%s: %s", ctx, (*err)->message);
        g_clear_error(err);
    }
}

static void xset_string(XfconfChannel *c, const gchar *prop, const gchar *val)
{
    if (!xfconf_channel_set_string(c, prop, val))
        g_warning("xfconf: failed to set %s", prop);
}

static void xset_bool(XfconfChannel *c, const gchar *prop, gboolean val)
{
    if (!xfconf_channel_set_bool(c, prop, val))
        g_warning("xfconf: failed to set %s", prop);
}

static gchar *type_shared_bool_prop(const gchar *type)
{
    return g_strdup_printf("/%s/shared", type);
}

static gchar *type_shared_value_prop(const gchar *type, const gchar *which)
{
    return g_strdup_printf("/%s/shared-%s", type, which);
}

static gchar *type_ws_value_prop(const gchar *type, const gchar *ws,
                                 const gchar *which)
{
    return g_strdup_printf("/%s/ws-%s/%s", type, ws, which);
}

static gchar *ws_mode_prop(const gchar *ws)
{
    return g_strdup_printf("/mode/ws-%s", ws);
}

#ifdef USE_I3
static gchar *encode_i3_ws(const gchar *name)
{
    GString *s = g_string_new("i3-");
    for (const guchar *p = (const guchar *)name; p && *p; p++)
        g_string_append_printf(s, "%02x", *p);
    return g_string_free(s, FALSE);
}
#endif

static gchar *decode_ws_key(const gchar *key)
{
    if (!key)
        return g_strdup("Workspace");
    if (!g_str_has_prefix(key, "i3-")) {
        gchar *end = NULL;
        long n = strtol(key, &end, 10);
        if (end && *end == '\0' && n >= 0)
            return g_strdup_printf("Workspace %ld", n + 1);
        return g_strdup(key);
    }
    GString *s = g_string_new(NULL);
    const gchar *hex = key + 3;
    for (; hex[0] && hex[1]; hex += 2) {
        if (!g_ascii_isxdigit(hex[0]) || !g_ascii_isxdigit(hex[1]))
            break;
        gchar buf[3] = { hex[0], hex[1], '\0' };
        g_string_append_c(s, (gchar)strtol(buf, NULL, 16));
    }
    return g_string_free(s, FALSE);
}

static gchar *exe_path(void)
{
    gchar *p = g_file_read_link("/proc/self/exe", NULL);
    if (p && *p)
        return p;
    g_free(p);
    return g_strdup("theme-switcher");
}

/* ------------------------------------------------------------------ */
/* GSettings hooks (GNOME-style apps, portal color-scheme)             */
/* ------------------------------------------------------------------ */

static void iface_init(void)
{
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    if (!src)
        return;
    g_iface_schema = g_settings_schema_source_lookup(
        src, "org.gnome.desktop.interface", TRUE);
    if (!g_iface_schema)
        return;
    g_iface = g_settings_new("org.gnome.desktop.interface");
}

static void iface_set(const gchar *key, const gchar *val)
{
    if (!g_iface || !g_iface_schema)
        return;
    if (!g_settings_schema_has_key(g_iface_schema, key))
        return; /* e.g. color-scheme on gsettings-desktop-schemas < 42 */
    if (!g_settings_set_string(g_iface, key, val))
        g_warning("GSettings: failed to set %s", key);
}

/* ------------------------------------------------------------------ */
/* Key-file writers (GTK4 ini, Kvantum, cursor fallback)               */
/* ------------------------------------------------------------------ */

static GKeyFile *kf_load(const gchar *path)
{
    GKeyFile *kf = g_key_file_new();
    GError *e = NULL;
    if (!g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, &e)) {
        if (!g_error_matches(e, G_FILE_ERROR, G_FILE_ERROR_NOENT))
            warn_err(path, &e);
        g_clear_error(&e);
    }
    return kf;
}

static void kf_save(GKeyFile *kf, const gchar *dir, const gchar *path)
{
    g_mkdir_with_parents(dir, 0755);
    GError *e = NULL;
    if (!g_key_file_save_to_file(kf, path, &e))
        warn_err(path, &e);
}

static gboolean kf_set_string(GKeyFile *kf, const gchar *group,
                              const gchar *key, const gchar *val)
{
    gchar *old = g_key_file_get_string(kf, group, key, NULL);
    gboolean changed = g_strcmp0(old, val) != 0;
    if (changed)
        g_key_file_set_string(kf, group, key, val);
    g_free(old);
    return changed;
}

static gboolean kf_set_bool(GKeyFile *kf, const gchar *group,
                            const gchar *key, gboolean val)
{
    gboolean changed = TRUE;
    if (g_key_file_has_key(kf, group, key, NULL))
        changed = g_key_file_get_boolean(kf, group, key, NULL) != val;
    if (changed)
        g_key_file_set_boolean(kf, group, key, val);
    return changed;
}

/* NULL args are left untouched. One load/save, written only on change. */
static void gtk4_apply(const gchar *theme, const gboolean *dark,
                       const gchar *icons, const gchar *cursors)
{
    gchar *dir  = g_build_filename(g_get_user_config_dir(), "gtk-4.0", NULL);
    gchar *path = g_build_filename(dir, "settings.ini", NULL);
    GKeyFile *kf = kf_load(path);
    gboolean changed = FALSE;

    if (theme && *theme)
        changed |= kf_set_string(kf, "Settings", "gtk-theme-name", theme);
    if (dark)
        changed |= kf_set_bool(kf, "Settings",
                               "gtk-application-prefer-dark-theme", *dark);
    if (icons && *icons)
        changed |= kf_set_string(kf, "Settings", "gtk-icon-theme-name", icons);
    if (cursors && *cursors)
        changed |= kf_set_string(kf, "Settings", "gtk-cursor-theme-name",
                                 cursors);
    if (changed)
        kf_save(kf, dir, path);

    g_key_file_free(kf);
    g_free(path);
    g_free(dir);
}

#ifdef USE_KVANTUM
static void kvantum_apply(const gchar *theme)
{
    gchar *dir  = g_build_filename(g_get_user_config_dir(), "Kvantum", NULL);
    gchar *path = g_build_filename(dir, "kvantum.kvconfig", NULL);
    GKeyFile *kf = kf_load(path);
    if (kf_set_string(kf, "General", "theme", theme))
        kf_save(kf, dir, path);
    g_key_file_free(kf);
    g_free(path);
    g_free(dir);
}
#endif

/* X11 core-cursor fallback for apps that don't read xsettings. */
static void cursor_default_index_theme(const gchar *theme)
{
    gchar *dir  = g_build_filename(g_get_home_dir(), ".icons", "default", NULL);
    gchar *path = g_build_filename(dir, "index.theme", NULL);
    GKeyFile *kf = kf_load(path);
    gboolean changed = FALSE;
    changed |= kf_set_string(kf, "Icon Theme", "Inherits", theme);
    changed |= kf_set_string(kf, "Icon Theme", "Name", "Default");
    changed |= kf_set_string(kf, "Icon Theme", "Comment", "Default cursor");
    if (changed)
        kf_save(kf, dir, path);
    g_key_file_free(kf);
    g_free(path);
    g_free(dir);
}

/* ------------------------------------------------------------------ */
/* Theme enumeration (replaces folder choosers)                        */
/* ------------------------------------------------------------------ */

static gboolean sub_exists(const gchar *dir, const gchar *sub, gboolean is_dir)
{
    gchar *p = g_build_filename(dir, sub, NULL);
    gboolean ok = g_file_test(p, is_dir ? G_FILE_TEST_IS_DIR
                                        : G_FILE_TEST_EXISTS);
    g_free(p);
    return ok;
}

static gboolean theme_is_valid(ThemeType type, const gchar *path,
                               const gchar *name)
{
    (void)name; /* only referenced by the Kvantum branch */
    switch (type) {
    case TYPE_GTK:
        return sub_exists(path, "gtk-3.0/gtk.css", FALSE) ||
               sub_exists(path, "gtk-4.0/gtk.css", FALSE) ||
               sub_exists(path, "gtk-2.0/gtkrc", FALSE) ||
               sub_exists(path, "index.theme", FALSE);
    case TYPE_XFWM:
        return sub_exists(path, "xfwm4/themerc", FALSE);
    case TYPE_ICONS:
        return sub_exists(path, "index.theme", FALSE);
    case TYPE_CURSORS:
        return sub_exists(path, "cursors", TRUE);
#ifdef USE_KVANTUM
    case TYPE_KVANTUM: {
        gchar *probe = g_strdup_printf("%s.kvconfig", name);
        gboolean ok = sub_exists(path, probe, FALSE);
        g_free(probe);
        return ok;
    }
#endif
    default:
        return FALSE;
    }
}

static void add_dir(GPtrArray *dirs, const gchar *p)
{
    if (p && g_file_test(p, G_FILE_TEST_IS_DIR))
        g_ptr_array_add(dirs, g_strdup(p));
}

static void add_home_dir(GPtrArray *dirs, const gchar *base, const gchar *sub)
{
    gchar *p = g_build_filename(base, sub, NULL);
    add_dir(dirs, p);
    g_free(p);
}

static GPtrArray *theme_dirs(ThemeType type)
{
    GPtrArray *d = g_ptr_array_new_with_free_func(g_free);
    const gchar *home = g_get_home_dir();

    switch (type) {
    case TYPE_GTK:
    case TYPE_XFWM:
        add_dir(d, "/usr/share/themes");
        add_dir(d, "/usr/local/share/themes");
        add_home_dir(d, home, ".local/share/themes");
        add_home_dir(d, home, ".themes");
        break;
    case TYPE_ICONS:
    case TYPE_CURSORS:
        add_dir(d, "/usr/share/icons");
        add_dir(d, "/usr/local/share/icons");
        add_home_dir(d, home, ".local/share/icons");
        add_home_dir(d, home, ".icons");
        break;
#ifdef USE_KVANTUM
    case TYPE_KVANTUM: {
        const gchar *conf = g_get_user_config_dir();
        add_dir(d, "/usr/share/Kvantum");
        add_dir(d, "/usr/local/share/Kvantum");
        add_home_dir(d, home, ".local/share/Kvantum");
        add_home_dir(d, conf, "Kvantum");
        break;
    }
#endif
    default:
        break;
    }
    return d;
}

static gint sort_names(gconstpointer a, gconstpointer b)
{
    return g_strcmp0(*(const gchar *const *)a, *(const gchar *const *)b);
}

static GPtrArray *enumerate_themes(ThemeType type)
{
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    GHashTable *seen = g_hash_table_new(g_str_hash, g_str_equal);
    GPtrArray *dirs = theme_dirs(type);

    for (guint i = 0; i < dirs->len; i++) {
        const gchar *dir = g_ptr_array_index(dirs, i);
        GDir *d = g_dir_open(dir, 0, NULL);
        if (!d)
            continue;
        const gchar *entry;
        while ((entry = g_dir_read_name(d))) {
            if (entry[0] == '.' || g_hash_table_contains(seen, entry))
                continue;
            gchar *path = g_build_filename(dir, entry, NULL);
            gboolean ok = g_file_test(path, G_FILE_TEST_IS_DIR) &&
                          theme_is_valid(type, path, entry);
            g_free(path);
            if (ok) {
                gchar *name = g_strdup(entry);
                g_hash_table_add(seen, name); /* borrows names' pointer */
                g_ptr_array_add(names, name);
            }
        }
        g_dir_close(d);
    }
    g_hash_table_destroy(seen);
    g_ptr_array_free(dirs, TRUE);
    g_ptr_array_sort(names, sort_names);
    return names;
}

/* ------------------------------------------------------------------ */
/* i3 helpers                                                          */
/* ------------------------------------------------------------------ */

#ifdef USE_I3
static gboolean detect_i3(void)
{
    if (g_getenv("I3SOCK"))
        return TRUE;
    GError *e = NULL;
    i3ipcConnection *conn = i3ipc_connection_new(NULL, &e);
    if (conn) {
        g_object_unref(conn);
        return TRUE;
    }
    warn_err("i3 detect", &e);
    return FALSE;
}

static gchar *i3_focused_name(i3ipcConnection *conn)
{
    if (!conn)
        return NULL;
    GError *e = NULL;
    GSList *ws = i3ipc_connection_get_workspaces(conn, &e);
    if (e) {
        warn_err("i3 get_workspaces", &e);
        return NULL;
    }
    gchar *name = NULL;
    for (GSList *l = ws; l; l = l->next) {
        i3ipcWorkspaceReply *w = l->data;
        if (w->focused) {
            name = g_strdup(w->name);
            break;
        }
    }
    g_slist_free_full(ws, (GDestroyNotify)i3ipc_workspace_reply_free);
    return name;
}

static gchar *i3_current_workspace_key(i3ipcConnection *conn)
{
    gchar *name = i3_focused_name(conn);
    if (!name)
        return g_strdup("0");
    gchar *key = encode_i3_ws(name);
    g_free(name);
    return key;
}

static GPtrArray *i3_workspace_names(i3ipcConnection *conn)
{
    GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
    if (!conn)
        return names;
    GError *e = NULL;
    GSList *ws = i3ipc_connection_get_workspaces(conn, &e);
    if (e) {
        warn_err("i3 get_workspaces", &e);
        return names;
    }
    for (GSList *l = ws; l; l = l->next) {
        i3ipcWorkspaceReply *w = l->data;
        gboolean dup = FALSE;
        for (guint i = 0; i < names->len; i++)
            if (g_strcmp0(g_ptr_array_index(names, i), w->name) == 0) {
                dup = TRUE;
                break;
            }
        if (!dup)
            g_ptr_array_add(names, g_strdup(w->name));
    }
    g_slist_free_full(ws, (GDestroyNotify)i3ipc_workspace_reply_free);
    return names;
}

static void on_i3_workspace_event(i3ipcConnection *conn,
                                  i3ipcWorkspaceEvent *e, gpointer data)
{
    (void)conn; (void)data;
    if (!e || g_strcmp0(e->change, "focus") != 0 || !e->current)
        return;
    const gchar *name = i3ipc_con_get_name(e->current);
    if (!name)
        return;
    gchar *key = encode_i3_ws(name);
    switch_to_workspace(key);
    g_free(key);
}
#endif /* USE_I3 */

/* ------------------------------------------------------------------ */
/* Workspace detection                                                 */
/* ------------------------------------------------------------------ */

static gchar *current_workspace_key(void)
{
#ifdef USE_I3
    if (g_i3_mode && g_i3_conn)
        return i3_current_workspace_key(g_i3_conn);
#endif
    if (g_wnck) {
        WnckWorkspace *w = wnck_screen_get_active_workspace(g_wnck);
        if (w)
            return g_strdup_printf("%d", wnck_workspace_get_number(w));
    }
    return g_strdup("0");
}

/* ------------------------------------------------------------------ */
/* Theme application                                                   */
/* ------------------------------------------------------------------ */

static gboolean panel_reload_enabled(void)
{
    return xfconf_channel_get_bool(g_our, "/reload-panel", TRUE);
}

static gboolean panel_reload_cb(gpointer data)
{
    (void)data;
    g_panel_reload_id = 0;
    if (g_panel_running) {
        GError *e = NULL;
        if (!g_spawn_command_line_async("xfce4-panel -r", &e))
            warn_err("panel reload", &e);
    }
    return G_SOURCE_REMOVE;
}

static void schedule_panel_reload(void)
{
    if (!panel_reload_enabled() || !g_panel_running)
        return;
    if (g_panel_reload_id)
        g_source_remove(g_panel_reload_id);
    g_panel_reload_id = g_timeout_add(250, panel_reload_cb, NULL);
}

static gchar *mode_for_ws(const gchar *ws)
{
    gchar *prop = ws_mode_prop(ws);
    gchar *mode = xfconf_channel_get_string(g_our, prop, NULL);
    g_free(prop);
    if (!mode)
        mode = xfconf_channel_get_string(g_our, "/shared-mode", NULL);
    return mode;
}

static void apply_type(ThemeType type, const gchar *mode, const gchar *ws)
{
    const gchar *key = TYPE_KEYS[type];
    gchar *shared_prop = type_shared_bool_prop(key);
    gboolean shared = xfconf_channel_get_bool(g_our, shared_prop, FALSE);
    g_free(shared_prop);

    gchar *prop = shared ? type_shared_value_prop(key, mode)
                         : type_ws_value_prop(key, ws, mode);
    gchar *value = xfconf_channel_get_string(g_our, prop, NULL);
    g_free(prop);
    if (!value || !*value) {
        g_free(value);
        return;
    }

    switch (type) {
    case TYPE_GTK: {
        gboolean new_dark = g_strcmp0(mode, "dark") == 0;
        gchar *old = xfconf_channel_get_string(g_xsettings,
                                               "/Net/ThemeName", NULL);
        gboolean old_dark = xfconf_channel_get_bool(
            g_xsettings, "/Gtk/ApplicationPreferDarkTheme", FALSE);
        gboolean changed = g_strcmp0(old, value) != 0 || old_dark != new_dark;
        g_free(old);

        xset_string(g_xsettings, "/Net/ThemeName", value);
        xset_bool(g_xsettings, "/Gtk/ApplicationPreferDarkTheme", new_dark);
        gtk4_apply(value, &new_dark, NULL, NULL);
        iface_set("gtk-theme", value);
        iface_set("color-scheme", new_dark ? "prefer-dark" : "default");
        xset_bool(g_panel, "/panels/dark-mode", new_dark);
        if (changed)
            schedule_panel_reload();
        break;
    }
    case TYPE_XFWM:
        xset_string(g_xfwm, "/general/theme", value);
        break;
    case TYPE_ICONS:
        xset_string(g_xsettings, "/Net/IconThemeName", value);
        gtk4_apply(NULL, NULL, value, NULL);
        iface_set("icon-theme", value);
        break;
    case TYPE_CURSORS:
        xset_string(g_xsettings, "/Gtk/CursorThemeName", value);
        gtk4_apply(NULL, NULL, NULL, value);
        iface_set("cursor-theme", value);
        cursor_default_index_theme(value);
        break;
#ifdef USE_KVANTUM
    case TYPE_KVANTUM:
        kvantum_apply(value);
        break;
#endif
    default:
        break;
    }
    g_free(value);
}

static void apply_mode(const gchar *mode, const gchar *ws)
{
    if (!mode || !ws)
        return;
    gchar *prop = ws_mode_prop(ws);
    xset_string(g_our, prop, mode);
    g_free(prop);
    xset_string(g_our, "/shared-mode", mode);
    for (int t = 0; t < TYPE_COUNT; t++)
        apply_type((ThemeType)t, mode, ws);
    tray_set_state(mode, ws);
}

static void apply_saved_for_workspace(const gchar *ws)
{
    gchar *mode = mode_for_ws(ws);
    if (!mode)
        return;
    for (int t = 0; t < TYPE_COUNT; t++)
        apply_type((ThemeType)t, mode, ws);
    g_free(mode);
}

static void refresh_tray_state(void)
{
    if (!g_last_ws_key)
        return;
    gchar *mode = mode_for_ws(g_last_ws_key);
    tray_set_state(mode, g_last_ws_key);
    g_free(mode);
}

static gboolean tray_exists(void)
{
#ifdef USE_I3
    return g_status_icon != NULL;
#else
    return g_indicator != NULL;
#endif
}

static void switch_to_workspace(const gchar *key)
{
    /* Only auto-apply while the daemon is resident (tray created). This
     * prevents side effects during info-only CLI runs (--get) and during
     * wnck's initial force_update before ensure_tray(). */
    if (!tray_exists())
        return;
    if (!key || g_strcmp0(key, g_last_ws_key) == 0)
        return;
    g_free(g_last_ws_key);
    g_last_ws_key = g_strdup(key);
    apply_saved_for_workspace(key);
    refresh_tray_state();
}

/* ------------------------------------------------------------------ */
/* Panel bus watch + tray re-registration (XEmbed only)                */
/* ------------------------------------------------------------------ */

#ifdef USE_I3
static gboolean tray_reregister_cb(gpointer data)
{
    (void)data;
    if (g_status_icon) {
        gtk_status_icon_set_visible(g_status_icon, FALSE);
        gtk_status_icon_set_visible(g_status_icon, TRUE);
    }
    return G_SOURCE_REMOVE;
}
#endif

static void on_panel_name_appeared(GDBusConnection *conn, const gchar *name,
                                   const gchar *owner, gpointer data)
{
    (void)conn; (void)name; (void)owner; (void)data;
    g_panel_running = TRUE;
#ifdef USE_I3
    /* Give the systray plugin a moment to claim the XEmbed selection. */
    g_timeout_add(300, tray_reregister_cb, NULL);
#endif
}

static void on_panel_name_vanished(GDBusConnection *conn, const gchar *name,
                                   gpointer data)
{
    (void)conn; (void)name; (void)data;
    g_panel_running = FALSE;
}

/* ------------------------------------------------------------------ */
/* Tray menu + backend                                                 */
/* ------------------------------------------------------------------ */

static void menu_light(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    gchar *ws = current_workspace_key();
    apply_mode("light", ws);
    g_free(ws);
}

static void menu_dark(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    gchar *ws = current_workspace_key();
    apply_mode("dark", ws);
    g_free(ws);
}

static void menu_toggle(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    gchar *ws = current_workspace_key();
    gchar *mode = mode_for_ws(ws);
    apply_mode(g_strcmp0(mode, "dark") == 0 ? "light" : "dark", ws);
    g_free(mode);
    g_free(ws);
}

static void show_settings_dialog(void);

static void menu_settings(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    show_settings_dialog();
}

static void menu_exit(GtkMenuItem *item, gpointer data)
{
    (void)item; (void)data;
    if (g_app)
        g_application_quit(g_app);
}

#ifdef USE_I3
static void on_tray_popup(GtkStatusIcon *icon, guint button, guint time,
                          gpointer data)
{
    (void)data;
    gtk_widget_show_all(g_tray_menu);
    gtk_menu_popup(GTK_MENU(g_tray_menu), NULL, NULL,
                   gtk_status_icon_position_menu, icon, button, time);
}

static void on_tray_activate(GtkStatusIcon *icon, gpointer data)
{
    (void)data;
    on_tray_popup(icon, 0, gtk_get_current_event_time(), NULL);
}
#endif

static GtkWidget *tray_menu_create(void)
{
    GtkWidget *menu = gtk_menu_new();
    GtkWidget *item;

    item = gtk_menu_item_new_with_label("Light mode");
    g_signal_connect(item, "activate", G_CALLBACK(menu_light), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);

    item = gtk_menu_item_new_with_label("Dark mode");
    g_signal_connect(item, "activate", G_CALLBACK(menu_dark), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);

    g_toggle_item = gtk_menu_item_new_with_label("Toggle");
    g_signal_connect(g_toggle_item, "activate", G_CALLBACK(menu_toggle), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), g_toggle_item);

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    item = gtk_menu_item_new_with_label("Settings");
    g_signal_connect(item, "activate", G_CALLBACK(menu_settings), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);

    gtk_menu_shell_append(GTK_MENU_SHELL(menu), gtk_separator_menu_item_new());
    item = gtk_menu_item_new_with_label("Exit");
    g_signal_connect(item, "activate", G_CALLBACK(menu_exit), NULL);
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);

    gtk_widget_show_all(menu);
    return menu;
}

static void tray_set_state(const gchar *mode, const gchar *ws)
{
    gboolean dark = g_strcmp0(mode, "dark") == 0;
    const gchar *icon = dark ? "weather-clear-night" : "weather-clear";
    gchar *label = decode_ws_key(ws);
    gchar *tip = g_strdup_printf("Theme Switcher — %s (%s)",
                                 label, mode ? mode : "unset");
#ifdef USE_I3
    if (g_status_icon) {
        gtk_status_icon_set_from_icon_name(g_status_icon, icon);
        gtk_status_icon_set_tooltip_text(g_status_icon, tip);
    }
#else
    if (g_indicator) {
        app_indicator_set_icon_full(g_indicator, icon, tip);
        app_indicator_set_title(g_indicator, tip);
    }
#endif
    g_free(label);
    g_free(tip);
}

static void ensure_tray(void)
{
    if (tray_exists())
        return;
    g_tray_menu = tray_menu_create();

#ifdef USE_I3
    g_status_icon = gtk_status_icon_new_from_icon_name("weather-clear");
    gtk_status_icon_set_visible(g_status_icon, TRUE);
    g_signal_connect(g_status_icon, "popup-menu",
                     G_CALLBACK(on_tray_popup), NULL);
    g_signal_connect(g_status_icon, "activate",
                     G_CALLBACK(on_tray_activate), NULL);
#else
    g_indicator = app_indicator_new("theme-switcher", "weather-clear",
                                    APP_INDICATOR_CATEGORY_APPLICATION_STATUS);
    app_indicator_set_title(g_indicator, "Theme Switcher");
    app_indicator_set_menu(g_indicator, GTK_MENU(g_tray_menu));
    app_indicator_set_secondary_activate_target(g_indicator, g_toggle_item);
    app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_ACTIVE);
#endif

    g_application_hold(g_app);
    gchar *ws = current_workspace_key();
    switch_to_workspace(ws);
    g_free(ws);
}

static void tray_destroy(void)
{
#ifdef USE_I3
    if (g_status_icon) {
        gtk_status_icon_set_visible(g_status_icon, FALSE);
        g_object_unref(g_status_icon);
        g_status_icon = NULL;
    }
#else
    if (g_indicator) {
        app_indicator_set_status(g_indicator, APP_INDICATOR_STATUS_PASSIVE);
        g_object_unref(g_indicator);
        g_indicator = NULL;
    }
#endif
    if (g_tray_menu) {
        gtk_widget_destroy(g_tray_menu);
        g_tray_menu = NULL;
    }
}

/* ------------------------------------------------------------------ */
/* Settings: staged model                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    gchar   *light[TYPE_COUNT];
    gchar   *dark[TYPE_COUNT];
    gboolean shared[TYPE_COUNT];
    gchar   *ws_key;
} Pending;

static void pending_free(Pending *p)
{
    if (!p)
        return;
    for (int i = 0; i < TYPE_COUNT; i++) {
        g_free(p->light[i]);
        g_free(p->dark[i]);
    }
    g_free(p->ws_key);
    g_free(p);
}

static Pending *pending_new(const gchar *ws)
{
    Pending *p = g_new0(Pending, 1);
    p->ws_key = g_strdup(ws);
    for (int t = 0; t < TYPE_COUNT; t++) {
        const gchar *key = TYPE_KEYS[t];
        gchar *sp = type_shared_bool_prop(key);
        p->shared[t] = xfconf_channel_get_bool(g_our, sp, FALSE);
        g_free(sp);
        gchar *lp, *dp;
        if (p->shared[t]) {
            lp = type_shared_value_prop(key, "light");
            dp = type_shared_value_prop(key, "dark");
        } else {
            lp = type_ws_value_prop(key, ws, "light");
            dp = type_ws_value_prop(key, ws, "dark");
        }
        p->light[t] = xfconf_channel_get_string(g_our, lp, "");
        p->dark[t]  = xfconf_channel_get_string(g_our, dp, "");
        g_free(lp);
        g_free(dp);
    }
    return p;
}

static void pending_apply(Pending *p)
{
    const gchar *ws = p->ws_key ? p->ws_key : "0";
    for (int t = 0; t < TYPE_COUNT; t++) {
        const gchar *key = TYPE_KEYS[t];
        gchar *sp = type_shared_bool_prop(key);
        xset_bool(g_our, sp, p->shared[t]);
        g_free(sp);
        gchar *lp, *dp;
        if (p->shared[t]) {
            lp = type_shared_value_prop(key, "light");
            dp = type_shared_value_prop(key, "dark");
        } else {
            lp = type_ws_value_prop(key, ws, "light");
            dp = type_ws_value_prop(key, ws, "dark");
        }
        xset_string(g_our, lp, p->light[t] ? p->light[t] : "");
        xset_string(g_our, dp, p->dark[t] ? p->dark[t] : "");
        g_free(lp);
        g_free(dp);
    }
}

typedef struct {
    GtkWidget *dialog;
    GtkWidget *listbox;
    GtkWidget *ws_combo;
    GtkWidget *hot_light;
    GtkWidget *hot_dark;
    GtkWidget *status;
    GtkWidget *apply_btn;
    GtkWidget *reload_panel_check;
    GtkWidget *picker_dialog;
    Pending   *pending;
    GtkWidget *light_labels[TYPE_COUNT];
    GtkWidget *dark_labels[TYPE_COUNT];
    GtkWidget *shared_checks[TYPE_COUNT];
} Settings;

static void settings_set_status(Settings *s, const gchar *msg)
{
    if (s && s->status)
        gtk_label_set_text(GTK_LABEL(s->status), msg);
}

static void on_shared_toggled(GtkToggleButton *btn, gpointer data);

static void settings_refresh_labels(Settings *s)
{
    if (!s || !s->pending)
        return;
    for (int t = 0; t < TYPE_COUNT; t++) {
        gtk_label_set_text(GTK_LABEL(s->light_labels[t]),
                           s->pending->light[t] ? s->pending->light[t] : "");
        gtk_label_set_text(GTK_LABEL(s->dark_labels[t]),
                           s->pending->dark[t] ? s->pending->dark[t] : "");
        g_signal_handlers_block_by_func(s->shared_checks[t],
                                        G_CALLBACK(on_shared_toggled), s);
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(s->shared_checks[t]),
                                     s->pending->shared[t]);
        g_signal_handlers_unblock_by_func(s->shared_checks[t],
                                          G_CALLBACK(on_shared_toggled), s);
    }
}

static void settings_reload_pending(Settings *s)
{
    const gchar *ws = gtk_combo_box_get_active_id(GTK_COMBO_BOX(s->ws_combo));
    if (!ws || !*ws)
        ws = "0";
    pending_free(s->pending);
    s->pending = pending_new(ws);
    settings_refresh_labels(s);
}

/* ------------------------------------------------------------------ */
/* Settings: theme picker (enumerated, searchable)                     */
/* ------------------------------------------------------------------ */

typedef struct {
    GtkWidget *dialog;
    GtkWidget *search;
    GtkWidget *listbox;
    Settings  *s;
    gint       type;
    gboolean   dark;
    GPtrArray *names;
} Picker;

static gboolean picker_filter(GtkListBoxRow *row, gpointer data)
{
    Picker *p = data;
    const gchar *name = g_object_get_data(G_OBJECT(row), "name");
    if (!name)
        return TRUE; /* placeholder row */
    const gchar *text = gtk_entry_get_text(GTK_ENTRY(p->search));
    if (!text || !*text)
        return TRUE;
    gchar *hay = g_utf8_casefold(name, -1);
    gchar *needle = g_utf8_casefold(text, -1);
    gboolean ok = strstr(hay, needle) != NULL;
    g_free(hay);
    g_free(needle);
    return ok;
}

static void on_picker_search(GtkSearchEntry *entry, gpointer data)
{
    (void)entry;
    Picker *p = data;
    gtk_list_box_invalidate_filter(GTK_LIST_BOX(p->listbox));
}

static void on_picker_row_activated(GtkListBox *box, GtkListBoxRow *row,
                                    gpointer data)
{
    (void)box;
    Picker *p = data;
    if (row && g_object_get_data(G_OBJECT(row), "name"))
        gtk_dialog_response(GTK_DIALOG(p->dialog), GTK_RESPONSE_ACCEPT);
}

static void on_picker_response(GtkDialog *dialog, gint response, gpointer data)
{
    Picker *p = data;
    if (response == GTK_RESPONSE_ACCEPT) {
        GtkListBoxRow *row =
            gtk_list_box_get_selected_row(GTK_LIST_BOX(p->listbox));
        const gchar *name = row
            ? g_object_get_data(G_OBJECT(row), "name") : NULL;
        if (name) {
            gchar **slot = p->dark ? &p->s->pending->dark[p->type]
                                   : &p->s->pending->light[p->type];
            g_free(*slot);
            *slot = g_strdup(name);
            settings_refresh_labels(p->s);
            settings_set_status(p->s, p->dark
                ? "Dark theme staged. Press Apply."
                : "Light theme staged. Press Apply.");
        }
    }
    gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void on_picker_destroy(GtkWidget *widget, gpointer data)
{
    (void)widget;
    Picker *p = data;
    if (p->s)
        p->s->picker_dialog = NULL;
    g_ptr_array_free(p->names, TRUE);
    g_free(p);
}

static void open_picker(Settings *s, gint type, gboolean dark)
{
    if (s->picker_dialog) {
        gtk_window_present(GTK_WINDOW(s->picker_dialog));
        return;
    }
    Picker *p = g_new0(Picker, 1);
    p->s = s;
    p->type = type;
    p->dark = dark;
    p->names = enumerate_themes((ThemeType)type);

    gchar *title = g_strdup_printf("Select %s %s theme",
                                   dark ? "dark" : "light", TYPE_LABELS[type]);
    p->dialog = gtk_dialog_new_with_buttons(
        title, GTK_WINDOW(s->dialog),
        GTK_DIALOG_MODAL | GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Cancel", GTK_RESPONSE_CANCEL,
        "_Select", GTK_RESPONSE_ACCEPT, NULL);
    g_free(title);
    gtk_window_set_default_size(GTK_WINDOW(p->dialog), 420, 480);
    gtk_dialog_set_default_response(GTK_DIALOG(p->dialog), GTK_RESPONSE_ACCEPT);
    s->picker_dialog = p->dialog;

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(p->dialog));
    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 8);
    gtk_box_pack_start(GTK_BOX(content), vbox, TRUE, TRUE, 0);

    p->search = gtk_search_entry_new();
    gtk_box_pack_start(GTK_BOX(vbox), p->search, FALSE, FALSE, 0);
    g_signal_connect(p->search, "search-changed",
                     G_CALLBACK(on_picker_search), p);

    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_box_pack_start(GTK_BOX(vbox), scrolled, TRUE, TRUE, 0);

    p->listbox = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(p->listbox),
                                    GTK_SELECTION_SINGLE);
    gtk_list_box_set_filter_func(GTK_LIST_BOX(p->listbox),
                                 picker_filter, p, NULL);
    gtk_container_add(GTK_CONTAINER(scrolled), p->listbox);

    const gchar *current = dark ? s->pending->dark[type]
                                : s->pending->light[type];
    for (guint i = 0; i < p->names->len; i++) {
        const gchar *name = g_ptr_array_index(p->names, i);
        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *label = gtk_label_new(name);
        gtk_widget_set_halign(label, GTK_ALIGN_START);
        gtk_container_add(GTK_CONTAINER(row), label);
        g_object_set_data_full(G_OBJECT(row), "name", g_strdup(name), g_free);
        gtk_container_add(GTK_CONTAINER(p->listbox), row);
        if (g_strcmp0(name, current) == 0)
            gtk_list_box_select_row(GTK_LIST_BOX(p->listbox),
                                    GTK_LIST_BOX_ROW(row));
    }
    if (p->names->len == 0) {
        GtkWidget *empty = gtk_label_new("No themes found in standard paths.");
        gtk_container_add(GTK_CONTAINER(p->listbox), empty);
        gtk_dialog_set_response_sensitive(GTK_DIALOG(p->dialog),
                                          GTK_RESPONSE_ACCEPT, FALSE);
    }
    g_signal_connect(p->listbox, "row-activated",
                     G_CALLBACK(on_picker_row_activated), p);
    g_signal_connect(p->dialog, "response",
                     G_CALLBACK(on_picker_response), p);
    g_signal_connect(p->dialog, "destroy",
                     G_CALLBACK(on_picker_destroy), p);
    gtk_widget_show_all(p->dialog);
}

/* ------------------------------------------------------------------ */
/* Settings: row handlers                                              */
/* ------------------------------------------------------------------ */

static void on_set_light(GtkButton *button, gpointer data)
{
    Settings *s = data;
    gint type = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "type"));
    open_picker(s, type, FALSE);
}

static void on_set_dark(GtkButton *button, gpointer data)
{
    Settings *s = data;
    gint type = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "type"));
    open_picker(s, type, TRUE);
}

static void on_clear_row(GtkButton *button, gpointer data)
{
    Settings *s = data;
    gint type = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(button), "type"));
    g_free(s->pending->light[type]);
    g_free(s->pending->dark[type]);
    s->pending->light[type] = g_strdup("");
    s->pending->dark[type] = g_strdup("");
    settings_refresh_labels(s);
    settings_set_status(s, "Row cleared. Press Apply.");
}

static void on_shared_toggled(GtkToggleButton *btn, gpointer data)
{
    Settings *s = data;
    gint type = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "type"));
    /* Keep the staged values; Apply writes them to shared or per-ws keys. */
    s->pending->shared[type] = gtk_toggle_button_get_active(btn);
    settings_set_status(s, "Shared flag staged. Press Apply.");
}

static void on_apply(GtkButton *button, gpointer data)
{
    Settings *s = data;
    (void)button;
    if (!s->pending)
        return;
    pending_apply(s->pending);
    gchar *cur = current_workspace_key();
    if (g_strcmp0(cur, s->pending->ws_key) == 0) {
        apply_saved_for_workspace(cur);
        refresh_tray_state();
        settings_set_status(s, "Saved and applied to current workspace.");
    } else {
        settings_set_status(s, "Saved.");
    }
    g_free(cur);
}

static void on_ws_changed(GtkComboBox *combo, gpointer data)
{
    (void)combo;
    settings_reload_pending((Settings *)data);
}

static void on_reload_panel_toggled(GtkToggleButton *btn, gpointer data)
{
    (void)data;
    xset_bool(g_our, "/reload-panel", gtk_toggle_button_get_active(btn));
}

/* ------------------------------------------------------------------ */
/* Settings: hotkeys                                                   */
/* ------------------------------------------------------------------ */

static gchar *canonical_accel(const gchar *text)
{
    guint key = 0;
    GdkModifierType mods = 0;
    gtk_accelerator_parse(text, &key, &mods);
    if (key == 0 || !gtk_accelerator_valid(key, mods))
        return NULL;
    return gtk_accelerator_name(key, mods); /* e.g. <Control><Alt>l */
}

static gboolean is_our_command(const gchar *cmd)
{
    return cmd && (g_str_has_suffix(cmd, " --light") ||
                   g_str_has_suffix(cmd, " --dark"));
}

static gboolean apply_one_hotkey(const gchar *which, const gchar *text,
                                 gchar **problem)
{
    *problem = NULL;
    gchar *old_prop = g_strdup_printf("/hotkeys/%s", which);
    gchar *old_key = xfconf_channel_get_string(g_our, old_prop, NULL);
    gchar *canon = NULL;
    gboolean ok = TRUE;

    if (text && *text) {
        canon = canonical_accel(text);
        if (!canon) {
            *problem = g_strdup_printf("invalid %s accelerator \"%s\"",
                                       which, text);
            ok = FALSE;
            goto out;
        }
        gchar *prop = g_strdup_printf("/commands/custom/%s", canon);
        gchar *existing = xfconf_channel_get_string(g_shortcuts, prop, NULL);
        if (existing && !is_our_command(existing) &&
            g_strcmp0(old_key, canon) != 0) {
            *problem = g_strdup_printf("%s conflicts with: %s", canon,
                                       existing);
            ok = FALSE;
        }
        g_free(existing);
        g_free(prop);
        if (!ok)
            goto out;
    }

    if (old_key && *old_key && g_strcmp0(old_key, canon) != 0) {
        gchar *prop = g_strdup_printf("/commands/custom/%s", old_key);
        gchar *cmd = xfconf_channel_get_string(g_shortcuts, prop, NULL);
        if (is_our_command(cmd))
            xfconf_channel_reset_property(g_shortcuts, prop, FALSE);
        g_free(cmd);
        g_free(prop);
    }

    if (canon) {
        gchar *exe = exe_path();
        gchar *quoted = g_shell_quote(exe);
        gchar *cmd = g_strdup_printf("%s --%s", quoted, which);
        gchar *prop = g_strdup_printf("/commands/custom/%s", canon);
        xset_string(g_shortcuts, prop, cmd);
        g_free(prop);
        g_free(cmd);
        g_free(quoted);
        g_free(exe);
    }
    xset_string(g_our, old_prop, canon ? canon : "");

out:
    g_free(canon);
    g_free(old_key);
    g_free(old_prop);
    return ok;
}

static void on_apply_hotkeys(GtkButton *button, gpointer data)
{
    Settings *s = data;
    (void)button;
    gchar *p1 = NULL, *p2 = NULL;
    gboolean ok1 = apply_one_hotkey("light",
        gtk_entry_get_text(GTK_ENTRY(s->hot_light)), &p1);
    gboolean ok2 = apply_one_hotkey("dark",
        gtk_entry_get_text(GTK_ENTRY(s->hot_dark)), &p2);
    if (ok1 && ok2) {
        settings_set_status(s, "Hotkeys applied to xfce4-keyboard-shortcuts.");
    } else {
        gchar *msg = g_strdup_printf("Hotkeys: %s%s%s",
            p1 ? p1 : "", (p1 && p2) ? "; " : "", p2 ? p2 : "");
        settings_set_status(s, msg);
        g_free(msg);
    }
    g_free(p1);
    g_free(p2);
}

/* ------------------------------------------------------------------ */
/* Settings: dialog construction                                       */
/* ------------------------------------------------------------------ */

static void on_settings_response(GtkDialog *dialog, gint response,
                                 gpointer data)
{
    (void)data;
    if (response == GTK_RESPONSE_CLOSE || response == GTK_RESPONSE_DELETE_EVENT)
        gtk_widget_destroy(GTK_WIDGET(dialog));
}

static void on_settings_destroy(GtkWidget *widget, gpointer data)
{
    (void)widget;
    Settings *s = data;
    if (s->picker_dialog)
        gtk_widget_destroy(s->picker_dialog); /* frees Picker, uses s */
    pending_free(s->pending);
    g_settings_dialog = NULL;
    g_free(s);
}

static GtkWidget *make_row(Settings *s, int type)
{
    GtkWidget *row = gtk_list_box_row_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_container_add(GTK_CONTAINER(row), box);

    GtkWidget *label = gtk_label_new(TYPE_LABELS[type]);
    gtk_widget_set_size_request(label, 170, -1);
    gtk_widget_set_halign(label, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);

    s->light_labels[type] = gtk_label_new("");
    gtk_widget_set_size_request(s->light_labels[type], 120, -1);
    gtk_label_set_ellipsize(GTK_LABEL(s->light_labels[type]),
                            PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(box), s->light_labels[type], TRUE, TRUE, 0);

    s->dark_labels[type] = gtk_label_new("");
    gtk_widget_set_size_request(s->dark_labels[type], 120, -1);
    gtk_label_set_ellipsize(GTK_LABEL(s->dark_labels[type]),
                            PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(box), s->dark_labels[type], TRUE, TRUE, 0);

    s->shared_checks[type] = gtk_check_button_new_with_label("Shared");
    g_object_set_data(G_OBJECT(s->shared_checks[type]),
                      "type", GINT_TO_POINTER(type));
    g_signal_connect(s->shared_checks[type], "toggled",
                     G_CALLBACK(on_shared_toggled), s);
    gtk_box_pack_start(GTK_BOX(box), s->shared_checks[type], FALSE, FALSE, 0);

    GtkWidget *btn_l = gtk_button_new_with_label("Light…");
    g_object_set_data(G_OBJECT(btn_l), "type", GINT_TO_POINTER(type));
    g_signal_connect(btn_l, "clicked", G_CALLBACK(on_set_light), s);
    gtk_box_pack_start(GTK_BOX(box), btn_l, FALSE, FALSE, 0);

    GtkWidget *btn_d = gtk_button_new_with_label("Dark…");
    g_object_set_data(G_OBJECT(btn_d), "type", GINT_TO_POINTER(type));
    g_signal_connect(btn_d, "clicked", G_CALLBACK(on_set_dark), s);
    gtk_box_pack_start(GTK_BOX(box), btn_d, FALSE, FALSE, 0);

    GtkWidget *btn_c = gtk_button_new_with_label("Clear");
    g_object_set_data(G_OBJECT(btn_c), "type", GINT_TO_POINTER(type));
    g_signal_connect(btn_c, "clicked", G_CALLBACK(on_clear_row), s);
    gtk_box_pack_start(GTK_BOX(box), btn_c, FALSE, FALSE, 0);

    gtk_widget_show_all(row);
    return row;
}

static void settings_populate_workspaces(Settings *s)
{
    GtkComboBoxText *combo = GTK_COMBO_BOX_TEXT(s->ws_combo);
    g_signal_handlers_block_by_func(combo, G_CALLBACK(on_ws_changed), s);
    gtk_combo_box_text_remove_all(combo);

#ifdef USE_I3
    if (g_i3_mode && g_i3_conn) {
        GPtrArray *names = i3_workspace_names(g_i3_conn);
        for (guint i = 0; i < names->len; i++) {
            const gchar *name = g_ptr_array_index(names, i);
            gchar *key = encode_i3_ws(name);
            gtk_combo_box_text_append(combo, key, name);
            g_free(key);
        }
        g_ptr_array_free(names, TRUE);
    } else
#endif
    {
        gint count = xfconf_channel_get_int(g_xfwm,
                                            "/general/workspace_count", 4);
        count = CLAMP(count, 1, 32);
        for (gint i = 0; i < count; i++) {
            gchar *key = g_strdup_printf("%d", i);
            gchar *label = g_strdup_printf("Workspace %d", i + 1);
            gtk_combo_box_text_append(combo, key, label);
            g_free(key);
            g_free(label);
        }
    }

    gchar *current = current_workspace_key();
    if (!gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), current)) {
        gchar *label = decode_ws_key(current);
        gtk_combo_box_text_append(combo, current, label);
        gtk_combo_box_set_active_id(GTK_COMBO_BOX(combo), current);
        g_free(label);
    }
    g_free(current);
    g_signal_handlers_unblock_by_func(combo, G_CALLBACK(on_ws_changed), s);
    settings_reload_pending(s);
}

static Settings *settings_create(void)
{
    Settings *s = g_new0(Settings, 1);
    s->dialog = gtk_dialog_new_with_buttons(
        "Theme Switcher Settings", NULL, GTK_DIALOG_DESTROY_WITH_PARENT,
        "_Close", GTK_RESPONSE_CLOSE, NULL);
    gtk_window_set_default_size(GTK_WINDOW(s->dialog), 900, 620);
    gtk_container_set_border_width(GTK_CONTAINER(s->dialog), 8);
    g_object_set_data(G_OBJECT(s->dialog), "settings", s);

    GtkWidget *content = gtk_dialog_get_content_area(GTK_DIALOG(s->dialog));
    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(vbox), 8);
    gtk_box_pack_start(GTK_BOX(content), vbox, TRUE, TRUE, 0);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(top), gtk_label_new("Workspace:"),
                       FALSE, FALSE, 0);
    s->ws_combo = gtk_combo_box_text_new();
    g_signal_connect(s->ws_combo, "changed", G_CALLBACK(on_ws_changed), s);
    gtk_box_pack_start(GTK_BOX(top), s->ws_combo, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(vbox), top, FALSE, FALSE, 0);

    s->listbox = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(s->listbox),
                                    GTK_SELECTION_NONE);
    for (int t = 0; t < TYPE_COUNT; t++)
        gtk_container_add(GTK_CONTAINER(s->listbox), make_row(s, t));
    GtkWidget *scrolled = gtk_scrolled_window_new(NULL, NULL);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scrolled),
                                   GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scrolled), s->listbox);
    gtk_widget_set_size_request(scrolled, -1, 200);
    gtk_box_pack_start(GTK_BOX(vbox), scrolled, TRUE, TRUE, 0);

    GtkWidget *apply_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    s->apply_btn = gtk_button_new_with_label("Apply");
    g_signal_connect(s->apply_btn, "clicked", G_CALLBACK(on_apply), s);
    gtk_box_pack_start(GTK_BOX(apply_row), s->apply_btn, FALSE, FALSE, 0);
    s->reload_panel_check =
        gtk_check_button_new_with_label("Reload panel on theme change");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(s->reload_panel_check),
                                 panel_reload_enabled());
    g_signal_connect(s->reload_panel_check, "toggled",
                     G_CALLBACK(on_reload_panel_toggled), s);
    gtk_box_pack_start(GTK_BOX(apply_row), s->reload_panel_check,
                       FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vbox), apply_row, FALSE, FALSE, 0);

    GtkWidget *hot_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_pack_start(GTK_BOX(hot_box),
        gtk_label_new("XFCE hotkeys (e.g. <Primary><Alt>l):"), FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(hot_box),
        gtk_label_new("Light mode hotkey:"), FALSE, FALSE, 0);
    s->hot_light = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(s->hot_light), "<Primary><Alt>l");
    gtk_box_pack_start(GTK_BOX(hot_box), s->hot_light, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(hot_box),
        gtk_label_new("Dark mode hotkey:"), FALSE, FALSE, 0);
    s->hot_dark = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(s->hot_dark), "<Primary><Alt>d");
    gtk_box_pack_start(GTK_BOX(hot_box), s->hot_dark, FALSE, FALSE, 0);
    GtkWidget *apply_hot = gtk_button_new_with_label("Apply Hotkeys");
    g_signal_connect(apply_hot, "clicked", G_CALLBACK(on_apply_hotkeys), s);
    gtk_box_pack_start(GTK_BOX(hot_box), apply_hot, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(vbox), hot_box, FALSE, FALSE, 0);

    s->status = gtk_label_new("Stage changes, then press Apply.");
    gtk_widget_set_halign(s->status, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(vbox), s->status, FALSE, FALSE, 0);

    gchar *hl = xfconf_channel_get_string(g_our, "/hotkeys/light", "");
    gchar *hd = xfconf_channel_get_string(g_our, "/hotkeys/dark", "");
    gtk_entry_set_text(GTK_ENTRY(s->hot_light), hl ? hl : "");
    gtk_entry_set_text(GTK_ENTRY(s->hot_dark), hd ? hd : "");
    g_free(hl);
    g_free(hd);

    settings_populate_workspaces(s);

    g_signal_connect(s->dialog, "response",
                     G_CALLBACK(on_settings_response), s);
    g_signal_connect(s->dialog, "destroy",
                     G_CALLBACK(on_settings_destroy), s);
    gtk_widget_show_all(s->dialog);
    return s;
}

static void show_settings_dialog(void)
{
    if (g_settings_dialog) {
        gtk_window_present(GTK_WINDOW(g_settings_dialog));
        return;
    }
    Settings *s = settings_create();
    g_settings_dialog = s->dialog;
}

/* ------------------------------------------------------------------ */
/* libwnck workspace tracking                                          */
/* ------------------------------------------------------------------ */

static void on_wnck_active(WnckScreen *scr, WnckWorkspace *previous,
                           gpointer data)
{
    (void)previous; (void)data;
    WnckWorkspace *w = wnck_screen_get_active_workspace(scr);
    if (!w)
        return;
    gchar *key = g_strdup_printf("%d", wnck_workspace_get_number(w));
    switch_to_workspace(key);
    g_free(key);
}

static void on_wnck_ws_count(WnckScreen *scr, WnckWorkspace *w, gpointer data)
{
    (void)scr; (void)w; (void)data;
    if (g_settings_dialog) {
        Settings *s = g_object_get_data(G_OBJECT(g_settings_dialog), "settings");
        if (s)
            settings_populate_workspaces(s);
    }
}

static void wnck_start(void)
{
#ifdef HAVE_WNCK_HANDLE
    g_wnck_handle = wnck_handle_new(WNCK_CLIENT_TYPE_APPLICATION);
    g_wnck = wnck_handle_get_default_screen(g_wnck_handle);
#else
    g_wnck = wnck_screen_get_default();
#endif
    if (!g_wnck)
        return;
    wnck_screen_force_update(g_wnck);
    g_signal_connect(g_wnck, "active-workspace-changed",
                     G_CALLBACK(on_wnck_active), NULL);
    g_signal_connect(g_wnck, "workspace-created",
                     G_CALLBACK(on_wnck_ws_count), NULL);
    g_signal_connect(g_wnck, "workspace-destroyed",
                     G_CALLBACK(on_wnck_ws_count), NULL);
}

/* ------------------------------------------------------------------ */
/* GApplication lifecycle                                              */
/* ------------------------------------------------------------------ */

static void on_startup(GApplication *application, gpointer data)
{
    (void)application; (void)data;
    GError *error = NULL;
    gtk_init(NULL, NULL);

    if (!xfconf_init(&error))
        g_error("xfconf_init failed: %s",
                error ? error->message : "unknown error");
    g_xfconf_ok = TRUE;

    /* xfconf_channel_get returns library-owned singletons: never unref. */
    g_our       = xfconf_channel_get("theme-switcher");
    g_xsettings = xfconf_channel_get("xsettings");
    g_xfwm      = xfconf_channel_get("xfwm4");
    g_shortcuts = xfconf_channel_get("xfce4-keyboard-shortcuts");
    g_panel     = xfconf_channel_get("xfce4-panel");
    iface_init();

    g_panel_watch = g_bus_watch_name(G_BUS_TYPE_SESSION, "org.xfce.Panel",
        G_BUS_NAME_WATCHER_FLAGS_NONE,
        on_panel_name_appeared, on_panel_name_vanished, NULL, NULL);

#ifdef USE_I3
    g_i3_mode = detect_i3();
    if (g_i3_mode) {
        g_i3_conn = i3ipc_connection_new(NULL, &error);
        if (!g_i3_conn) {
            warn_err("i3 connect", &error);
            g_i3_mode = FALSE;
        } else {
            GError *sub = NULL;
            if (!i3ipc_connection_subscribe(g_i3_conn,
                                            I3IPC_EVENT_WORKSPACE, &sub))
                warn_err("i3 subscribe", &sub);
            g_signal_connect(g_i3_conn, "workspace",
                             G_CALLBACK(on_i3_workspace_event), NULL);
        }
    }
    if (!g_i3_mode)
        wnck_start();
#else
    wnck_start();
#endif
}

static void on_activate(GApplication *application, gpointer data)
{
    (void)application; (void)data;
    ensure_tray();
}

static gint on_command_line(GApplication *application,
                            GApplicationCommandLine *cmdline, gpointer data)
{
    (void)application; (void)data;
    gint argc, status = 0;
    gchar **argv = g_application_command_line_get_arguments(cmdline, &argc);
    gboolean handled = FALSE;

    for (gint i = 1; i < argc; i++) {
        if (g_strcmp0(argv[i], "--light") == 0 ||
            g_strcmp0(argv[i], "--dark") == 0 ||
            g_strcmp0(argv[i], "--toggle") == 0) {
            ensure_tray();
            gchar *ws = current_workspace_key();
            const gchar *mode;
            gchar *toggled = NULL;
            if (g_strcmp0(argv[i], "--toggle") == 0) {
                gchar *cur = mode_for_ws(ws);
                toggled = g_strdup(g_strcmp0(cur, "dark") == 0
                                   ? "light" : "dark");
                g_free(cur);
                mode = toggled;
            } else {
                mode = g_strcmp0(argv[i], "--light") == 0 ? "light" : "dark";
            }
            apply_mode(mode, ws);
            g_free(toggled);
            g_free(ws);
            handled = TRUE;
        } else if (g_strcmp0(argv[i], "--get") == 0) {
            gchar *ws = current_workspace_key();
            gchar *mode = mode_for_ws(ws);
            g_application_command_line_print(cmdline,
                "workspace=%s\nmode=%s\n", ws, mode ? mode : "unset");
            g_free(mode);
            g_free(ws);
            handled = TRUE;
        } else if (g_strcmp0(argv[i], "--settings") == 0) {
            ensure_tray();
            show_settings_dialog();
            handled = TRUE;
        } else if (g_strcmp0(argv[i], "--help") == 0 ||
                   g_strcmp0(argv[i], "-h") == 0) {
            g_application_command_line_print(cmdline,
                "Usage: theme-switcher [OPTION]\n"
                "  --light     apply light mode for current workspace\n"
                "  --dark      apply dark mode for current workspace\n"
                "  --toggle    invert current workspace mode\n"
                "  --get       print workspace key and mode\n"
                "  --settings  open settings dialog\n"
                "  --help      this help\n"
                "  --version   version info\n");
            handled = TRUE;
        } else if (g_strcmp0(argv[i], "--version") == 0) {
            g_application_command_line_print(cmdline,
                "theme-switcher 1.5 (%s%s)\n",
#ifdef USE_I3
                "i3/XEmbed",
#else
                "xfce/SNI",
#endif
#ifdef USE_KVANTUM
                "+kvantum"
#else
                ""
#endif
            );
            handled = TRUE;
        } else {
            g_application_command_line_printerr(cmdline,
                "Unknown option: %s (try --help)\n", argv[i]);
            status = 1;
            handled = TRUE;
            break;
        }
    }
    if (!handled)
        ensure_tray();
    g_strfreev(argv);
    return status;
}

static void on_shutdown(GApplication *application, gpointer data)
{
    (void)application; (void)data;
    if (g_panel_reload_id) {
        g_source_remove(g_panel_reload_id);
        g_panel_reload_id = 0;
    }
    if (g_panel_watch) {
        g_bus_unwatch_name(g_panel_watch);
        g_panel_watch = 0;
    }
    if (g_settings_dialog)
        gtk_widget_destroy(g_settings_dialog);
    tray_destroy();
    g_free(g_last_ws_key);
    g_last_ws_key = NULL;
    if (g_wnck) {
        g_signal_handlers_disconnect_by_data(g_wnck, NULL);
        g_wnck = NULL;   /* owned by the handle (or libwnck); do not unref */
    }
#ifdef HAVE_WNCK_HANDLE
    if (g_wnck_handle) {
        g_object_unref(g_wnck_handle);
        g_wnck_handle = NULL;
    }
#endif
#ifdef USE_I3
    if (g_i3_conn) {
        g_object_unref(g_i3_conn);
        g_i3_conn = NULL;
    }
#endif
    if (g_iface) {
        g_object_unref(g_iface);
        g_iface = NULL;
    }
    if (g_iface_schema) {
        g_settings_schema_unref(g_iface_schema);
        g_iface_schema = NULL;
    }
    if (g_xfconf_ok)
        xfconf_shutdown();
}

int main(int argc, char **argv)
{
    GApplication *app = g_application_new("org.xfce.ThemeSwitcher",
                                          G_APPLICATION_HANDLES_COMMAND_LINE);
    g_app = app;
    g_signal_connect(app, "startup", G_CALLBACK(on_startup), NULL);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    g_signal_connect(app, "command-line", G_CALLBACK(on_command_line), NULL);
    g_signal_connect(app, "shutdown", G_CALLBACK(on_shutdown), NULL);
    gint status = g_application_run(app, argc, argv);
    g_object_unref(app);
    return status;
}