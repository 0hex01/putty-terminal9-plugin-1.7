/*
 * putty-terminal9.c — the real PuTTY program embedded in a Terminal9
 * native plugin window. Each session tab is a GtkSocket hosting a real
 * `putty` process (patched to make its main window a GtkPlug when
 * PUTTY_PLUG_ID is set). A Terminal9-style control pane sits on top;
 * its `putty` command spawns embedded PuTTY sessions with real PuTTY
 * command-line arguments.
 */

#define _GNU_SOURCE
#include <gtk/gtk.h>
#include <gtk/gtkx.h>
#include <gdk/gdkx.h>
#include <X11/Xlib.h>
#include <X11/Xatom.h>
#include <glib/gstdio.h>
#include <vte/vte.h>
#include <gio/gunixsocketaddress.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <stdbool.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>

#include <terminal9/terminal9-native-plugin.h>
#include "terminal9-window-controls.h"

#define SEP '\x1f'

/* ---------------- types ---------------- */

typedef struct Inst Inst;

typedef struct {
    Inst *in;
    GtkWidget *sock;       /* GtkSocket */
    GtkWidget *page;       /* notebook page container */
    GtkWidget *label;
    GPid pid;              /* owning putty process (SO_PEERCRED) */
    char *title;
    Window plug_xid;       /* embedded client's X window */
    GdkWindow *plug_win;   /* foreign GdkWindow wrapper (filter+title) */
    guint focus_idle;      /* deferred XEmbed focus request */
    bool is_config;        /* this tab holds the PuTTY config box */
} Plug;

struct Inst {
    const Terminal9NativeHostV1 *host;
    GtkWidget *window;
    GtkWidget *paned, *notebook;
    GtkWidget *control_vte;
    GSocketService *cmd_listener, *plug_listener;
    char *cmd_sock_path, *plug_sock_path, *data_dir;
    char *putty_bin;
    GPtrArray *plugs;      /* Plug* */
    GPtrArray *cmd_conns;  /* CmdConn* — config boxes' command channels */
    GHashTable *child_watches;  /* GPid -> GLib child watch source ID */
    bool quiet;
    guint pane_title_source;
    int pane_title_ticks;
    gboolean waiting_for_pane;
    char *inherited_pane;
    char *pending_target;
};

/* ---------------- helpers ---------------- */

static void t9_feed(Inst *in, const char *s, gssize len)
{
    if (in->control_vte)
        vte_terminal_feed(VTE_TERMINAL(in->control_vte), s, len);
}

static void t9_announce(Inst *in, const char *msg)
{
    char *line = g_strdup_printf("\r\n\x1b[38;5;237m── %s\x1b[0m\r\n", msg);
    t9_feed(in, line, -1);
    g_free(line);
}

static char *find_putty_bin(void)
{
    const char *env = getenv("PUTTY_BIN");
    if (env && g_file_test(env, G_FILE_TEST_IS_EXECUTABLE))
        return g_strdup(env);
    /* putty9 is the patched binary the .deb installs on PATH — prefer it
     * over a stock `putty`, which cannot XEmbed. */
    char *p = g_find_program_in_path("putty9");
    if (p) return p;
    /* The checkout and npm package ship their own XEmbed build. */
    char *exe = g_file_read_link("/proc/self/exe", NULL);
    if (exe) {
        char *dir = g_path_get_dirname(exe);
        g_free(exe);
        char *bundled = g_build_filename(dir, "putty", "build", "putty", NULL);
        g_free(dir);
        if (g_file_test(bundled, G_FILE_TEST_IS_EXECUTABLE)) return bundled;
        g_free(bundled);
    }
    char *local = g_build_filename(
        g_get_user_config_dir(), "terminal9", "plugins", "putty", NULL);
    if (g_file_test(local, G_FILE_TEST_IS_EXECUTABLE)) return local;
    g_free(local);
    return NULL;
}

/* ---------------- embedded plug session ---------------- */

static void on_child_exit(GPid pid, gint status, gpointer data);
static void plug_detach(Plug *pl);

/* remove a tab's widgets + Plug (does NOT touch the putty process —
 * it may re-plug into a fresh tab, e.g. config box → session) */
static void tab_remove(Plug *pl)
{
    Inst *in = pl->in;
    plug_detach(pl);
    g_signal_handlers_disconnect_by_data(pl->sock, pl);
    int n = gtk_notebook_page_num(GTK_NOTEBOOK(in->notebook), pl->page);
    if (n >= 0)
        gtk_notebook_remove_page(GTK_NOTEBOOK(in->notebook), n);
    g_ptr_array_remove(in->plugs, pl);
    g_free(pl->title);
    g_free(pl);
}

static Atom net_wm_name_atom(void)
{
    static Atom a = 0;
    if (!a)
        a = XInternAtom(gdk_x11_get_default_xdisplay(),
                        "_NET_WM_NAME", False);
    return a;
}

/* refresh the tab label from the embedded window's real title
 * ("127.0.0.1 - PuTTY" → "127.0.0.1") */
static void plug_update_title(Plug *pl)
{
    if (!pl->plug_xid || !pl->label)
        return;
    Display *d = gdk_x11_get_default_xdisplay();
    GdkDisplay *gd = gdk_display_get_default();
    char *name = NULL;
    Atom type = None;
    int fmt = 0;
    unsigned long nitems = 0, rest = 0;
    unsigned char *prop = NULL;
    gdk_x11_display_error_trap_push(gd);
    if (XGetWindowProperty(d, pl->plug_xid, net_wm_name_atom(), 0,
                           256, False, AnyPropertyType, &type, &fmt,
                           &nitems, &rest, &prop) == Success &&
        prop && nitems) {
        name = g_strndup((const char *)prop, nitems);
        XFree(prop);
    }
    if (!name && XFetchName(d, pl->plug_xid, &name) <= 0)
        name = NULL;
    gdk_x11_display_error_trap_pop_ignored(gd);
    if (name && *name) {
        char *suf = strstr(name, " - PuTTY");
        if (suf)
            *suf = 0;
        gtk_label_set_text(GTK_LABEL(pl->label), name);
    }
    g_free(name);
}

static void plug_focus(Plug *pl, Time t)
{
    if (!pl->plug_xid)
        return;
    GdkDisplay *gd = gdk_display_get_default();
    gdk_x11_display_error_trap_push(gd);
    XSetInputFocus(gdk_x11_get_default_xdisplay(),
                   pl->plug_xid, RevertToParent, t);
    gdk_x11_display_error_trap_pop_ignored(gd);
}

/* GtkSocket already watches title changes and handles XEmbed focus.
 * Selecting pointer events on the foreign window can leave GDK querying
 * that XID after PuTTY destroys the configuration dialog on Open. */
static GdkFilterReturn plug_filter(GdkXEvent *xev, GdkEvent *, gpointer data)
{
    XEvent *xe = (XEvent *)xev;
    Plug *pl = data;
    if (xe->type == PropertyNotify && xe->xproperty.window == pl->plug_xid &&
        (xe->xproperty.atom == XA_WM_NAME ||
         xe->xproperty.atom == net_wm_name_atom()))
        plug_update_title(pl);
    return GDK_FILTER_CONTINUE;
}

static void plug_detach(Plug *pl)
{
    if (pl->plug_win) {
        gdk_window_remove_filter(pl->plug_win, plug_filter, pl);
        g_object_unref(pl->plug_win);
        pl->plug_win = NULL;
    }
    if (pl->focus_idle) {
        g_source_remove(pl->focus_idle);
        pl->focus_idle = 0;
    }
    pl->plug_xid = 0;
}

static gboolean deferred_focus(gpointer data)
{
    Plug *pl = data;
    pl->focus_idle = 0;
    gtk_widget_grab_focus(pl->sock);
    plug_focus(pl, gtk_get_current_event_time());
    return G_SOURCE_REMOVE;
}

