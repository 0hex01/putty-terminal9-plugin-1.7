/*
 * putty-terminal9-app.c — standalone harness: hosts putty-terminal9's
 * plugin widget in a plain GtkWindow, mimicking Terminal9's host API.
 * Build via `make -f Makefile.t9 app`.
 */

#include <gtk/gtk.h>
#include <string.h>
#include <stdlib.h>
#include <terminal9/terminal9-native-plugin.h>

extern const Terminal9NativePluginV1 *
terminal9_native_plugin_init_v1(const Terminal9NativeHostV1 *host);

static GtkWidget *sa_window;

static void sa_title(GtkWidget *window, const gchar *title)
{
    gtk_window_set_title(GTK_WINDOW(window),
                         title ? title : "terminal9-PuTTY");
}

static void sa_close(GtkWidget *window)
{
    gtk_widget_destroy(window);
    gtk_main_quit();
}

static GtkWidget *sa_menu(GtkWidget *window, const gchar *id,
                          const gchar *label)
{
    (void)id; (void)window;
    GtkWidget *mi = gtk_menu_item_new_with_mnemonic(label);
    GtkWidget *menu = gtk_menu_new();
    gtk_menu_item_set_submenu(GTK_MENU_ITEM(mi), menu);
    gtk_menu_shell_append(GTK_MENU_SHELL(g_object_get_data(
        G_OBJECT(window), "menubar")), mi);
    gtk_widget_show_all(mi);
    return menu;
}

static void sa_accel(GtkWidget *window, GtkWidget *mi, const gchar *accel)
{
    guint key; GdkModifierType mods;
    gtk_accelerator_parse(accel, &key, &mods);
    gtk_widget_add_accelerator(mi, "activate",
                               g_object_get_data(G_OBJECT(window), "accels"),
                               key, mods, GTK_ACCEL_VISIBLE);
}

static gchar *sa_data_dir(const gchar *plugin_id)
{
    gchar *dir = g_build_filename(g_get_user_config_dir(), "terminal9",
                                  "plugin-data", plugin_id, NULL);
    g_mkdir_with_parents(dir, 0700);
    return dir;
}

static void sa_message(GtkWidget *parent, const gchar *title,
                       const gchar *message)
{
    GtkWidget *d = gtk_message_dialog_new(
        parent ? GTK_WINDOW(parent) : NULL, GTK_DIALOG_MODAL,
        GTK_MESSAGE_INFO, GTK_BUTTONS_OK, "%s", title);
    gtk_message_dialog_format_secondary_text(GTK_MESSAGE_DIALOG(d),
                                             "%s", message);
    gtk_dialog_run(GTK_DIALOG(d));
    gtk_widget_destroy(d);
}

static const Terminal9NativeHostV1 sa_host = {
    TERMINAL9_NATIVE_PLUGIN_ABI_VERSION,
    sizeof(Terminal9NativeHostV1),
    &sa_title, &sa_close, &sa_menu, &sa_accel, &sa_data_dir, &sa_message,
};

int main(int argc, char **argv)
{
    gtk_init(&argc, &argv);
    /* Self-owned: this window roots its own spawned-window chain; an
       ancestor window's close-child-windows must not reach it or the
       windows its pane spawns. */
    {
        char self_id[32];
        snprintf(self_id, sizeof self_id, "%ld", (long)getpid());
        g_setenv("TERM9_OWNER", self_id, TRUE);
    }
    const char *target = NULL;
    for (int i = 1; i < argc; i++)
        if (argv[i][0] != '-') target = argv[i];

    sa_window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(sa_window), "terminal9-PuTTY");
    gtk_window_set_default_size(GTK_WINDOW(sa_window), 960, 900);
    GtkWidget *menubar = gtk_menu_bar_new();
    g_object_set_data(G_OBJECT(sa_window), "menubar", menubar);
    g_object_set_data(G_OBJECT(sa_window), "accels",
                      gtk_accel_group_new());
    gtk_window_add_accel_group(GTK_WINDOW(sa_window),
        g_object_get_data(G_OBJECT(sa_window), "accels"));
    g_signal_connect(sa_window, "destroy",
                     G_CALLBACK(gtk_main_quit), NULL);

    GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_pack_start(GTK_BOX(vbox), menubar, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(sa_window), vbox);

    const Terminal9NativePluginV1 *pl =
        terminal9_native_plugin_init_v1(&sa_host);
    if (!pl) { g_printerr("init failed\n"); return 1; }
    gpointer inst = NULL;
    GError *err = NULL;
    GtkWidget *w = pl->create_window_widget(&sa_host, sa_window,
                                          target, FALSE, &inst, &err);
    if (!w) {
        g_printerr("%s\n", err ? err->message : "init failed");
        return 1;
    }
    gtk_box_pack_start(GTK_BOX(vbox), w, TRUE, TRUE, 0);
    gtk_widget_show_all(sa_window);
    gtk_main();
    pl->destroy_window_widget(w, inst);
    return 0;
}
