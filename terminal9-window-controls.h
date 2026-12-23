#pragma once

#include <gtk/gtk.h>

typedef struct {
    GtkWidget *header;
    GtkWidget *title_slot;
    GtkWidget *menu;
    GtkWidget *content;
    GtkWidget *dropdown;
} T9WindowBars;

static void t9_move_bar(GtkWidget *bar, GtkWidget *box)
{
    g_object_ref(bar);
    gtk_container_remove(GTK_CONTAINER(gtk_widget_get_parent(bar)), bar);
    gtk_box_pack_start(GTK_BOX(box), bar, FALSE, FALSE, 0);
    g_object_unref(bar);
}

static gboolean t9_fullscreen_changed(GtkWidget *window, GdkEventWindowState *event,
                                      gpointer data)
{
    GtkWidget *edge = GTK_WIDGET(data);
    T9WindowBars *bars = (T9WindowBars *)g_object_get_data(G_OBJECT(edge), "t9-bars");
    if (!(event->changed_mask & GDK_WINDOW_STATE_FULLSCREEN) ||
        gtk_widget_in_destruction(window))
        return FALSE;

    // GTK hides the window title slot in fullscreen. Move the original widgets
    // into the overlay so the menus, controls and title bindings stay live.
    if (event->new_window_state & GDK_WINDOW_STATE_FULLSCREEN) {
        t9_move_bar(bars->header, bars->dropdown);
        if (bars->menu)
            t9_move_bar(bars->menu, bars->dropdown);
        gtk_widget_hide(bars->dropdown);
        gtk_widget_show(edge);
    } else {
        gtk_widget_hide(edge);
        t9_move_bar(bars->header, bars->title_slot);
        if (bars->menu) {
            t9_move_bar(bars->menu, bars->content);
            gtk_box_reorder_child(GTK_BOX(bars->content), bars->menu, 0);
        }
    }
    return FALSE;
}

static gboolean t9_dropdown_hide(gpointer data)
{
    GtkWidget *dropdown = GTK_WIDGET(data);
    g_object_set_data(G_OBJECT(dropdown), "t9-hide-source", GUINT_TO_POINTER(0));
    gtk_widget_hide(dropdown);
    return G_SOURCE_REMOVE;
}

static gboolean t9_edge_crossing(GtkWidget *edge, GdkEventCrossing *event, gpointer data)
{
    (void)edge;
    GtkWidget *dropdown = GTK_WIDGET(data);
    // Only real pointer crossings toggle the bar. Crossings synthesized when
    // a window appears or disappears under the pointer (VIRTUAL details) or
    // during grabs would retrigger the toggle and ping-pong the bar's
    // visibility forever — showing the bar under the pointer produces a
    // virtual leave, which hid it, which produced a virtual enter, and so on.
    if (event->mode != GDK_CROSSING_NORMAL ||
        (event->detail != GDK_NOTIFY_ANCESTOR &&
         event->detail != GDK_NOTIFY_NONLINEAR))
        return FALSE;
    guint pending = GPOINTER_TO_UINT(
        g_object_get_data(G_OBJECT(dropdown), "t9-hide-source"));
    if (pending) {
        g_source_remove(pending);
        g_object_set_data(G_OBJECT(dropdown), "t9-hide-source", GUINT_TO_POINTER(0));
    }
    if (event->type == GDK_ENTER_NOTIFY) {
        gtk_widget_show(dropdown);
    } else {
        // Defer hiding briefly so the leave/enter pairs that children under
        // the pointer generate cannot toggle the bar twice in one motion.
        pending = g_timeout_add(300, t9_dropdown_hide, dropdown);
        g_object_set_data(G_OBJECT(dropdown), "t9-hide-source",
                          GUINT_TO_POINTER(pending));
    }
    return FALSE;
}

static void t9_maximize(GtkButton *button, gpointer data)
{
    (void)button;
    GtkWindow *window = GTK_WINDOW(data);
    if (gdk_window_get_state(gtk_widget_get_window(GTK_WIDGET(window))) &
        GDK_WINDOW_STATE_FULLSCREEN) {
        gtk_window_unfullscreen(window);
        gtk_window_maximize(window);
    } else if (gtk_window_is_maximized(window)) {
        gtk_window_unmaximize(window);
    } else {
        gtk_window_maximize(window);
    }
}