static void on_plug_added(GtkSocket *sock, gpointer data)
{
    Plug *pl = data;
    plug_detach(pl);
    GdkWindow *plug = gtk_socket_get_plug_window(sock);
    if (!plug || gdk_window_is_destroyed(plug))
        return;
    pl->plug_win = g_object_ref(plug);
    pl->plug_xid = gdk_x11_window_get_xid(plug);
    gdk_window_add_filter(plug, plug_filter, pl);
    plug_update_title(pl);
    /* hand keyboard focus to the embedded putty window — the plug may
     * not be viewable yet, so retry once it has settled */
    gtk_widget_grab_focus(GTK_WIDGET(sock));
    plug_focus(pl, gtk_get_current_event_time());
    pl->focus_idle = g_timeout_add(150, deferred_focus, pl);
}

static bool pid_alive(GPid pid)
{
    if (pid <= 0)
        return false;
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/stat", (long)pid);
    gchar *s = NULL;
    if (!g_file_get_contents(path, &s, NULL, NULL))
        return false;
    char *rp = strrchr(s, ')');
    char st = (rp && rp[2]) ? rp[2] : '?';
    g_free(s);
    return st != 'Z' && st != 'X';
}

/* the window that was embedded here moved on (e.g. its config box
 * became a session in a new tab) — keep this tab alive by plugging a
 * fresh config box into the same socket */
static void respawn_config_box(Plug *pl)
{
    Inst *in = pl->in;
    if (!in->putty_bin)
        return;
    Window xid = gtk_socket_get_id(GTK_SOCKET(pl->sock));
    if (!xid)
        return;
    char plug_id[32];
    snprintf(plug_id, sizeof plug_id, "%lu", (unsigned long)xid);
    char *argv[] = { in->putty_bin, NULL };
    gchar **envv = g_get_environ();
    envv = g_environ_setenv(envv, "PUTTY_PLUG_ID", plug_id, TRUE);
    if (in->plug_sock_path)
        envv = g_environ_setenv(envv, "PUTTY9_PLUG_SOCK",
                                in->plug_sock_path, TRUE);
    envv = g_environ_setenv(envv, "PUTTY_TITLE",
                            pl->title ? pl->title : "putty", TRUE);
    GError *err = NULL;
    GPid pid = -1;
    g_spawn_async(NULL, argv, envv, G_SPAWN_DO_NOT_REAP_CHILD,
                  NULL, NULL, &pid, &err);
    g_strfreev(envv);
    if (err) {
        g_error_free(err);
        return;
    }
    guint watch = g_child_watch_add(pid, on_child_exit, in);
    g_hash_table_insert(in->child_watches, GINT_TO_POINTER(pid), GUINT_TO_POINTER(watch));
    pl->pid = pid;   /* the fresh putty now owns this tab */
}

/* a config box's command channel ("cmd\n" on PUTTY9_PLUG_SOCK) — the
 * plugin writes `load NAME` here to populate the live config box */
typedef struct {
    GPid pid;                 /* owning putty process (SO_PEERCRED) */
    GSocketConnection *conn;  /* ref'd; keeps the channel open */
} CmdConn;

static void cmd_conn_free(CmdConn *c)
{
    g_object_unref(c->conn);
    g_free(c);
}

static void drop_cmd_conn_for_pid(Inst *in, GPid pid)
{
    for (guint i = 0; i < in->cmd_conns->len; i++) {
        CmdConn *c = g_ptr_array_index(in->cmd_conns, i);
        if (c->pid == pid) {
            g_ptr_array_remove_index(in->cmd_conns, i);
            cmd_conn_free(c);
            return;
        }
    }
}

static bool other_config_tab(Inst *in, Plug *skip)
{
    for (guint i = 0; i < in->plugs->len; i++) {
        Plug *pl = g_ptr_array_index(in->plugs, i);
        if (pl != skip && pl->is_config)
            return true;
    }
    return false;
}

static gboolean on_plug_removed(GtkSocket *sock, gpointer data)
{
    Plug *pl = data;
    plug_detach(pl);
    if (other_config_tab(pl->in, pl)) {
        /* a Configuration box already lives in another tab — drop this
         * vacated tab instead of stacking up more config boxes */
        tab_remove(pl);
    } else if (pid_alive(pl->pid)) {
        respawn_config_box(pl);
    }
    /* else the process is gone — child-exit removes the tab */
    /* GTK destroys the socket on FALSE. Both respawn and child-exit
     * cleanup need it to stay valid until the tab is removed. */
    return TRUE;
}

static void on_tab_close(GtkButton *b, gpointer data)
{
    Plug *pl = data;
    Inst *in = pl->in;
    if (pl->pid > 0)
        kill((pid_t)pl->pid, SIGHUP);
    tab_remove(pl);
    (void)b;
    (void)in;
}

static void on_child_exit(GPid pid, gint status, gpointer data)
{
    Inst *in = data;
    (void)status;
    g_spawn_close_pid(pid);
    g_hash_table_remove(in->child_watches, GINT_TO_POINTER(pid));
    /* drop any tabs the dead process owned */
    for (guint i = 0; i < in->plugs->len; ) {
        Plug *pl = g_ptr_array_index(in->plugs, i);
        if (pl->pid == pid)
            tab_remove(pl);
        else
            i++;
    }
    drop_cmd_conn_for_pid(in, pid);
}

static void plug_close_tab(Plug *pl)
{
    if (pl->pid > 0)
        kill((pid_t)pl->pid, SIGHUP);
    tab_remove(pl);
}

/* spawn the real putty; it asks us for sockets over PUTTY9_PLUG_SOCK */
static void spawn_putty(Inst *in, char **argv, const char *title)
{
    if (in->waiting_for_pane) {
        t9_announce(in, "Network pane unavailable. Wait for the pane ID before connecting.");
        return;
    }
    if (!in->putty_bin) {
        t9_announce(in, "putty binary not found — set PUTTY_BIN to a patched build or install putty9");
        return;
    }
    GPtrArray *args = g_ptr_array_new();
    g_ptr_array_add(args, (gpointer)in->putty_bin);
    // PuTTY expects a separate -P argument for a single host:port target.
    // Preserve raw argument lists, URI schemes and unbracketed IPv6.
    g_autofree char *target = NULL;
    const char *colon = NULL;
    if (argv && argv[0] && !argv[1] && argv[0][0] != '-' &&
        !strstr(argv[0], "://")) {
        const char *host = strrchr(argv[0], '@');
        host = host ? host + 1 : argv[0];
        colon = strrchr(host, ':');
        if (colon && colon > host && (colon == strchr(host, ':') || colon[-1] == ']') &&
            g_ascii_string_to_unsigned(colon + 1, 10, 1, 65535, NULL, NULL))
            target = g_strndup(argv[0], colon - argv[0]);
    }
    if (target) {
        g_ptr_array_add(args, (char *)"-P");
        g_ptr_array_add(args, (char *)(colon + 1));
        g_ptr_array_add(args, target);
    } else {
        for (char **a = argv; a && *a; a++)
            g_ptr_array_add(args, *a);
    }
    g_ptr_array_add(args, NULL);

    gchar **envv = g_get_environ();
    if (in->plug_sock_path)
        envv = g_environ_setenv(envv, "PUTTY9_PLUG_SOCK",
                                in->plug_sock_path, TRUE);
    envv = g_environ_setenv(envv, "PUTTY_TITLE",
                            title && *title ? title : "putty", TRUE);

    GError *err = NULL;
    GPid pid = -1;
    g_spawn_async(NULL, (gchar **)args->pdata, envv,
                  G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &pid, &err);
    g_ptr_array_free(args, FALSE);
    g_strfreev(envv);
    if (err) {
        t9_announce(in, err->message);
        g_error_free(err);
        return;
    }
    guint watch = g_child_watch_add(pid, on_child_exit, in);
    g_hash_table_insert(in->child_watches, GINT_TO_POINTER(pid), GUINT_TO_POINTER(watch));

    char *msg = g_strdup_printf("putty session opened: %s", title);
    t9_announce(in, msg);
    g_free(msg);
}

/* a putty process is asking for a socket to embed in — give it a new
 * tab and answer with the socket's X window id */
