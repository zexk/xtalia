#ifndef XTALIA_BUS_H
#define XTALIA_BUS_H

#include <gio/gio.h>

#include "xtalia.h"

/* Blocking call with a 2 s timeout. Returns NULL on any error. */
GVariant *bus_call(GDBusConnection *bus, const char *dest, const char *path,
		   const char *iface, const char *method, GVariant *args, const char *rtype);
/* Properties.GetAll, unwrapped to the a{sv} dict. */
GVariant *bus_getall(GDBusConnection *bus, const char *dest, const char *path, const char *iface);
void bus_set(GDBusConnection *bus, const char *dest, const char *path, const char *iface,
	     const char *prop, GVariant *value, struct status *st);
/* Errors land in st. On success ok(path) runs, if given. */
void bus_call_async(GDBusConnection *bus, const char *dest, const char *path,
		    const char *iface, const char *method, GVariant *args, int timeout_ms,
		    struct status *st, void (*ok)(const char *path));

#endif
