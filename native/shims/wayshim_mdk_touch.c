#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>

/*
 * Touch capability shim for mutter-devkit (GNOME 49+/51 nested mode).
 *
 * mutter-devkit unbinds EI_DEVICE_CAP_TOUCH unless "Emulate touch" is toggled
 * on in its GUI menu, which prevents wl_touch from being forwarded to GNOME
 * Shell and drops touch events on Android/Wayshim touchscreens.
 */

enum {
    WAYSHIM_EI_CAP_TOUCH = (1 << 3),
    WAYSHIM_MAX_EI_CAPS = 16
};

static void *resolve_next(void **slot, const char *name)
{
    void *fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = dlsym(RTLD_NEXT, name);
        __atomic_store_n(slot, fn, __ATOMIC_RELEASE);
    }
    return fn;
}

void ei_seat_bind_capabilities(void *seat, ...)
{
    typedef void (*fn_t)(void *, ...);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "ei_seat_bind_capabilities");
    if (!real_fn)
        return;

    int caps[WAYSHIM_MAX_EI_CAPS];
    size_t n = 0;
    bool has_touch = false;

    va_list ap;
    va_start(ap, seat);
    int cap;
    while ((cap = va_arg(ap, int)) != 0) {
        if (cap == (int)WAYSHIM_EI_CAP_TOUCH)
            has_touch = true;
        if (n < WAYSHIM_MAX_EI_CAPS - 1)
            caps[n++] = cap;
    }
    va_end(ap);

    for (size_t i = 0; i < n; ++i) {
        real_fn(seat, caps[i], NULL);
    }
    if (!has_touch) {
        real_fn(seat, (int)WAYSHIM_EI_CAP_TOUCH, NULL);
    }
}

void ei_seat_unbind_capabilities(void *seat, ...)
{
    typedef void (*fn_t)(void *, ...);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "ei_seat_unbind_capabilities");
    if (!real_fn)
        return;

    va_list ap;
    va_start(ap, seat);
    int cap;
    while ((cap = va_arg(ap, int)) != 0) {
        if (cap != (int)WAYSHIM_EI_CAP_TOUCH) {
            real_fn(seat, cap, NULL);
        }
    }
    va_end(ap);
}
