#ifndef RANDR_API_H
#define RANDR_API_H

#define _GNU_SOURCE
#include <stdbool.h>
#include <dlfcn.h>
#include <string.h>
#include <X11/Xlib.h>

typedef XID RROutput;

// Binary-compatible with XRRMonitorInfo from <X11/extensions/Xrandr.h> (RandR 1.5)
typedef struct {
    Atom name;
    Bool primary;
    Bool automatic;
    int noutput;
    int x;
    int y;
    int width;
    int height;
    int mwidth;
    int mheight;
    RROutput *outputs;
} RandrMonitorInfo;

typedef struct {
    void *handle;
    Bool (*query_version)(Display *, int *, int *);
    RandrMonitorInfo *(*get_monitors)(Display *, Window, Bool, int *);
    void (*free_monitors)(RandrMonitorInfo *);
} RandrAPI;

static inline bool randr_api_load(RandrAPI *api) {
    if (!api) return false;
    if (api->handle) return api->get_monitors != NULL && api->free_monitors != NULL;
    memset(api, 0, sizeof(*api));

    api->handle = dlopen("libXrandr.so.2", RTLD_LAZY | RTLD_GLOBAL);
    if (!api->handle) return false;

    api->query_version = dlsym(api->handle, "XRRQueryVersion");
    api->get_monitors = dlsym(api->handle, "XRRGetMonitors");
    api->free_monitors = dlsym(api->handle, "XRRFreeMonitors");

    if (!api->get_monitors || !api->free_monitors) return false;
    return true;
}

#endif // RANDR_API_H
