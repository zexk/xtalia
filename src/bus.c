#include "bus.h"

#define PROPS "org.freedesktop.DBus.Properties"

GVariant *bus_call(GDBusConnection *bus, const char *dest, const char *path,
		   const char *iface, const char *method, GVariant *args, const char *rtype)
{
	GError *e = NULL;
	GVariant *r = g_dbus_connection_call_sync(bus, dest, path, iface, method, args,
						  rtype ? G_VARIANT_TYPE(rtype) : NULL,
						  G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &e);
	if (e)
		g_error_free(e);
	return r;
}

GVariant *bus_getall(GDBusConnection *bus, const char *dest, const char *path, const char *iface)
{
	GVariant *r = bus_call(bus, dest, path, PROPS, "GetAll", g_variant_new("(s)", iface), "(a{sv})");
	if (!r)
		return NULL;
	GVariant *d = g_variant_get_child_value(r, 0);
	g_variant_unref(r);
	return d;
}

struct pending {
	struct status *st;
	void (*ok)(const char *path);
	char path[128];
};

static void done_cb(GObject *src, GAsyncResult *res, gpointer u)
{
	struct pending *p = u;
	GError *e = NULL;
	GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
	if (r)
		g_variant_unref(r);
	if (e) {
		g_dbus_error_strip_remote_error(e);
		status_set(p->st, COL_ERROR, "%s", e->message);
		g_error_free(e);
	} else if (p->ok) {
		p->ok(p->path);
	}
	g_free(p);
}

void bus_call_async(GDBusConnection *bus, const char *dest, const char *path,
		    const char *iface, const char *method, GVariant *args, int timeout_ms,
		    struct status *st, void (*ok)(const char *path))
{
	struct pending *p = g_new0(struct pending, 1);
	p->st = st;
	p->ok = ok;
	g_strlcpy(p->path, path, sizeof p->path);
	g_dbus_connection_call(bus, dest, path, iface, method, args, NULL,
			       G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION, timeout_ms, NULL,
			       done_cb, p);
}

void bus_set(GDBusConnection *bus, const char *dest, const char *path, const char *iface,
	     const char *prop, GVariant *value, struct status *st)
{
	bus_call_async(bus, dest, path, PROPS, "Set", g_variant_new("(ssv)", iface, prop, value),
		       5000, st, NULL);
}