static void t9_title_button(GtkWidget *header, GtkWidget *button, const gchar *label)
{
    gtk_widget_set_tooltip_text(button, label);
    gtk_widget_set_focus_on_click(button, FALSE);
    gtk_style_context_add_class(gtk_widget_get_style_context(button), "titlebutton");
    gtk_header_bar_pack_end(GTK_HEADER_BAR(header), button);
}

// Called before the first show, after the host has added its content box.
static void t9_setup_window_controls(GtkWidget *window, GCallback maximize,
                                     GCallback fullscreen, gpointer user_data)
{
    GtkWidget *content = gtk_bin_get_child(GTK_BIN(window));
    GtkWidget *header = gtk_window_get_titlebar(GTK_WINDOW(window));
    if (!content || (header && !GTK_IS_HEADER_BAR(header)))
        return;
    if (header) {
        g_object_ref(header);
    } else {
        header = gtk_header_bar_new();
        g_object_ref_sink(header);
        g_object_bind_property(window, "title", header, "title", G_BINDING_SYNC_CREATE);
    }

    T9WindowBars *bars = g_new0(T9WindowBars, 1);
    bars->header = header;
    bars->content = content;
    if (GTK_IS_BOX(content)) {
        GList *children = gtk_container_get_children(GTK_CONTAINER(content));
        if (children && GTK_IS_MENU_BAR(children->data))
            bars->menu = GTK_WIDGET(children->data);
        g_list_free(children);
    }
    bars->title_slot = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_window_set_titlebar(GTK_WINDOW(window), bars->title_slot);
    gtk_box_pack_start(GTK_BOX(bars->title_slot), header, FALSE, FALSE, 0);
    g_object_unref(header);

    // Use exactly one set of controls, regardless of the desktop's GTK layout.
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), FALSE);
    GtkWidget *close = gtk_button_new_with_label("\u00d7");
    t9_title_button(header, close, "Close window");
    g_signal_connect_swapped(close, "clicked", G_CALLBACK(gtk_window_close), window);
    if (fullscreen) {
        GtkWidget *toggle = gtk_button_new_from_icon_name("view-fullscreen-symbolic", GTK_ICON_SIZE_MENU);
        t9_title_button(header, toggle, "Toggle fullscreen");
        g_signal_connect(toggle, "clicked", fullscreen, user_data);
    }
    GtkWidget *restore = gtk_button_new_from_icon_name("window-maximize-symbolic", GTK_ICON_SIZE_MENU);
    t9_title_button(header, restore, "Maximize or restore");
    g_signal_connect(restore, "clicked", maximize ? maximize : G_CALLBACK(t9_maximize),
                     maximize ? user_data : window);
    GtkWidget *minimize = gtk_button_new_from_icon_name("window-minimize-symbolic", GTK_ICON_SIZE_MENU);
    t9_title_button(header, minimize, "Minimize");
    g_signal_connect_swapped(minimize, "clicked", G_CALLBACK(gtk_window_iconify), window);
    gtk_widget_show_all(bars->title_slot);

    GtkWidget *overlay = gtk_overlay_new();
    g_object_ref(content);
    gtk_container_remove(GTK_CONTAINER(window), content);
    gtk_container_add(GTK_CONTAINER(overlay), content);
    g_object_unref(content);
    gtk_container_add(GTK_CONTAINER(window), overlay);
    gtk_widget_show(overlay);

    // Only this transparent three-pixel strip intercepts input while collapsed.
    GtkWidget *edge = gtk_event_box_new();
    g_object_set_data_full(G_OBJECT(edge), "t9-bars", bars, g_free);
    gtk_widget_set_valign(edge, GTK_ALIGN_START);
    gtk_widget_set_size_request(edge, -1, 3);
    gtk_widget_set_no_show_all(edge, TRUE);
    gtk_event_box_set_visible_window(GTK_EVENT_BOX(edge), FALSE);
    gtk_widget_add_events(edge, GDK_ENTER_NOTIFY_MASK | GDK_LEAVE_NOTIFY_MASK);
    bars->dropdown = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(edge), bars->dropdown);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), edge);
    g_signal_connect(edge, "enter-notify-event", G_CALLBACK(t9_edge_crossing), bars->dropdown);
    g_signal_connect(edge, "leave-notify-event", G_CALLBACK(t9_edge_crossing), bars->dropdown);
    g_signal_connect_object(window, "window-state-event", G_CALLBACK(t9_fullscreen_changed),
                            edge, (GConnectFlags)0);
}
