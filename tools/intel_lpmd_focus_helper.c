// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * intel_lpmd_focus_helper.c: KDE Plasma focused-window PID relay
 *
 * Copyright (C) 2026 Intel Corporation. All rights reserved.
 *
 * KDE Plasma focused-window PID relay for intel_lpmd.
 *
 * Watches the active/focused window in a KDE Plasma session and calls
 * the system-bus method
 *     org.freedesktop.intel_lpmd.LPM_SET_FOCUS_PID(i pid)
 * whenever it changes. intel_lpmd then promotes that PID (and its
 * descendant TGIDs) to the "user_interactive" CPU set and demotes
 * them back on focus loss.
 *
 * Runs as the user (not root). It connects to:
 *   * The system bus to invoke LPM_SET_FOCUS_PID.
 *   * The session bus to register a tiny KWin JavaScript
 *     (workspace.windowActivated) that calls back via DBus to this
 *     helper with the focused window's PID.
 *
 * Only the KDE backend is shipped here -- it is the only compositor
 * pathway that proved reliable across desktops. Experimental X11 and
 * GNOME backends are kept in intel_lpmd_focus_helper_poc.c (not
 * built by default) for future consideration.
 *
 * Requires KWin >= 5.20 (kwin_wayland or kwin_x11).
 */

#include <errno.h>
#include <stdio.h>
#include <stdarg.h>

#include <gio/gio.h>
#include <glib.h>

#define LPMD_BUS_NAME "org.freedesktop.intel_lpmd"
#define LPMD_OBJ_PATH "/org/freedesktop/intel_lpmd"
#define LPMD_IFACE "org.freedesktop.intel_lpmd"

static gboolean opt_verbose;

static GDBusConnection *g_sysbus;
static GDBusConnection *g_session;
static gchar *g_lpmd_owner;
static gchar *g_kwin_owner;
static guint g_install_retry;
static gboolean g_focus_synced;
static gint g_current_pid = -1;

/* ---------- helpers ---------- */

static void log_msg(const char *fmt, ...)
{
	va_list ap;

	if (!opt_verbose)
		return;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static gint lpmd_call(const char *method, gint value)
{
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) res = NULL;
	gint result;

	res = g_dbus_connection_call_sync(
		g_sysbus, g_lpmd_owner, LPMD_OBJ_PATH, LPMD_IFACE, method,
		g_variant_new("(i)", value), G_VARIANT_TYPE("(i)"),
		G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000, NULL, &err);
	if (!res) {
		log_msg("%s(%d) failed: %s", method, value, err->message);
		return -EIO;
	}
	g_variant_get(res, "(i)", &result);
	log_msg("%s(%d) -> %d", method, value, result);
	return result;
}

/* The script sends an initial PID (0 for no active window). Until then
 * the daemon should keep its fallback CPU policy. */
static void report_focus(gint pid)
{
	if (pid < 0 || (g_focus_synced && pid == g_current_pid))
		return;

	g_current_pid = pid;
	if (!g_lpmd_owner)
		return;

	if (!g_focus_synced) {
		gint result = lpmd_call("LPM_FOCUS_HELPER_READY", 1);

		/* If process placement is disabled, wait for a new daemon. */
		if (result == -1)
			g_clear_pointer(&g_lpmd_owner, g_free);
		if (result != 0)
			return;
	}

	/* A failed update must be retried even for the same PID. */
	g_focus_synced = lpmd_call("LPM_SET_FOCUS_PID", pid) == 0;
}

static void lpmd_appeared(GDBusConnection *bus, const gchar *name,
			  const gchar *owner, gpointer data)
{
	g_lpmd_owner = g_strdup(owner);
	report_focus(g_current_pid);
}

static void lpmd_vanished(GDBusConnection *bus, const gchar *name, gpointer data)
{
	g_clear_pointer(&g_lpmd_owner, g_free);
	g_focus_synced = FALSE;
}

#define KWIN_NAME "org.kde.KWin"
#define KDE_HELPER_NAME "org.freedesktop.intel_lpmd_focus_helper"
#define KDE_HELPER_OBJ "/Focus"
#define KDE_HELPER_IFACE "org.freedesktop.intel_lpmd_focus_helper.Focus"

static const char kde_kwin_script[] =
	"function notify(c) {\n"
	"    var pid = c && c.pid > 0 ? c.pid : 0;\n"
	"    callDBus('" KDE_HELPER_NAME "',\n"
	"             '" KDE_HELPER_OBJ "',\n"
	"             '" KDE_HELPER_IFACE "',\n"
	"             'SetPid', pid);\n"
	"}\n"
	"if (workspace.windowActivated) {\n"
	"    workspace.windowActivated.connect(notify);\n"
	"    notify(workspace.activeWindow);\n"
	"} else {\n"
	"    workspace.clientActivated.connect(notify);\n"
	"    notify(workspace.activeClient);\n"
	"}\n";