static gboolean plug_req_incoming(GSocketService *,
                                  GSocketConnection *conn,
                                  GObject *, gpointer data)
{
    Inst *in = data;
    char buf[256] = {0};
    gssize n = g_input_stream_read(
        g_io_stream_get_input_stream(G_IO_STREAM(conn)),
        buf, sizeof buf - 1, NULL, NULL);
    if (n <= 0)
        return FALSE;
    g_strchomp(buf);

    if (!strcmp(buf, "cmd")) {
        /* a config box opened a command channel — keep the connection
         * and bind it to the asking process's pid */
        GPid pid = 0;
        GCredentials *cred = g_socket_get_credentials(
            g_socket_connection_get_socket(conn), NULL);
        if (cred) {
            pid = (GPid)g_credentials_get_unix_pid(cred, NULL);
            g_object_unref(cred);
        }
        CmdConn *c = g_new0(CmdConn, 1);
        c->pid = pid;
        c->conn = g_object_ref(conn);
        g_ptr_array_add(in->cmd_conns, c);
        return FALSE;
    }

    const char *title = buf;
    if (!strncmp(title, "plug ", 5))
        title += 5;
    bool is_config = false;
    if (!strncmp(title, "cfg ", 4)) {   /* config box tags its request */
        is_config = true;
        title += 4;
    }
    if (!*title)
        title = "putty";

    /* who is asking — so the tab's close button can kill the process */
    GPid pid = 0;
    GCredentials *cred = g_socket_get_credentials(
        g_socket_connection_get_socket(conn), NULL);
    if (cred) {
        pid = (GPid)g_credentials_get_unix_pid(cred, NULL);
        g_object_unref(cred);
    }

    /* the window may not be realized yet (auto-spawn at startup) */
    if (in->window && !gtk_widget_get_realized(in->window))
        gtk_widget_realize(in->window);

    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *sock = gtk_socket_new();
    gtk_widget_set_can_focus(sock, TRUE);
    /* Reserve space for PuTTY's bottom action row before sizing the VTE. */
    if (is_config)
        gtk_widget_set_size_request(sock, -1, 570);
    gtk_box_pack_start(GTK_BOX(page), sock, TRUE, TRUE, 0);

    GtkWidget *hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
    GtkWidget *label = gtk_label_new(title);
    GtkWidget *x = gtk_button_new_from_icon_name("window-close-symbolic",
                                               GTK_ICON_SIZE_MENU);
    gtk_button_set_relief(GTK_BUTTON(x), GTK_RELIEF_NONE);
    gtk_box_pack_start(GTK_BOX(hbox), label, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(hbox), x, FALSE, FALSE, 0);
    gtk_widget_show_all(hbox);

    gtk_notebook_append_page(GTK_NOTEBOOK(in->notebook), page, hbox);
    gtk_notebook_set_tab_reorderable(GTK_NOTEBOOK(in->notebook),
                                     page, TRUE);
    gtk_widget_show_all(page);
    gtk_notebook_set_current_page(
        GTK_NOTEBOOK(in->notebook),
        gtk_notebook_page_num(GTK_NOTEBOOK(in->notebook), page));
    gtk_widget_realize(sock);

    Plug *pl = g_new0(Plug, 1);
    pl->in = in;
    pl->sock = sock;
    pl->page = page;
    pl->label = label;
    pl->title = g_strdup(title);
    pl->pid = pid;
    pl->is_config = is_config;
    g_signal_connect(sock, "plug-added",
                     G_CALLBACK(on_plug_added), pl);
    g_signal_connect(sock, "plug-removed",
                     G_CALLBACK(on_plug_removed), pl);
    g_signal_connect(x, "clicked", G_CALLBACK(on_tab_close), pl);
    g_ptr_array_add(in->plugs, pl);

    char reply[32];
    int len = snprintf(reply, sizeof reply, "%lu\n",
                       (unsigned long)gtk_socket_get_id(
                           GTK_SOCKET(sock)));
    g_output_stream_write_all(
        g_io_stream_get_output_stream(G_IO_STREAM(conn)),
        reply, len, NULL, NULL, NULL);
    return FALSE;
}

static void setup_plug_socket(Inst *in, const char *dir)
{
    in->plug_sock_path = g_strdup_printf("%s/plug", dir);
    GSocketAddress *addr = G_SOCKET_ADDRESS(
        g_unix_socket_address_new(in->plug_sock_path));
    in->plug_listener = g_socket_service_new();
    g_socket_listener_add_address(
        G_SOCKET_LISTENER(in->plug_listener), addr,
        G_SOCKET_TYPE_STREAM, G_SOCKET_PROTOCOL_DEFAULT,
        NULL, NULL, NULL);
    g_object_unref(addr);
    g_signal_connect(in->plug_listener, "incoming",
                     G_CALLBACK(plug_req_incoming), in);
}

static Plug *current_plug(Inst *in)
{
    int n = gtk_notebook_get_current_page(GTK_NOTEBOOK(in->notebook));
    GtkWidget *page =
        gtk_notebook_get_nth_page(GTK_NOTEBOOK(in->notebook), n);
    for (guint i = 0; i < in->plugs->len; i++) {
        Plug *pl = g_ptr_array_index(in->plugs, i);
        if (pl->page == page)
            return pl;
    }
    return NULL;
}

/* ---------------- command socket ---------------- */

/* `putty save NAME [args]` — write a saved-session file directly into
 * ~/.putty/sessions/ (the same place PuTTY's own Save button writes).
 * With no args, the current tab's putty command line is saved instead. */
struct save_parse {
    char proto[16], host[256], user[128], load[128], cs[64];
    int port;
};

static void save_parse_args(struct save_parse *sp, char **a, int n)
{
    for (int i = 0; i < n; i++) {
        const char *f = a[i];
        if (!strcmp(f, "-ssh")) strcpy(sp->proto, "ssh");
        else if (!strcmp(f, "-telnet")) strcpy(sp->proto, "telnet");
        else if (!strcmp(f, "-rlogin")) strcpy(sp->proto, "rlogin");
        else if (!strcmp(f, "-raw")) strcpy(sp->proto, "raw");
        else if (!strcmp(f, "-serial")) strcpy(sp->proto, "serial");
        else if (!strcmp(f, "-supdup")) strcpy(sp->proto, "supdup");
        else if ((!strcmp(f, "-P") || !strcmp(f, "-p")) && i + 1 < n)
            sp->port = atoi(a[++i]);
        else if (!strcmp(f, "-l") && i + 1 < n)
            g_strlcpy(sp->user, a[++i], sizeof sp->user);
        else if (!strcmp(f, "-load") && i + 1 < n)
            g_strlcpy(sp->load, a[++i], sizeof sp->load);
        else if (!strcmp(f, "-cs") && i + 1 < n)
            g_strlcpy(sp->cs, a[++i], sizeof sp->cs);
        else if (f[0] != '-') {
            const char *at = strchr(f, '@');
            const char *h = at ? at + 1 : f;
            if (at) {
                size_t l = (size_t)(at - f);
                if (l >= sizeof sp->user) l = sizeof sp->user - 1;
                memcpy(sp->user, f, l);
                sp->user[l] = 0;
            }
            const char *col = strrchr(h, ':');
            if (col && col[1] && atoi(col + 1) > 0) {
                sp->port = atoi(col + 1);
                g_strlcpy(sp->host, h,
                          MIN((size_t)(col - h) + 1, sizeof sp->host));
            } else
                g_strlcpy(sp->host, h, sizeof sp->host);
        }
    }
}

