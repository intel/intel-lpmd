// SPDX-License-Identifier: GPL-2.0-or-later
/* Copyright (C) 2026 Intel Corporation */

#include <gio/gio.h>
#include <glib.h>
#include <glib/gprintf.h>
#include <glib-object.h>
#include <systemd/sd-login.h>

#include "lpmd.h"

struct _PrefObject {
	GObject parent;
};

#define PREF_TYPE_OBJECT (pref_object_get_type())
G_DECLARE_FINAL_TYPE(PrefObject, pref_object, PREF, OBJECT, GObject)

#define MAX_DBUS_REPLY_STR_LEN	100
G_DEFINE_TYPE(PrefObject, pref_object, G_TYPE_OBJECT)

static gboolean
dbus_interface_terminate(PrefObject *obj, GError **error);

static gboolean
dbus_interface_l_pm__fo_rc_e__on(PrefObject *obj, GError **error);

static gboolean
dbus_interface_l_pm__fo_rc_e__of_f(PrefObject *obj, GError **error);

static gboolean
dbus_interface_l_pm__au_to(PrefObject *obj, GError **error);

static gboolean
dbus_interface_l_pm__ba_si_c(PrefObject *obj, GError **error);

static gboolean
(*intel_lpmd_dbus_exit_callback)(void);

/*
 * Tracking for the user-session focus helper (intel_lpmd_focus_helper).
 * When the helper calls LPM_FOCUS_HELPER_READY(1) we record its unique
 * bus name and start a NameOwner watch. If that name disappears
 * (helper crashed / exited / lost the session) we automatically flip
 * the focus-helper-present flag back to 0 so USER_INITIATED reverts
 * to mirroring USER_INTERACTIVE.
 */
static guint  g_focus_helper_watch_id;
static gchar *g_focus_helper_owner;
static guint64 g_last_privileged_dbus_call_us;

static gboolean
lpmd_dbus_requires_root(const gchar *method_name)
{
	static const gchar * const privileged_methods[] = {
		"Terminate",
		"LPM_FORCE_ON",
		"LPM_FORCE_OFF",
		"LPM_AUTO",
		"LPM_PROCESS_PRECONFIG",
		"LPM_UNBIND_ALL",
		NULL,
	};
	int i;

	if (!method_name)
		return FALSE;

	for (i = 0; privileged_methods[i]; i++) {
		if (g_strcmp0(method_name, privileged_methods[i]) == 0)
			return TRUE;
	}

	return FALSE;
}