static void kde_method_call(GDBusConnection *c, const gchar *sender,
			    const gchar *obj, const gchar *iface,
			    const gchar *method, GVariant *params,
			    GDBusMethodInvocation *inv, gpointer ud)
{
	gint pid;

	/* GDBus has validated the sole SetPid(i) method. */
	g_variant_get(params, "(i)", &pid);
	if (g_strcmp0(sender, g_kwin_owner) == 0)
		report_focus(pid);
	g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *kwin_call(const char *method, GVariant *args,
			   const GVariantType *reply, GError **err)
{
	return g_dbus_connection_call_sync(
		g_session, g_kwin_owner, "/Scripting", "org.kde.kwin.Scripting",
		method, args, reply, G_DBUS_CALL_FLAGS_NO_AUTO_START, 3000,
		NULL, err);
}

/* KWin can acquire its name before it exports /Scripting. */
static gboolean kde_install_script(gpointer data)
{
	g_autoptr(GError) err = NULL;
	g_autoptr(GVariant) res = NULL;
	g_autofree char *path = g_build_filename(g_get_user_cache_dir(),
						"intel_lpmd_focus_kwin.js", NULL);
	gint id;

	if (g_mkdir_with_parents(g_get_user_cache_dir(), 0700) < 0 ||
	    !g_file_set_contents(path, kde_kwin_script, -1, &err)) {
		log_msg("KDE: cannot write %s", path);
		return G_SOURCE_CONTINUE;
	}

	res = kwin_call("loadScript", g_variant_new("(ss)", path, "intel_lpmd_focus"),
			G_VARIANT_TYPE("(i)"), &err);
	if (!res) {
		log_msg("KDE: loadScript failed: %s", err->message);
		return G_SOURCE_CONTINUE;
	}
	g_variant_get(res, "(i)", &id);
	g_clear_pointer(&res, g_variant_unref);
	if (id < 0) {
		/* A previous helper may have exited without unloading its script.
		 * Reload it to receive the initial active window again. */
		res = kwin_call("unloadScript", g_variant_new("(s)", "intel_lpmd_focus"),
				NULL, NULL);
		return G_SOURCE_CONTINUE;
	}

	res = kwin_call("start", NULL, NULL, &err);
	if (!res && !g_error_matches(err, G_DBUS_ERROR, G_DBUS_ERROR_UNKNOWN_METHOD)) {
		log_msg("KDE: start failed: %s", err->message);
		return G_SOURCE_CONTINUE;
	}
	g_install_retry = 0;
	return G_SOURCE_REMOVE;
}

static void kwin_appeared(GDBusConnection *bus, const gchar *name,
			  const gchar *owner, gpointer data)
{
	g_kwin_owner = g_strdup(owner);
	if (kde_install_script(NULL) == G_SOURCE_CONTINUE)
		g_install_retry = g_timeout_add_seconds(2, kde_install_script, NULL);
}

static void kwin_vanished(GDBusConnection *bus, const gchar *name, gpointer data)
{
	g_clear_handle_id(&g_install_retry, g_source_remove);
	g_clear_pointer(&g_kwin_owner, g_free);
	if (g_lpmd_owner && g_current_pid >= 0)
		lpmd_call("LPM_FOCUS_HELPER_READY", 0);
	g_focus_synced = FALSE;
	g_current_pid = -1;
}

static void kde_on_name_acquired(GDBusConnection *bus, const gchar *name, gpointer data)
{
	/* Own the callback name before KWin sends the initial window. */
	g_bus_watch_name_on_connection(bus, KWIN_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE,
				       kwin_appeared, kwin_vanished, NULL, NULL);
	g_bus_watch_name_on_connection(g_sysbus, LPMD_BUS_NAME, G_BUS_NAME_WATCHER_FLAGS_NONE,
				       lpmd_appeared, lpmd_vanished, NULL, NULL);
}

static void kde_on_name_lost(GDBusConnection *bus, const gchar *name, gpointer data)
{
	log_msg("KDE: helper name unavailable, exiting");
	g_main_loop_quit(data);
}

static GOptionEntry entries[] = { { "verbose", 'v', 0, G_OPTION_ARG_NONE,
				    &opt_verbose, "Log focus changes to stderr",
				    NULL },
				  { NULL } };

int main(int argc, char **argv)
{
	static const GDBusInterfaceVTable kde_vtable = { .method_call = kde_method_call };
	static const gchar introspect[] =
		"<node>"
		"  <interface name='" KDE_HELPER_IFACE "'>"
		"    <method name='SetPid'>"
		"      <arg type='i' name='pid' direction='in'/>"
		"    </method>"
		"  </interface>"
		"</node>";

	g_autoptr(GDBusNodeInfo) node = NULL;
	g_autoptr(GMainLoop) loop = g_main_loop_new(NULL, FALSE);
	g_autoptr(GOptionContext) opt = g_option_context_new(
		"- intel_lpmd KDE Plasma focused-window relay");
	g_autoptr(GError) err = NULL;

	g_option_context_add_main_entries(opt, entries, NULL);
	if (!g_option_context_parse(opt, &argc, &argv, &err))
		goto fail;

	g_sysbus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
	if (!g_sysbus)
		goto fail;
	g_session = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
	if (!g_session)
		goto fail;

	node = g_dbus_node_info_new_for_xml(introspect, &err);
	if (!node || !g_dbus_connection_register_object(g_session, KDE_HELPER_OBJ,
			node->interfaces[0], &kde_vtable, NULL, NULL, &err))
		goto fail;

	g_bus_own_name_on_connection(
		g_session, KDE_HELPER_NAME, G_BUS_NAME_OWNER_FLAGS_DO_NOT_QUEUE,
		kde_on_name_acquired, kde_on_name_lost, loop, NULL);
	g_main_loop_run(loop);
	return 0;

fail:
	g_printerr("intel_lpmd_focus_helper: %s\n", err->message);
	return 1;
}