static void save_session_cmd(Inst *in, const char *name,
                             char **a, int n, GString *out)
{
    if (strchr(name, '/') || !strcmp(name, "..") || !*name) {
        g_string_append(out, "putty save: bad session name\n");
        return;
    }
    struct save_parse sp = {0};
    strcpy(sp.proto, "ssh");
    if (n > 0) {
        save_parse_args(&sp, a, n);
    } else {
        /* no args — reconstruct from the current tab's putty cmdline */
        Plug *pl = current_plug(in);
        gchar *cmdline = NULL;
        gsize len = 0;
        if (pl && pl->pid > 0) {
            char *p = g_strdup_printf("/proc/%ld/cmdline",
                                      (long)pl->pid);
            g_file_get_contents(p, &cmdline, &len, NULL);
            g_free(p);
        }
        if (cmdline) {
            char *argv[64];
            int ac = 0;
            char *s = cmdline + strlen(cmdline) + 1;   /* skip argv[0] */
            while (s < cmdline + len && *s && ac < 63) {
                argv[ac++] = s;
                s += strlen(s) + 1;
            }
            save_parse_args(&sp, argv, ac);
            g_free(cmdline);
        }
    }

    if (!sp.host[0] && !sp.load[0]) {
        g_string_append(out,
            "usage: putty save NAME [[user@]host[:port] | putty args]\n");
        return;
    }

    /* run the patched putty itself: `-saveas` builds the full Conf
     * through the normal command-line path and writes it with
     * save_settings — byte-identical to the Save button's file */
    if (!in->putty_bin) {
        g_string_append(out, "putty save: putty binary not found\n");
        return;
    }
    GPtrArray *args = g_ptr_array_new();
    GPtrArray *owned = g_ptr_array_new();
    g_ptr_array_add(args, in->putty_bin);
    g_ptr_array_add(args, (char *)"-saveas");
    g_ptr_array_add(args, (char *)name);
    if (sp.load[0]) {
        g_ptr_array_add(args, (char *)"-load");
        g_ptr_array_add(args, sp.load);
    }
    if (strcmp(sp.proto, "ssh")) {
        char *flag = g_strdup_printf("-%s", sp.proto);
        g_ptr_array_add(args, flag);
        g_ptr_array_add(owned, flag);
    }
    if (sp.port) {
        char *pn = g_strdup_printf("%d", sp.port);
        g_ptr_array_add(args, (char *)"-P");
        g_ptr_array_add(args, pn);
        g_ptr_array_add(owned, pn);
    }
    if (sp.user[0]) {
        g_ptr_array_add(args, (char *)"-l");
        g_ptr_array_add(args, g_strdup(sp.user));
        g_ptr_array_add(owned, g_ptr_array_index(args, args->len - 1));
    }
    if (sp.host[0]) {
        char *h = g_strdup(sp.host);
        g_ptr_array_add(args, h);
        g_ptr_array_add(owned, h);
    }
    /* -cs: keep the user's charset; when loading a session its own
     * charset is already in the file; otherwise match the config
     * box's UTF-8 default */
    if (sp.cs[0]) {
        g_ptr_array_add(args, (char *)"-cs");
        g_ptr_array_add(args, sp.cs);
    } else if (!sp.load[0]) {
        g_ptr_array_add(args, (char *)"-cs");
        g_ptr_array_add(args, (char *)"UTF-8");
    }
    g_ptr_array_add(args, NULL);

    gchar *sout = NULL, *serr = NULL;
    gint status = 0;
    GError *err = NULL;
    g_spawn_sync(NULL, (gchar **)args->pdata, NULL,
                 G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD,
                 NULL, NULL, &sout, &serr, &status, &err);
    g_ptr_array_foreach(owned, (GFunc)g_free, NULL);
    g_ptr_array_free(owned, TRUE);
    g_ptr_array_free(args, FALSE);
    if (err) {
        g_string_append_printf(out, "putty save: %s\n", err->message);
        g_error_free(err);
    } else if (status != 0) {
        /* real failure — surface stderr (putty's own error text) */
        if (serr && *serr)
            g_string_append(out, serr);
        else
            g_string_append_printf(out, "putty save: putty exited %d\n",
                                   status);
    } else if (sout && *sout)
        g_string_append(out, sout);
    else
        g_string_append_printf(out, "saved session '%s'\n", name);
    g_free(sout);
    g_free(serr);
}

static const char help_text[] =
    "putty commands:\n"
    "  putty [putty args]      open the real PuTTY embedded (any PuTTY\n"
    "                          command line: user@host, -load NAME,\n"
    "                          -ssh/-telnet/-rlogin/-raw/-serial,\n"
    "                          -P port, -l user, -sshlog file, ...)\n"
    "  putty                   PuTTY with no args — its config box opens\n"
    "                          and the session embeds here when you Open\n"
    "  putty sessions          list saved PuTTY sessions\n"
    "  putty load NAME         load session NAME into the open\n"
    "                          Configuration box (the Load button), or\n"
    "                          open one pre-loaded with it\n"
    "  putty open              list saved sessions\n"
    "  putty open NAME         open saved session NAME\n"
    "  putty open <args>       open with raw putty args\n"
    "  putty save NAME [args]  save args (or the current tab's command\n"
    "                          line) as a PuTTY saved session\n"
    "  putty close             close the current session tab\n"
    "  putty quit              close the window\n"
    "  putty help              this text\n"
    "The `ssh` function is an alias for `putty`.\n";

static int list_saved_sessions(GString *out)
{
    char *dir = g_build_filename(g_get_home_dir(), ".putty",
                                 "sessions", NULL);
    GDir *d = g_dir_open(dir, 0, NULL);
    int count = 0;
    if (d) {
        const gchar *name;
        while ((name = g_dir_read_name(d))) {
            g_string_append_printf(out, "  %s\n", name);
            count++;
        }
        g_dir_close(d);
    }
    if (!count)
        g_string_append(out, "  (none saved — `putty save NAME` first)\n");
    g_free(dir);
    return count;
}

static bool saved_session_exists(const char *name)
{
    char *path = g_build_filename(g_get_home_dir(), ".putty",
                                  "sessions", name, NULL);
    bool yes = g_file_test(path, G_FILE_TEST_IS_REGULAR);
    g_free(path);
    return yes;
}

static void load_saved_session(Inst *in, const char *name)
{
    /* `open NAME` connects straight away (putty -load); `load NAME`
     * opens the Configuration box with the session loaded — the Load
     * button's behaviour (putty -confbox) */
    char **argv = g_new0(char *, 3);
    argv[0] = (char *)"-load";
    argv[1] = (char *)name;
    spawn_putty(in, argv, name);
    g_free(argv);
}

static void confbox_saved_session(Inst *in, const char *name)
{
    char **argv = g_new0(char *, 3);
    argv[0] = (char *)"-confbox";
    argv[1] = (char *)name;
    spawn_putty(in, argv, name);
    g_free(argv);
}

/* `putty load NAME` = the Load button: if a Configuration box is open,
 * push the session into it over its command channel and raise its tab;
 * otherwise spawn a config box pre-loaded with it */
static void load_into_config_box(Inst *in, const char *name)
{
    if (!saved_session_exists(name)) {
        char *m = g_strdup_printf("no saved session '%s' "
                                  "(see `putty open` for the list)",
                                  name);
        t9_announce(in, m);
        g_free(m);
        return;
    }
    for (guint i = 0; i < in->plugs->len; i++) {
        Plug *pl = g_ptr_array_index(in->plugs, i);
        if (!pl->is_config)
            continue;
        for (guint j = 0; j < in->cmd_conns->len; j++) {
            CmdConn *c = g_ptr_array_index(in->cmd_conns, j);
            if (c->pid != pl->pid)
                continue;
            char *line = g_strdup_printf("load %s\n", name);
            g_output_stream_write_all(
                g_io_stream_get_output_stream(G_IO_STREAM(c->conn)),
                line, strlen(line), NULL, NULL, NULL);
            g_free(line);
            gtk_notebook_set_current_page(
                GTK_NOTEBOOK(in->notebook),
                gtk_notebook_page_num(GTK_NOTEBOOK(in->notebook),
                                      pl->page));
            char *m = g_strdup_printf(
                "loaded '%s' into the PuTTY Configuration box", name);
            t9_announce(in, m);
            g_free(m);
            return;
        }
    }
    confbox_saved_session(in, name);
}