static gboolean
lpmd_dbus_get_sender_uid(GDBusConnection *connection, const gchar *sender,
			 uid_t *uid_out)
{
	g_autoptr(GVariant) reply = NULL;
	guint32 uid;

	/* The connection peer is the bus. Ask it about the message sender. */
	if (!sender || !g_dbus_is_unique_name(sender))
		return FALSE;

	reply = g_dbus_connection_call_sync(
		connection, "org.freedesktop.DBus", "/org/freedesktop/DBus",
		"org.freedesktop.DBus", "GetConnectionUnixUser",
		g_variant_new("(s)", sender), G_VARIANT_TYPE("(u)"),
		G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
	if (!reply)
		return FALSE;

	g_variant_get(reply, "(u)", &uid);
	*uid_out = uid;
	return TRUE;
}

/* XDG autostart can run under the user manager, outside a session
 * scope. Check the bus UID's active sessions on each focus change. */
static gboolean has_active_desktop(uid_t uid)
{
	g_auto(GStrv) sessions = NULL;
	int n = sd_uid_get_sessions(uid, 1, &sessions);

	for (int i = 0; i < n; i++) {
		g_autofree char *type = NULL;

		if (sd_session_is_remote(sessions[i]) == 0 &&
		    sd_session_get_type(sessions[i], &type) >= 0 &&
		    (g_str_equal(type, "wayland") || g_str_equal(type, "x11")))
			return TRUE;
	}
	return FALSE;
}

static gboolean
lpmd_dbus_enforce_privilege_policy(GDBusConnection       *connection,
				      const gchar           *sender,
				      GDBusMethodInvocation *invocation,
				      const gchar           *method_name)
{
	guint64 now_us;
	uid_t unix_uid = (uid_t)-1;

	if (!lpmd_dbus_requires_root(method_name))
		return TRUE;

	now_us = g_get_monotonic_time();
	if (g_last_privileged_dbus_call_us &&
	    (now_us - g_last_privileged_dbus_call_us) < 2000000ULL) {
		g_dbus_method_invocation_return_dbus_error(invocation,
							  "org.freedesktop.DBus.Error.AccessDenied",
							  "rate limited: too many privileged requests");
		return FALSE;
	}
	g_last_privileged_dbus_call_us = now_us;

	if (!connection || !sender || !*sender) {
		g_dbus_method_invocation_return_dbus_error(invocation,
							  "org.freedesktop.DBus.Error.AccessDenied",
							  "access denied: invalid sender");
		return FALSE;
	}

	if (!lpmd_dbus_get_sender_uid(connection, sender, &unix_uid)) {
		g_dbus_method_invocation_return_dbus_error(invocation,
							  "org.freedesktop.DBus.Error.AccessDenied",
							  "access denied: credentials unavailable");
		return FALSE;
	}

	if (unix_uid != 0) {
		g_dbus_method_invocation_return_dbus_error(invocation,
							  "org.freedesktop.DBus.Error.AccessDenied",
							  "access denied: privileged operation requires root");
		return FALSE;
	}

	return TRUE;
}

/*
 * Per-process and slice requests. Their state belongs to the core thread
 * (see lpmd_core_call()), so the handlers below only unpack the call and
 * reply; the work itself runs there.
 */
enum pc_op {
	PC_LIST_UNBOUND,
	PC_LIST_UNBOUND_USER,
	PC_LIST_BOUND,
	PC_LIST_SLICES,
	PC_UNBIND_ALL,
	PC_ADD_PROCESS,
	PC_ADD_PROCESS_EX,
	PC_CLASSIFY,
	PC_DESCRIBE_PID,
	PC_SET_FOCUS_PID,
	PC_FOCUS_HELPER_PRESENT,
};

struct pc_request {
	enum pc_op op;
	int value;
	uid_t uid;
	char name[256];
	char cls[64];
	char out[2048];
};

static int pc_request_run(void *data)
{
	struct pc_request *r = data;

	switch (r->op) {
	case PC_LIST_UNBOUND:
		lpmd_process_cpuset_print_unbound(0);
		return 0;
	case PC_LIST_UNBOUND_USER:
		lpmd_process_cpuset_print_unbound(1);
		return 0;
	case PC_LIST_BOUND:
		/* Two independent ways a task can be bound, reported
		 * together: per-task affinity, then the tasks whose CPU set
		 * comes from slice policy alone. Either subsystem can be
		 * disabled, so both are called unconditionally. */
		lpmd_process_cpuset_print_bound();
		lpmd_slice_cpuset_print_bound();
		return 0;
	case PC_LIST_SLICES:
		lpmd_slice_cpuset_print();
		return 0;
	case PC_UNBIND_ALL:
		lpmd_process_cpuset_unbind_all();
		return 0;
	case PC_ADD_PROCESS:
		return lpmd_process_cpuset_add_process(r->name, r->cls);
	case PC_ADD_PROCESS_EX:
		return lpmd_process_cpuset_add_process_ex(r->name, r->cls,
							  r->value);
	case PC_CLASSIFY:
		return lpmd_process_cpuset_classify(r->name, r->out,
						    sizeof(r->out));
	case PC_DESCRIBE_PID:
		return lpmd_process_cpuset_describe_pid(r->value, r->out,
							sizeof(r->out));
	case PC_SET_FOCUS_PID:
		return lpmd_process_cpuset_set_focus_pid(r->value, r->uid);
	case PC_FOCUS_HELPER_PRESENT:
		return lpmd_process_cpuset_set_focus_helper_present(r->value);
	}
	return -EINVAL;
}

/* Run @r on the core thread. Returns its result, or -EIO if it could not
 * be run. */
static int pc_request(struct pc_request *r)
{
	int result;

	if (lpmd_core_call(pc_request_run, r, sizeof(*r), &result))
		return -EIO;
	return result;
}

static int pc_simple(enum pc_op op, int value, uid_t uid)
{
	struct pc_request r = { .op = op, .value = value, .uid = uid };

	return pc_request(&r);
}

/*
 * A non-root helper reports at most one focus change per
 * FOCUS_MIN_INTERVAL_MS. One that arrives sooner is held back, and only
 * the latest held-back PID is applied once the interval is up: switching
 * windows quickly costs one update per interval, not one per switch.
 * Registering and withdrawing the helper re-places every process of the
 * user tiers, so a non-root helper can change that at most once per
 * FOCUS_HELPER_MIN_INTERVAL_MS.
 */
#define FOCUS_MIN_INTERVAL_MS		100
#define FOCUS_HELPER_MIN_INTERVAL_MS	250

static gint64 g_focus_last_us;
static guint g_focus_timer;
static gint g_focus_pending_pid;
static uid_t g_focus_pending_uid;
static gint64 g_focus_helper_last_us;

static gboolean focus_flush(gpointer data)
{
	(void)data;
	g_focus_timer = 0;
	g_focus_last_us = g_get_monotonic_time();
	if (pc_simple(PC_SET_FOCUS_PID, g_focus_pending_pid,
		      g_focus_pending_uid) < 0)
		lpmd_log_debug("focus: held-back pid %d not applied\n",
			       g_focus_pending_pid);
	return G_SOURCE_REMOVE;
}

static int focus_set_pid_limited(gint pid, uid_t uid)
{
	gint64 now = g_get_monotonic_time();
	gint64 next = g_focus_last_us + FOCUS_MIN_INTERVAL_MS * 1000;

	if (g_focus_timer || now < next) {
		g_focus_pending_pid = pid;
		g_focus_pending_uid = uid;
		if (!g_focus_timer)
			g_focus_timer = g_timeout_add((guint)((next - now) / 1000) + 1,
						      focus_flush, NULL);
		return 0;
	}
	g_focus_last_us = now;
	return pc_simple(PC_SET_FOCUS_PID, pid, uid);
}

static void focus_helper_untrack(void)
{
	g_clear_handle_id(&g_focus_timer, g_source_remove);
	g_clear_handle_id(&g_focus_helper_watch_id, g_bus_unwatch_name);
	g_clear_pointer(&g_focus_helper_owner, g_free);
}

static void focus_helper_vanished(GDBusConnection *connection, const gchar *name,
				  gpointer user_data)
{
	lpmd_log_info("focus helper %s vanished; reverting\n", name);
	focus_helper_untrack();
	pc_simple(PC_FOCUS_HELPER_PRESENT, 0, 0);
}

static void focus_helper_track(GDBusConnection *connection, const gchar *sender)
{
	if (g_strcmp0(sender, g_focus_helper_owner) == 0)
		return;

	focus_helper_untrack();
	g_focus_helper_owner = g_strdup(sender);
	g_focus_helper_watch_id = g_bus_watch_name_on_connection(
		connection, sender, G_BUS_NAME_WATCHER_FLAGS_NONE,
		NULL, focus_helper_vanished, NULL, NULL);
}

static int focus_request(GDBusConnection *connection, const gchar *sender,
			 gboolean ready, gint value)
{
	uid_t uid;
	int result;

	if (!lpmd_dbus_get_sender_uid(connection, sender, &uid))
		return -EACCES;

	if (uid != 0) {
		struct lpmd_config_t *config = get_lpmd_config();
		gboolean registering = ready && value == 1;
		gboolean withdrawing = ready && value == 0;

		/* A non-root focus helper is the administrator's choice:
		 * see AllowUserFocusHelper in intel_lpmd_config.xml(5). */
		if (!config || !config->allow_user_focus_helper)
			return -EACCES;

		/* Only the tracked connection may send PIDs or withdraw.
		 * Allow withdrawal even if the session is logging out. */
		if (!registering && g_strcmp0(sender, g_focus_helper_owner) != 0)
			return -EACCES;
		if (!withdrawing && !has_active_desktop(uid))
			return -EACCES;
	}

	if (!ready)
		return uid ? focus_set_pid_limited(value, uid) :
			     pc_simple(PC_SET_FOCUS_PID, value, uid);

	if (value != 0 && value != 1)
		return -EINVAL;
	if (uid) {
		gint64 now = g_get_monotonic_time();

		if (now < g_focus_helper_last_us +
				  FOCUS_HELPER_MIN_INTERVAL_MS * 1000)
			return -EBUSY;
		g_focus_helper_last_us = now;
	}
	result = pc_simple(PC_FOCUS_HELPER_PRESENT, value, 0);
	if (result == 0) {
		if (value)
			focus_helper_track(connection, sender);
		else
			focus_helper_untrack();
	}
	return result;
}

// Dbus object initialization
static void pref_object_init(PrefObject *obj)
{
	g_assert(obj);
}

// Dbus object class initialization
static void pref_object_class_init(PrefObjectClass *_class)
{
	g_assert(_class);
}

static gboolean dbus_interface_terminate(PrefObject *obj, GError **error)
{
	lpmd_log_debug("intel_lpmd_dbus_interface_terminate\n");
	lpmd_terminate();
	if (intel_lpmd_dbus_exit_callback)
		intel_lpmd_dbus_exit_callback();

	return TRUE;
}

static gboolean dbus_interface_l_pm__fo_rc_e__on(PrefObject *obj, GError **error)
{
	lpmd_log_debug("intel_lpmd_dbus_interface_lpm_enter\n");
	lpmd_force_on();

	return TRUE;
}

static gboolean dbus_interface_l_pm__fo_rc_e__of_f(PrefObject *obj, GError **error)
{
	lpmd_log_debug("intel_lpmd_dbus_interface_lpm_exit\n");
	lpmd_force_off();

	return TRUE;
}

static gboolean dbus_interface_l_pm__au_to(PrefObject *obj, GError **error)
{
	lpmd_set_auto();
	return TRUE;
}

static gboolean dbus_interface_l_pm__ba_si_c(PrefObject *obj, GError **error)
{
	lpmd_set_process_preconfig ();
	return TRUE;
}

#pragma GCC diagnostic push

static GDBusInterfaceVTable interface_vtable;

static GDBusNodeInfo *
lpmd_dbus_load_introspection(const gchar *filename, GError **error)
{
	g_autoptr(GBytes) data = NULL;
	g_autofree gchar *path = NULL;

	path = g_build_filename("/org/freedesktop/intel_lpmd", filename, NULL);
	data = g_resources_lookup_data(path, G_RESOURCE_LOOKUP_FLAGS_NONE, error);
	if (!data)
		return NULL;

	return g_dbus_node_info_new_for_xml((gchar *)g_bytes_get_data(data, NULL), error);
}

static void
lpmd_dbus_handle_method_call(GDBusConnection       *connection,
			     const gchar           *sender,
			     const gchar           *object_path,
			     const gchar           *interface_name,
			     const gchar           *method_name,
			     GVariant              *parameters,
			     GDBusMethodInvocation *invocation,
			     gpointer               user_data)
{
	PrefObject *obj = PREF_OBJECT(user_data);
	g_autoptr(GError) error = NULL;

	lpmd_log_debug("Dbus method called %s %s.\n", interface_name, method_name);

	if (!lpmd_dbus_enforce_privilege_policy(connection, sender, invocation, method_name))
		return;

	if (g_strcmp0(method_name, "Terminate") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		dbus_interface_terminate(obj, &error);
		return;
	}

	if (g_strcmp0(method_name, "LPM_FORCE_ON") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		dbus_interface_l_pm__fo_rc_e__on(obj, &error);
		return;
	}

	if (g_strcmp0(method_name, "LPM_FORCE_OFF") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		dbus_interface_l_pm__fo_rc_e__of_f(obj, &error);
		return;
	}
	if (g_strcmp0(method_name, "LPM_AUTO") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		dbus_interface_l_pm__au_to(obj, &error);
		return;
	}

	if (g_strcmp0(method_name, "LPM_PROCESS_PRECONFIG") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		dbus_interface_l_pm__ba_si_c(obj, &error);
		return;
	}

	if (g_strcmp0(method_name, "GetState") == 0) {
		static const char * const state_names[] = {
			[LPMD_OFF] = "OFF",
			[LPMD_ON] = "ON",
			[LPMD_AUTO] = "AUTO",
			[LPMD_PROCESS_PRECONFIG] = "PROCESS-PRECONFIG",
			[LPMD_FREEZE] = "FREEZE",
			[LPMD_RESTORE] = "RESTORE",
			[LPMD_TERMINATE] = "TERMINATE",
		};
		int state = get_lpmd_state();
		const char *name = (state >= 0 && state <= LPMD_TERMINATE) ? state_names[state] : "UNKNOWN";

		g_dbus_method_invocation_return_value(invocation,
						      g_variant_new("(s)", name));
		return;
	}

	if (g_strcmp0(method_name, "LPM_LIST_UNBOUND_PROCS") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		pc_simple(PC_LIST_UNBOUND, 0, 0);
		return;
	}

	if (g_strcmp0(method_name, "LPM_LIST_UNBOUND_USER_PROCS") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		pc_simple(PC_LIST_UNBOUND_USER, 0, 0);
		return;
	}

	if (g_strcmp0(method_name, "LPM_LIST_BOUND_PROCS") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		pc_simple(PC_LIST_BOUND, 0, 0);
		return;
	}

	if (g_strcmp0(method_name, "LPM_LIST_SLICES") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		pc_simple(PC_LIST_SLICES, 0, 0);
		return;
	}

	if (g_strcmp0(method_name, "LPM_UNBIND_ALL") == 0) {
		g_dbus_method_invocation_return_value(invocation, NULL);
		pc_simple(PC_UNBIND_ALL, 0, 0);
		return;
	}

	if (g_strcmp0(method_name, "LPM_ADD_NEW_PROCESS") == 0) {
		struct pc_request r = { .op = PC_ADD_PROCESS };
		const gchar *pname = NULL;
		const gchar *pclass = NULL;
		gint result;

		g_variant_get(parameters, "(&s&s)", &pname, &pclass);
		g_strlcpy(r.name, pname, sizeof(r.name));
		g_strlcpy(r.cls, pclass, sizeof(r.cls));
		result = pc_request(&r);
		g_dbus_method_invocation_return_value(invocation,
						      g_variant_new("(i)", result));
		return;
	}

	if (g_strcmp0(method_name, "LPM_ADD_NEW_PROCESS_EX") == 0) {
		const gchar *pname = NULL;
		const gchar *pclass = NULL;
		gint allow_session = 0;
		gint result;

		struct pc_request r = { .op = PC_ADD_PROCESS_EX };

		g_variant_get(parameters, "(&s&si)", &pname, &pclass,
			      &allow_session);
		g_strlcpy(r.name, pname, sizeof(r.name));
		g_strlcpy(r.cls, pclass, sizeof(r.cls));
		r.value = allow_session ? 1 : 0;
		result = pc_request(&r);
		g_dbus_method_invocation_return_value(invocation,
					      g_variant_new("(i)", result));
		return;
	}

	if (g_strcmp0(method_name, "LPM_GET_PROC_CLASSIFICATION") == 0) {
		struct pc_request r = { .op = PC_CLASSIFY };
		const gchar *pname = NULL;
		gint rc;

		g_variant_get(parameters, "(&s)", &pname);
		g_strlcpy(r.name, pname, sizeof(r.name));
		rc = pc_request(&r);
		if (rc == -EIO)
			r.out[0] = '\0';
		r.out[sizeof(r.out) - 1] = '\0';
		g_dbus_method_invocation_return_value(
			invocation, g_variant_new("(si)", r.out, rc));
		return;
	}

	if (g_strcmp0(method_name, "LPM_GET_PID_CLASSIFICATION") == 0) {
		struct pc_request r = { .op = PC_DESCRIBE_PID };
		gint rc;

		g_variant_get(parameters, "(i)", &r.value);
		rc = pc_request(&r);
		if (rc == -EIO)
			snprintf(r.out, sizeof(r.out), "pid:%d: daemon busy",
				 r.value);
		r.out[sizeof(r.out) - 1] = '\0';
		g_dbus_method_invocation_return_value(
			invocation, g_variant_new("(si)", r.out, rc));
		return;
	}

	if (g_str_equal(method_name, "LPM_SET_FOCUS_PID") ||
	    g_str_equal(method_name, "LPM_FOCUS_HELPER_READY")) {
		gboolean ready = g_str_equal(method_name, "LPM_FOCUS_HELPER_READY");
		gint value, result;

		g_variant_get(parameters, "(i)", &value);
		result = focus_request(connection, sender, ready, value);
		if (result == -EACCES) {
			g_dbus_method_invocation_return_error(invocation, G_DBUS_ERROR,
				G_DBUS_ERROR_ACCESS_DENIED, "Focus request denied");
			return;
		}
		g_dbus_method_invocation_return_value(invocation,
						      g_variant_new("(i)", result));
		return;
	}

	g_set_error(&error,
		    G_DBUS_ERROR,
		    G_DBUS_ERROR_UNKNOWN_METHOD,
		    "no such method %s",
		    method_name);
	g_dbus_method_invocation_return_gerror(invocation, error);
}

static GVariant *
lpmd_dbus_handle_get_property(GDBusConnection  *connection,
			      const gchar      *sender,
			      const gchar      *object_path,
			      const gchar      *interface_name,
			      const gchar      *property_name,
			      GError          **error,
			      gpointer          user_data)
{
	return NULL;
}

static gboolean
lpmd_dbus_handle_set_property(GDBusConnection  *connection,
			      const gchar      *sender,
			      const gchar      *object_path,
			      const gchar      *interface_name,
			      const gchar      *property_name,
			      GVariant         *value,
			      GError          **error,
			      gpointer          user_data)
{
	return TRUE;
}

static void
lpmd_dbus_on_bus_acquired(GDBusConnection *connection,
			  const gchar     *name,
			  gpointer         user_data)
{
	GDBusNodeInfo *introspection_data = NULL;
	GDBusProxy *proxy_id = NULL;
	guint registration_id;
	GError *error = NULL;

	if (!user_data) {
		lpmd_log_error("user_data is NULL\n");
		return;
	}

	introspection_data = lpmd_dbus_load_introspection("src/intel_lpmd_dbus_interface.xml",
							  &error);
	if (!introspection_data || error) {
		lpmd_log_error("Couldn't create introspection data: %s:\n",
			       error->message);
		return;
	}

	registration_id = g_dbus_connection_register_object(connection,
							    "/org/freedesktop/intel_lpmd",
							    introspection_data->interfaces[0],
							    &interface_vtable,
							    user_data,
							    NULL,
							    &error);
	/* The registration holds its own reference to the interface. */
	g_dbus_node_info_unref(introspection_data);

	proxy_id = g_dbus_proxy_new_sync(connection,
					 G_DBUS_PROXY_FLAGS_DO_NOT_LOAD_PROPERTIES,
					 NULL,
					 "org.freedesktop.DBus",
					 "/org/freedesktop/DBus",
					 "org.freedesktop.DBus",
					 NULL,
					 &error);
	g_assert(registration_id > 0);
	g_assert(proxy_id);
}

static void
lpmd_dbus_on_name_acquired(GDBusConnection *connection,
			   const gchar     *name,
			   gpointer         user_data)
{
}

static void
lpmd_dbus_on_name_lost(GDBusConnection *connection,
		       const gchar     *name,
		       gpointer         user_data)
{
	g_warning("Lost the name %s\n", name);
	exit(1);
}

// Set up Dbus server with GDBus
int intel_dbus_server_init(gboolean (*exit_handler)(void))
{
	PrefObject *value_obj;

	intel_lpmd_dbus_exit_callback = exit_handler;

	value_obj = PREF_OBJECT(g_object_new(PREF_TYPE_OBJECT, NULL));
	if (!value_obj) {
		lpmd_log_error("Failed to create one Value instance:\n");
		return LPMD_FATAL_ERROR;
	}

	interface_vtable.method_call = lpmd_dbus_handle_method_call;
	interface_vtable.get_property = lpmd_dbus_handle_get_property;
	interface_vtable.set_property = lpmd_dbus_handle_set_property;

	watcher_id = g_bus_own_name(G_BUS_TYPE_SYSTEM,
				    "org.freedesktop.intel_lpmd",
				    G_BUS_NAME_OWNER_FLAGS_REPLACE,
				    lpmd_dbus_on_bus_acquired,
				    lpmd_dbus_on_name_acquired,
				    lpmd_dbus_on_name_lost,
				    g_object_ref(value_obj),
				    NULL);

	return LPMD_SUCCESS;
}

#pragma GCC diagnostic pop