static char *cmd_dispatch(Inst *in, char **a, int n)
{
    GString *out = g_string_new(NULL);
    if (n == 0)
        return g_string_free(out, FALSE);
    if (!strcmp(a[0], "help") || !strcmp(a[0], "?")) {
        g_string_append(out, help_text);
    } else if (!strcmp(a[0], "sessions")) {
        list_saved_sessions(out);
    } else if (!strcmp(a[0], "save") && n > 1) {
        save_session_cmd(in, a[1], a + 2, n - 2, out);
    } else if (!strcmp(a[0], "load") && n > 1) {
        load_into_config_box(in, a[1]);
    } else if (!strcmp(a[0], "open") || !strcmp(a[0], "connect")) {
        if (n < 2) {
            /* bare `open` — list saved sessions to choose from */
            g_string_append(out, "saved sessions:\n");
            list_saved_sessions(out);
            g_string_append(out,
                "use `putty open NAME` or "
                "`putty open [user@]host[:port]`\n");
        } else if (n == 2 && a[1][0] != '-' &&
                   saved_session_exists(a[1])) {
            /* `open NAME` on a saved session loads it */
            load_saved_session(in, a[1]);
        } else {
            GString *t = g_string_new(NULL);
            for (int i = 1; i < n; i++) {
                if (i > 1) g_string_append_c(t, ' ');
                g_string_append(t, a[i]);
            }
            spawn_putty(in, a + 1, t->str);
            g_string_free(t, TRUE);
        }
    } else if (!strcmp(a[0], "close")) {
        Plug *pl = current_plug(in);
        if (pl) {
            plug_close_tab(pl);
            g_string_append(out, "closed\n");
        } else
            g_string_append(out, "no session tab\n");
    } else if (!strcmp(a[0], "quit") || !strcmp(a[0], "exit")) {
        if (in->host->close_window)
            in->host->close_window(in->window);
    } else {
        /* anything else = raw putty command line */
        GString *t = g_string_new(NULL);
        for (int i = 0; i < n; i++) {
            if (i) g_string_append_c(t, ' ');
            g_string_append(t, a[i]);
        }
        spawn_putty(in, a, t->str);
        g_string_free(t, TRUE);
    }
    return g_string_free(out, FALSE);
}

static gboolean cmd_incoming(GSocketService *, GSocketConnection *conn,
                             GObject *, gpointer data)
{
    Inst *in = data;
    char buf[8192];
    GString *raw = g_string_new(NULL);
    gssize n;
    GInputStream *is = g_io_stream_get_input_stream(G_IO_STREAM(conn));
    while ((n = g_input_stream_read(is, buf, sizeof buf, NULL, NULL)) > 0)
        g_string_append_len(raw, buf, n);

    char **split = g_strsplit(raw->str, "\x1f", -1);
    /* drop empty fields (the shell side sends a trailing separator) */
    GPtrArray *av = g_ptr_array_new();
    for (char **p = split; *p; p++)
        if (**p) g_ptr_array_add(av, *p);
    g_ptr_array_add(av, NULL);
    char *reply = cmd_dispatch(in, (char **)av->pdata, (int)av->len - 1);
    g_ptr_array_free(av, FALSE);
    g_strfreev(split);
    g_string_free(raw, TRUE);
    if (reply && *reply)
        g_output_stream_write_all(
            g_io_stream_get_output_stream(G_IO_STREAM(conn)),
            reply, strlen(reply), NULL, NULL, NULL);
    g_free(reply);
    return FALSE;
}

static void setup_cmd_socket(Inst *in)
{
    g_autofree char *dir =
        g_dir_make_tmp("putty-terminal9-XXXXXX", NULL);
    if (!dir) return;
    in->cmd_sock_path = g_strdup_printf("%s/cmd", dir);
    GSocketAddress *addr = G_SOCKET_ADDRESS(
        g_unix_socket_address_new(in->cmd_sock_path));
    in->cmd_listener = g_socket_service_new();
    g_socket_listener_add_address(
        G_SOCKET_LISTENER(in->cmd_listener), addr, G_SOCKET_TYPE_STREAM,
        G_SOCKET_PROTOCOL_DEFAULT, NULL, NULL, NULL);
    g_object_unref(addr);
    g_signal_connect(in->cmd_listener, "incoming",
                     G_CALLBACK(cmd_incoming), in);
    setup_plug_socket(in, dir);
}

/* ---------------- control pane ---------------- */

static const char pane_rc[] =
"# generated by putty-terminal9 — do not edit\n"
"if [[ -n ${TERMINAL9_MODE_SOCK-} && -S $TERMINAL9_MODE_SOCK ]]; then\n"
"  ( python3 - \"$TERMINAL9_MODE_SOCK\" \"$PPID\" 2>/dev/null <<'__PT_JOIN__' &\n"
"import array, os, socket, sys\n"
"mode, root = sys.argv[1], int(sys.argv[2])\n"
"tag = os.path.basename(mode).rsplit('-', 1)[-1]\n"
"def pane_leaf(pid):\n"
"    try:\n"
"        with open('/proc/%d/cgroup' % pid) as h:\n"
"            return h.read().strip().rsplit('/', 1)[-1]\n"
"    except OSError:\n"
"        return ''\n"
"handoff = os.environ.get('TERMINAL9_PANE_HANDOFF', '')\n"
"if not handoff:\n"
"    p = root\n"
"    for _ in range(16):\n"
"        try:\n"
"            with open('/proc/%d/stat' % p, 'rb') as h:\n"
"                p = int(h.read().rsplit(b')', 1)[1].split()[1])\n"
"        except (OSError, IndexError, ValueError):\n"
"            break\n"
"        if p <= 1:\n"
"            break\n"
"        leaf = pane_leaf(p)\n"
"        if leaf.startswith('pane') and tag not in leaf:\n"
"            handoff = leaf\n"
"            break\n"
"def foreign_pane(pid):\n"
"    leaf = pane_leaf(pid)\n"
"    if not leaf.startswith('pane') or tag in leaf:\n"
"        return False\n"
"    return not handoff or handoff not in leaf\n"
"def tree():\n"
"    ppid = {}\n"
"    for d in os.listdir('/proc'):\n"
"        if not d.isdigit():\n"
"            continue\n"
"        try:\n"
"            with open('/proc/' + d + '/stat', 'rb') as h:\n"
"                ppid[int(d)] = int(h.read().rsplit(b')', 1)[1].split()[1])\n"
"        except (OSError, IndexError, ValueError):\n"
"            pass\n"
"    todo, seen = [root], set()\n"
"    while todo:\n"
"        p = todo.pop()\n"
"        if p in seen or (p != root and foreign_pane(p)):\n"
"            continue\n"
"        seen.add(p)\n"
"        todo += [c for c, pp in ppid.items() if pp == p]\n"
"    return seen\n"
"import time\n"
"for _ in range(20):\n"
"    strays = [p for p in tree() if tag not in pane_leaf(p)]\n"
"    fds = array.array('i')\n"
"    for p in strays:\n"
"        try:\n"
"            fds.append(os.pidfd_open(p))\n"
"        except (OSError, AttributeError):\n"
"            pass\n"
"    if fds:\n"
"        try:\n"
"            s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)\n"
"            s.settimeout(3)\n"
"            s.connect(mode)\n"
"            s.sendmsg([b'join'], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, fds)])\n"
"            s.close()\n"
"        except OSError:\n"
"            pass\n"
"    time.sleep(0.4)\n"
"__PT_JOIN__\n"
"  )\n"
"  if [[ $(terminal9-networkctl status 2>/dev/null) == *disabled* ]]; then\n"
"    printf '%s\\n' 'Terminal9: per-connection approval is off; run terminal9-networkctl enable to turn it on.' >&2\n"
"  fi\n"
"fi\n"
"_st_src=\n"
"for _st_f in \"$TERMINAL9_RESOURCE_ROOT/shell/terminal9.bashrc\" "
"             \"$TERMINAL9_RESOURCE_ROOT/terminal9.bashrc\" "
"             \"$TERMINAL9_SOURCE_ROOT/shell/terminal9.bashrc\" "
"             /usr/share/terminal9/terminal9.bashrc "
"             \"$HOME/.local/share/terminal9/terminal9.bashrc\"; do\n"
"    [[ -f $_st_f ]] && { _st_src=$_st_f; break; }\n"
"done\n"
"if [[ -n $_st_src ]]; then source \"$_st_src\"; else\n"
"    [[ -f /etc/bash.bashrc ]] && source /etc/bash.bashrc\n"
"    [[ -f ~/.bashrc ]] && source ~/.bashrc\n"
"fi\n"
"unset _st_src _st_f\n"
"\n"
"putty() {\n"
"    local _pt_l\n"
"    printf -v _pt_l '%s\\x1f' \"$@\"\n"
"    python3 - \"$PUTTY9_SOCKET\" \"$_pt_l\" <<'__PT_PY__'\n"
"import socket, sys\n"
"s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)\n"
"s.connect(sys.argv[1])\n"
"s.sendall(sys.argv[2].encode('utf-8'))\n"
"s.shutdown(socket.SHUT_WR)\n"
"out = b''\n"
"while True:\n"
"    d = s.recv(65536)\n"
"    if not d: break\n"
"    out += d\n"
"sys.stdout.write(out.decode('utf-8', 'replace'))\n"
"__PT_PY__\n"
"}\n"
"ssh() { putty \"$@\"; }\n";

static void write_pane_rc(Inst *in)
{
    char *path = g_strdup_printf("%s/pane.rc", in->data_dir);
    g_file_set_contents(path, pane_rc, -1, NULL);
    g_free(path);
}

/* A regular Terminal9 pane runs its shell under the network launcher
 * (/usr/libexec/terminal9-network/launch): it registers the pane with
 * the broker — cgroup policy + TERMINAL9_MODE_SOCK for 9netns /
 * terminal9-networkctl — and hands the child a lease pipe on fd 3 so
 * the broker releases the pane when it dies. Mirror that when the
 * helpers are installed; fall back to a direct shell otherwise. */
static void lease_fd3_setup(gpointer data)
{
    int rd = *(int *)data;
    if (rd != 3)
        dup2(rd, 3);
}

static void lease_close_on_destroy(GtkWidget *, gpointer data)
{
    int *fds = data;
    close(fds[0]);
    close(fds[1]);
    g_free(fds);
}

/* Current cgroup leaf of this process, when it is a terminal9 pane. */
static char *self_pane_leaf(void)
{
    char *cg = NULL;
    if (!g_file_get_contents("/proc/self/cgroup", &cg, NULL, NULL) || !cg)
        return NULL;
    g_strchomp(cg);
    const char *leaf = strrchr(cg, '/');
    leaf = leaf ? leaf + 1 : cg;
    char *out = g_str_has_prefix(leaf, "pane") ? g_strdup(leaf) : NULL;
    g_free(cg);
    /* cgroup leaves use pane_XXXXXXXX; show the pane name form pane-XXXXXXXX
       so the title matches the approval popups */
    if (out && out[4] == '_')
        out[4] = '-';
    return out;
}

static void open_initial_target(Inst *in, const char *target)
{
    char *args[] = {(char *)target, NULL};
    if (target && *target)
        spawn_putty(in, args, target);
    else
        spawn_putty(in, NULL, "putty");
}

/* Even the configuration window must inherit the new pane before it can open sockets. */
static gboolean pane_title_poll(gpointer data)
{
    Inst *in = data;
    g_autofree char *leaf = self_pane_leaf();
    if (!leaf || g_strcmp0(leaf, in->inherited_pane) == 0) {
        if (++in->pane_title_ticks < 60) return G_SOURCE_CONTINUE;
        in->pane_title_source = 0;
        t9_announce(in, "Network pane unavailable. Reopen the window to retry.");
        return G_SOURCE_REMOVE;
    }
    in->pane_title_source = 0;
    in->waiting_for_pane = FALSE;
    if (in->host && in->host->set_window_title) {
        g_autofree char *title = g_strdup_printf("terminal9-PuTTY [%s]", leaf);
        in->host->set_window_title(in->window, title);
    }
    open_initial_target(in, in->pending_target);
    g_clear_pointer(&in->pending_target, g_free);
    return G_SOURCE_REMOVE;
}

static void spawn_control_shell(Inst *in, GtkWidget *vte)
{
    write_pane_rc(in);
    char *rc = g_strdup_printf("%s/pane.rc", in->data_dir);
    char *argv[] = {(char *)"/bin/bash", (char *)"--rcfile", rc,
                    (char *)"-i", NULL};
    const char *launcher = g_getenv("TERMINAL9_LAUNCHER");
    if (!launcher || !*launcher)
        launcher = "/usr/libexec/terminal9-network/launch";
    const gboolean have_launcher = g_file_test(launcher, G_FILE_TEST_IS_REGULAR);
    const gboolean have_broker = g_file_test("/run/terminal9-network/control", G_FILE_TEST_EXISTS);
    // Standalone installations without Terminal9 have neither component.
    in->inherited_pane = self_pane_leaf();
    in->waiting_for_pane = have_launcher || have_broker || in->inherited_pane != NULL;
    int lease[2] = {-1, -1};
    char *argv_net[] = {(char *)"/usr/bin/python3", (char *)"-I",
                        (char *)launcher, (char *)"/bin/bash",
                        (char *)"--rcfile", rc, (char *)"-i", NULL};
    char **use_argv = argv;
    GSpawnChildSetupFunc setup = NULL;
    gpointer setup_data = NULL;
    if (have_launcher && have_broker && pipe2(lease, O_CLOEXEC) == 0) {
        use_argv = argv_net;
        setup = lease_fd3_setup;
        setup_data = &lease[0];
        int *keep = g_new(int, 2);
        keep[0] = lease[0];
        keep[1] = lease[1];
        g_signal_connect(vte, "destroy",
                         G_CALLBACK(lease_close_on_destroy), keep);
    }

    gchar **envv = g_get_environ();
    /* VTE merges envv over environ instead of replacing it, so the
     * window-plugin marker can only be blanked, not removed. The broker's
     * plugin check requires a non-empty value, so "" unmarks the pane. */
    envv = g_environ_setenv(envv, "TERMINAL9_WINDOW_PLUGIN", "", TRUE);
    /* The pane's join script cannot discover this window's starting pane
     * by walking PPIDs — the window daemonizes (ppid 1) — so export our
     * current cgroup leaf: it is the spawning pane the join must move our
     * whole process tree out of. */
    {
        g_autofree gchar *cg = NULL;
        if (g_file_get_contents("/proc/self/cgroup", &cg, NULL, NULL) && cg) {
            g_strchomp(cg);
            const char *leaf = strrchr(cg, '/');
            leaf = leaf ? leaf + 1 : cg;
            if (g_str_has_prefix(leaf, "pane"))
                envv = g_environ_setenv(envv, "TERMINAL9_PANE_HANDOFF",
                                        leaf, TRUE);
        }
    }
    /* Self-owned: windows spawned from this pane chain under THIS window's
     * pid, not the window/pane it was launched from. */
    {
        char self_id[32];
        snprintf(self_id, sizeof self_id, "%ld", (long)getpid());
        envv = g_environ_setenv(envv, "TERM9_OWNER", self_id, TRUE);
    }
    envv = g_environ_setenv(envv, "TERM", "xterm-256color", TRUE);
    envv = g_environ_setenv(envv, "COLORTERM", "truecolor", TRUE);
    if (!g_environ_getenv(envv, "TERMINAL9_HISTORY_BIN")) {
        const char *hist_bin = g_environ_getenv(envv, "TERMINAL9_BIN");
        g_autofree gchar *self =
            g_file_read_link("/proc/self/exe", NULL);
        g_autofree gchar *base =
            self ? g_path_get_basename(self) : NULL;
        g_autofree gchar *repo_bin = g_build_filename(
            g_get_home_dir(), "CascadeProjects", "terminal9-3.1",
            "terminal9", NULL);
        if (!hist_bin || !*hist_bin) {
            if (base && g_str_has_prefix(base, "terminal9"))
                hist_bin = self;
            else if (g_file_test("/usr/bin/terminal9",
                                 G_FILE_TEST_IS_EXECUTABLE))
                hist_bin = "/usr/bin/terminal9";
            else if (g_file_test(repo_bin, G_FILE_TEST_IS_EXECUTABLE))
                hist_bin = repo_bin;
        }
        if (hist_bin && *hist_bin)
            envv = g_environ_setenv(envv, "TERMINAL9_HISTORY_BIN",
                                    hist_bin, TRUE);
    }
    if (in->cmd_sock_path)
        envv = g_environ_setenv(envv, "PUTTY9_SOCKET",
                                in->cmd_sock_path, TRUE);
    if (in->plug_sock_path)
        envv = g_environ_setenv(envv, "PUTTY9_PLUG_SOCK",
                                in->plug_sock_path, TRUE);

    GError *err = NULL;
    GPid pid = -1;
    vte_terminal_spawn_sync(VTE_TERMINAL(vte), VTE_PTY_DEFAULT,
                            g_get_home_dir(), use_argv, envv,
                            G_SPAWN_DEFAULT, setup, setup_data,
                            &pid, NULL, &err);
    g_strfreev(envv);
    g_free(rc);
    if (err) {
        vte_terminal_feed(VTE_TERMINAL(vte), err->message, -1);
        g_error_free(err);
    }
}

static gboolean ctrl_key(GtkWidget *vte, GdkEventKey *ev, gpointer data)
{
    (void)data;
    if ((ev->state & (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) ==
        (GDK_CONTROL_MASK | GDK_SHIFT_MASK)) {
        switch (ev->keyval) {
          case GDK_KEY_C: case GDK_KEY_Insert:
            vte_terminal_copy_clipboard_format(VTE_TERMINAL(vte),
                                               VTE_FORMAT_TEXT);
            return TRUE;
          case GDK_KEY_V:
            vte_terminal_paste_clipboard(VTE_TERMINAL(vte));
            return TRUE;
        }
    }
    if ((ev->state & GDK_SHIFT_MASK) && ev->keyval == GDK_KEY_Insert) {
        vte_terminal_paste_clipboard(VTE_TERMINAL(vte));
        return TRUE;
    }
    return FALSE;
}

static void ctrl_child_exit(VteTerminal *v, gint, gpointer d)
{
    Inst *in = d;
    if (in->quiet) return;
    vte_terminal_feed(
        v, "\r\n[control shell exited — close the window]\r\n", -1);
    if (in->host->close_window)
        in->host->close_window(in->window);
}

/* X input focus may be sitting on an embedded putty window (another
 * process) or on a GtkSocket that forwards keys to it — GTK widget
 * focus alone does not move X focus back, so keystrokes would keep
 * going to the plug. Reclaim X focus for our own toplevel whenever the
 * control pane is clicked or receives GTK focus. */
static gboolean ctrl_take_focus(GtkWidget *w, GdkEvent *ev, gpointer data)
{
    Inst *in = data;
    GdkWindow *win = in->window ? gtk_widget_get_window(in->window)
                                : NULL;
    if (win) {
        GdkDisplay *gd = gdk_window_get_display(win);
        gdk_x11_display_error_trap_push(gd);
        XSetInputFocus(gdk_x11_get_default_xdisplay(),
                       gdk_x11_window_get_xid(win), RevertToParent,
                       gtk_get_current_event_time());
        gdk_x11_display_error_trap_pop_ignored(gd);
    }
    if (in->control_vte)
        gtk_widget_grab_focus(in->control_vte);
    return FALSE;
    (void)w; (void)ev;
}

static GtkWidget *make_control_vte(Inst *in)
{
    GtkWidget *vte = vte_terminal_new();
    in->control_vte = vte;
    GdkRGBA fg = {0.9725, 0.8941, 0.3608, 1};
    GdkRGBA bg = {0.0824, 0.5059, 0.1098, 1};
    vte_terminal_set_colors(VTE_TERMINAL(vte), &fg, &bg, NULL, 0);
    // A pane declared private (TERMINAL9_PANE_PRIVATE=1 on the window's
    // environ — see terminal9-native-plugin.h) keeps no scrollback.
    gboolean pane_private =
        g_strcmp0(g_getenv("TERMINAL9_PANE_PRIVATE"), "1") == 0;
    vte_terminal_set_scrollback_lines(VTE_TERMINAL(vte),
                                      pane_private ? 0 : 10000);
    vte_terminal_set_scroll_on_output(VTE_TERMINAL(vte), FALSE);
    vte_terminal_set_scroll_on_keystroke(VTE_TERMINAL(vte), TRUE);
    vte_terminal_set_mouse_autohide(VTE_TERMINAL(vte), TRUE);
    {
        PangoFontDescription *f =
            pango_font_description_from_string("Monospace 10");
        vte_terminal_set_font(VTE_TERMINAL(vte), f);
        pango_font_description_free(f);
    }
    g_signal_connect(vte, "key-press-event", G_CALLBACK(ctrl_key), in);
    g_signal_connect(vte, "child-exited",
                     G_CALLBACK(ctrl_child_exit), in);
    gtk_widget_add_events(vte, GDK_BUTTON_PRESS_MASK |
                          GDK_FOCUS_CHANGE_MASK);
    g_signal_connect(vte, "button-press-event",
                     G_CALLBACK(ctrl_take_focus), in);
    g_signal_connect(vte, "focus-in-event",
                     G_CALLBACK(ctrl_take_focus), in);
    spawn_control_shell(in, vte);
    /* Once the broker's join moves this window into the pane cgroup, our
       /proc/self/cgroup leaf is the pane id — put it in the title bar so
       it's clear which pane's gate owns this window. */
    in->pane_title_ticks = 0;
    if (in->waiting_for_pane)
        in->pane_title_source = g_timeout_add(250, pane_title_poll, in);
    return vte;
}

/* ---------------- ABI ---------------- */

static void menu_load_session(GtkMenuItem *mi, gpointer data)
{
    const char *name = gtk_menu_item_get_label(mi);
    char **a = g_new0(char *, 3);
    a[0] = (char *)"-load";
    a[1] = (char *)name;
    spawn_putty((Inst *)data, a, name);
    g_free(a);
}

/* rebuild the Saved Sessions submenu each time the menu opens */
static void fill_saved_menu(GtkMenuItem *mi, gpointer data)
{
    GtkWidget *sub = gtk_menu_item_get_submenu(mi);
    if (sub)
        gtk_widget_destroy(sub);
    sub = gtk_menu_new();
    gtk_menu_item_set_submenu(mi, sub);
    char *dir = g_build_filename(g_get_home_dir(), ".putty",
                                 "sessions", NULL);
    GDir *d = g_dir_open(dir, 0, NULL);
    int count = 0;
    if (d) {
        const gchar *name;
        while ((name = g_dir_read_name(d))) {
            GtkWidget *item =
                gtk_menu_item_new_with_label(name);
            g_signal_connect(item, "activate",
                             G_CALLBACK(menu_load_session), data);
            gtk_menu_shell_append(GTK_MENU_SHELL(sub), item);
            count++;
        }
        g_dir_close(d);
    }
    if (!count) {
        GtkWidget *item =
            gtk_menu_item_new_with_label("(none saved)");
        gtk_widget_set_sensitive(item, FALSE);
        gtk_menu_shell_append(GTK_MENU_SHELL(sub), item);
    }
    gtk_widget_show_all(sub);
    g_free(dir);
}

static void menu_close_session(Inst *in)
{
    Plug *pl = current_plug(in);
    if (pl)
        plug_close_tab(pl);
}

static void menu_about(Inst *in)
{
    GtkWidget *dlg = gtk_message_dialog_new(
        GTK_WINDOW(in->window), GTK_DIALOG_MODAL,
        GTK_MESSAGE_INFO, GTK_BUTTONS_OK,
        "terminal9-PuTTY — the real PuTTY embedded in Terminal9");
    gtk_message_dialog_format_secondary_text(
        GTK_MESSAGE_DIALOG(dlg),
        "PuTTY is written and maintained by Simon Tatham\n"
        "(https://www.chiark.greenend.org.uk/~sgtatham/).\n"
        "MIT licence.");
    gtk_dialog_run(GTK_DIALOG(dlg));
    gtk_widget_destroy(dlg);
}

static void on_switch_page(GtkNotebook *nb, GtkWidget *page,
                           guint page_num, gpointer data)
{
    /* when the user switches tabs, focus the socket so the embedded
     * putty receives keystrokes (XEmbed focus forwarding) */
    Inst *in = data;
    GList *children = gtk_container_get_children(GTK_CONTAINER(page));
    for (GList *l = children; l; l = l->next)
        if (GTK_IS_SOCKET(l->data)) {
            gtk_widget_grab_focus(GTK_WIDGET(l->data));
            break;
        }
    g_list_free(children);
    /* X focus may still be parked on another tab's plug (a foreign
     * process) — push it onto this page's plug explicitly */
    for (guint i = 0; i < in->plugs->len; i++) {
        Plug *pl = g_ptr_array_index(in->plugs, i);
        if (pl->page == page) {
            plug_focus(pl, gtk_get_current_event_time());
            if (!pl->plug_xid && !pl->focus_idle)
                pl->focus_idle =
                    g_timeout_add(150, deferred_focus, pl);
            break;
        }
    }
    (void)nb; (void)page_num;
}

static void menu_new_session(Inst *in)
{
    spawn_putty(in, NULL, "putty");
}

static void menu_quit(Inst *in)
{
    if (in->host->close_window)
        in->host->close_window(in->window);
}

/* GtkSocket's XEmbed focus handling makes GTK emit a spurious
 * "gdk_window_set_user_time called on non-toplevel" warning every time
 * a plug is focused — silence just that message, pass the rest on.
 * A writer func is used (not g_log_set_handler) because the message
 * reaches stderr without consulting domain handlers on this GLib. */
static GLogWriterOutput t9_gdk_log_filter(GLogLevelFlags lvl,
                                          const GLogField *fields,
                                          gsize n_fields, gpointer data)
{
    for (gsize i = 0; i < n_fields; i++) {
        if (fields[i].key && fields[i].value &&
            strcmp(fields[i].key, "MESSAGE") == 0 &&
            strstr(fields[i].value,
                   "gdk_window_set_user_time called on non-toplevel"))
            return G_LOG_WRITER_HANDLED;
    }
    return g_log_writer_default(lvl, fields, n_fields, data);
}

static GtkWidget *create_window_widget(const Terminal9NativeHostV1 *host,
                                       GtkWidget *window,
                                       const gchar *initial_target,
                                       gboolean private_mode,
                                       gpointer *instance_data,
                                       GError **error)
{
    (void)private_mode; (void)error;
    g_log_set_writer_func(t9_gdk_log_filter, NULL, NULL);
    t9_setup_window_controls(window, NULL, NULL, NULL);
    gtk_window_maximize(GTK_WINDOW(window));
    Inst *in = g_new0(Inst, 1);
    in->host = host;
    in->window = window;
    in->plugs = g_ptr_array_new();
    in->cmd_conns = g_ptr_array_new();
    in->child_watches = g_hash_table_new(g_direct_hash, g_direct_equal);
    in->data_dir = host->get_plugin_data_dir
        ? host->get_plugin_data_dir("putty-terminal9")
        : g_strdup(g_get_tmp_dir());
    in->putty_bin = find_putty_bin();

    setup_cmd_socket(in);

    in->paned = gtk_paned_new(GTK_ORIENTATION_VERTICAL);
    GtkWidget *top_scroll = gtk_scrolled_window_new(NULL, NULL);
    gtk_container_add(GTK_CONTAINER(top_scroll), make_control_vte(in));
    gtk_widget_add_events(top_scroll, GDK_BUTTON_PRESS_MASK);
    g_signal_connect(top_scroll, "button-press-event",
                     G_CALLBACK(ctrl_take_focus), in);
    gtk_paned_pack1(GTK_PANED(in->paned), top_scroll, FALSE, TRUE);
    gtk_widget_set_size_request(top_scroll, -1, 48);

    in->notebook = gtk_notebook_new();
    gtk_notebook_set_scrollable(GTK_NOTEBOOK(in->notebook), TRUE);
    g_signal_connect(in->notebook, "switch-page",
                     G_CALLBACK(on_switch_page), in);
    gtk_paned_pack2(GTK_PANED(in->paned), in->notebook, TRUE, FALSE);
    gtk_paned_set_position(GTK_PANED(in->paned), 160);

    /* PuTTY menu */
    if (host->add_menu) {
        GtkWidget *menu = host->add_menu(window, "putty", "_PuTTY");
        if (menu) {
            GtkWidget *mi = gtk_menu_item_new_with_label("_New Session");
            g_signal_connect_swapped(mi, "activate",
                                     G_CALLBACK(menu_new_session), in);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
            if (host->add_accelerator)
                host->add_accelerator(window, mi, "<Control><Shift>N");

            mi = gtk_menu_item_new_with_label("_Saved Sessions");
            g_signal_connect(mi, "activate",
                             G_CALLBACK(fill_saved_menu), in);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
            fill_saved_menu(GTK_MENU_ITEM(mi), in);

            mi = gtk_menu_item_new_with_label("_Close Session");
            g_signal_connect_swapped(mi, "activate",
                                     G_CALLBACK(menu_close_session), in);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
            if (host->add_accelerator)
                host->add_accelerator(window, mi, "<Control><Shift>W");

            gtk_menu_shell_append(GTK_MENU_SHELL(menu),
                                  gtk_separator_menu_item_new());

            mi = gtk_menu_item_new_with_label("_About PuTTY");
            g_signal_connect_swapped(mi, "activate",
                                     G_CALLBACK(menu_about), in);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);

            gtk_menu_shell_append(GTK_MENU_SHELL(menu),
                                  gtk_separator_menu_item_new());

            mi = gtk_menu_item_new_with_label("_Quit");
            g_signal_connect_swapped(mi, "activate",
                                     G_CALLBACK(menu_quit), in);
            gtk_menu_shell_append(GTK_MENU_SHELL(menu), mi);
            if (host->add_accelerator)
                host->add_accelerator(window, mi, "<Control><Shift>Q");
        }
    }

    /* first embedded putty: it asks us for sockets; its config box
     * gets one tab and the session window gets another on Open */
    if (in->waiting_for_pane)
        in->pending_target = g_strdup(initial_target);
    else
        open_initial_target(in, initial_target);
    t9_announce(in, "Terminal9 pane ready — `putty help` for commands");

    *instance_data = in;
    return in->paned;
}

static void destroy_window_widget(GtkWidget *widget, gpointer instance_data)
{
    Inst *in = instance_data;
    if (!in) return;
    in->quiet = true;
    /* cancel the pane-id poll — it holds a bare Inst* and would fire on
     * freed memory if the window closes before the cgroup join lands */
    if (in->pane_title_source) {
        g_source_remove(in->pane_title_source);
        in->pane_title_source = 0;
    }
    g_free(in->inherited_pane);
    g_free(in->pending_target);
    /* kill every spawned putty, then drop the tabs */
    GHashTableIter iter;
    gpointer key, value;
    g_hash_table_iter_init(&iter, in->child_watches);
    while (g_hash_table_iter_next(&iter, &key, &value)) {
        GPid pid = GPOINTER_TO_INT(key);
        g_source_remove(GPOINTER_TO_UINT(value));
        kill(pid, SIGHUP);
        g_spawn_close_pid(pid);
    }
    g_hash_table_destroy(in->child_watches);
    while (in->plugs->len) {
        Plug *pl = g_ptr_array_index(in->plugs, 0);
        pl->pid = 0;
        tab_remove(pl);
    }
    g_ptr_array_free(in->plugs, TRUE);
    if (in->cmd_listener) {
        g_socket_service_stop(in->cmd_listener);
        g_object_unref(in->cmd_listener);
    }
    if (in->plug_listener) {
        g_socket_service_stop(in->plug_listener);
        g_object_unref(in->plug_listener);
    }
    if (in->cmd_sock_path) {
        char *dir = g_path_get_dirname(in->cmd_sock_path);
        g_remove(in->cmd_sock_path);
        if (in->plug_sock_path) {
            g_remove(in->plug_sock_path);
            g_free(in->plug_sock_path);
        }
        g_rmdir(dir);
        g_free(dir);
        g_free(in->cmd_sock_path);
    }
    g_free(in->data_dir);
    g_free(in->putty_bin);
    g_free(in);
    (void)widget;
}

static const Terminal9NativePluginV1 plugin_v1 = {
    TERMINAL9_NATIVE_PLUGIN_ABI_VERSION,
    sizeof(Terminal9NativePluginV1),
    "putty-terminal9",
    "terminal9-PuTTY",
    &create_window_widget,
    &destroy_window_widget,
};

extern const Terminal9NativePluginV1 *
terminal9_native_plugin_init_v1(const Terminal9NativeHostV1 *host)
{
    if (!host || host->abi_version != TERMINAL9_NATIVE_PLUGIN_ABI_VERSION)
        return NULL;
    return &plugin_v1;
}
