#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-client.h>

#ifdef WAYSHIM_HAVE_X11_CLIPBOARD
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#endif

#include "ext-data-control-v1-client-protocol.h"
#include "wlr-data-control-unstable-v1-client-protocol.h"

#define CLIP_MAX_BYTES (4U * 1024U * 1024U)
#define CLIP_HDR_BYTES 4U

static volatile sig_atomic_t g_stop = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

struct offer_data {
    struct ext_data_control_offer_v1 *ext_offer;
    struct zwlr_data_control_offer_v1 *wlr_offer;
    char *best_mime;
    int best_rank;
};

struct source_data {
    struct ext_data_control_source_v1 *ext_source;
    struct zwlr_data_control_source_v1 *wlr_source;
    char *payload;
    size_t len;
};

struct app_state {
    struct wl_display *dpy;
    struct wl_registry *reg;
    struct wl_seat *seat;
    struct ext_data_control_manager_v1 *ext_mgr;
    struct ext_data_control_device_v1 *ext_dev;
    struct zwlr_data_control_manager_v1 *wlr_mgr;
    struct zwlr_data_control_device_v1 *wlr_dev;
    bool use_wlr;

    int sock_fd;
    uint8_t rx_hdr[CLIP_HDR_BYTES];
    size_t rx_hdr_got;
    uint32_t rx_len;
    char *rx_buf;
    size_t rx_got;

    /* Async non-blocking pipe read from Wayland offer (never blocks event loop). */
    int pipe_fd;
    char *pipe_buf;
    size_t pipe_len;
    size_t pipe_cap;

    char *last_from_android;
    size_t last_from_android_len;
    char *last_from_niri;
    size_t last_from_niri_len;

#ifdef WAYSHIM_HAVE_X11_CLIPBOARD
    Display *xdpy;
    Window xwin;
    int xfixes_ev_base;
    Atom atom_clipboard;
    Atom atom_targets;
    Atom atom_utf8;
    Atom atom_text_plain_utf8;
    Atom atom_text_plain;
    Atom atom_incr;
    Atom atom_prop;
    Atom x11_pending_target;
#endif
};

static int mime_rank(const char *mime) {
    if (!mime) return 0;
    if (strcmp(mime, "text/plain;charset=utf-8") == 0) return 6;
    if (strcmp(mime, "text/plain; charset=utf-8") == 0) return 5;
    if (strcmp(mime, "UTF8_STRING") == 0) return 4;
    if (strcmp(mime, "text/plain") == 0) return 3;
    if (strcmp(mime, "TEXT") == 0) return 2;
    if (strcmp(mime, "STRING") == 0) return 1;
    return 0;
}

static bool write_all(int fd, const void *buf, size_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, p + off, len - off);
        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        return false;
    }
    return true;
}

static bool send_frame_to_android(struct app_state *st, const char *utf8, size_t len) {
    if (st->sock_fd < 0 || !utf8 || len == 0 || len > CLIP_MAX_BYTES) return false;
    uint8_t hdr[CLIP_HDR_BYTES];
    uint32_t ulen = (uint32_t)len;
    hdr[0] = (uint8_t)(ulen & 0xFFU);
    hdr[1] = (uint8_t)((ulen >> 8U) & 0xFFU);
    hdr[2] = (uint8_t)((ulen >> 16U) & 0xFFU);
    hdr[3] = (uint8_t)((ulen >> 24U) & 0xFFU);
    if (!write_all(st->sock_fd, hdr, CLIP_HDR_BYTES)) return false;
    if (!write_all(st->sock_fd, utf8, len)) return false;
    return true;
}

static void close_pipe_read(struct app_state *st) {
    if (st->pipe_fd >= 0) {
        close(st->pipe_fd);
        st->pipe_fd = -1;
    }
    free(st->pipe_buf);
    st->pipe_buf = NULL;
    st->pipe_len = 0;
    st->pipe_cap = 0;
}

static void handle_src_send(struct source_data *sd, const char *mime_type, int32_t fd) {
    if (sd && sd->payload && mime_rank(mime_type) > 0) {
        (void)write_all(fd, sd->payload, sd->len);
    }
    close(fd);
}

static void ext_src_send(void *data,
                         struct ext_data_control_source_v1 *source,
                         const char *mime_type,
                         int32_t fd) {
    (void)source;
    handle_src_send((struct source_data *)data, mime_type, fd);
}

static void ext_src_cancelled(void *data, struct ext_data_control_source_v1 *source) {
    struct source_data *sd = (struct source_data *)data;
    ext_data_control_source_v1_destroy(source);
    if (sd) {
        free(sd->payload);
        free(sd);
    }
}

static const struct ext_data_control_source_v1_listener k_ext_src_listener = {
    .send = ext_src_send,
    .cancelled = ext_src_cancelled,
};

static void wlr_src_send(void *data,
                         struct zwlr_data_control_source_v1 *source,
                         const char *mime_type,
                         int32_t fd) {
    (void)source;
    handle_src_send((struct source_data *)data, mime_type, fd);
}

static void wlr_src_cancelled(void *data, struct zwlr_data_control_source_v1 *source) {
    struct source_data *sd = (struct source_data *)data;
    zwlr_data_control_source_v1_destroy(source);
    if (sd) {
        free(sd->payload);
        free(sd);
    }
}

static const struct zwlr_data_control_source_v1_listener k_wlr_src_listener = {
    .send = wlr_src_send,
    .cancelled = wlr_src_cancelled,
};

static bool send_frame_to_android(struct app_state *st, const char *data, size_t len);

static void publish_desktop_clipboard(struct app_state *st, char *text, size_t len) {
    if (!text || len == 0) {
        free(text);
        return;
    }
    if (st->last_from_android &&
        len == st->last_from_android_len &&
        memcmp(text, st->last_from_android, len) == 0) {
        free(text);
        return;
    }
    if (st->last_from_niri &&
        len == st->last_from_niri_len &&
        memcmp(text, st->last_from_niri, len) == 0) {
        free(text);
        return;
    }

    free(st->last_from_niri);
    st->last_from_niri = text;
    st->last_from_niri_len = len;
    free(st->last_from_android);
    st->last_from_android = NULL;
    st->last_from_android_len = 0;

    if (send_frame_to_android(st, text, len)) {
        fprintf(stderr, "wayshim-clipboard-bridge: niri->android (%zu bytes)\n", len);
        fflush(stderr);
    }
}

#ifdef WAYSHIM_HAVE_X11_CLIPBOARD
static void set_x11_selection(struct app_state *st) {
    if (!st->xdpy || st->xwin == None) return;
    XSetSelectionOwner(st->xdpy, st->atom_clipboard, st->xwin, CurrentTime);
    XFlush(st->xdpy);
}
#endif

static void set_niri_selection(struct app_state *st, const char *utf8, size_t len) {
#ifdef WAYSHIM_HAVE_X11_CLIPBOARD
    if (st->xdpy) {
        (void)utf8;
        (void)len;
        set_x11_selection(st);
        return;
    }
#endif
    if ((!st->ext_dev && !st->wlr_dev) || !utf8 || len == 0) return;

    struct source_data *sd = calloc(1, sizeof(*sd));
    if (!sd) return;
    sd->payload = malloc(len);
    if (!sd->payload) {
        free(sd);
        return;
    }
    memcpy(sd->payload, utf8, len);
    sd->len = len;

    if (!st->use_wlr) {
        sd->ext_source = ext_data_control_manager_v1_create_data_source(st->ext_mgr);
        if (!sd->ext_source) {
            free(sd->payload);
            free(sd);
            return;
        }
        ext_data_control_source_v1_add_listener(sd->ext_source, &k_ext_src_listener, sd);
        ext_data_control_source_v1_offer(sd->ext_source, "text/plain;charset=utf-8");
        ext_data_control_source_v1_offer(sd->ext_source, "text/plain");
        ext_data_control_source_v1_offer(sd->ext_source, "UTF8_STRING");
        ext_data_control_device_v1_set_selection(st->ext_dev, sd->ext_source);
    } else {
        sd->wlr_source = zwlr_data_control_manager_v1_create_data_source(st->wlr_mgr);
        if (!sd->wlr_source) {
            free(sd->payload);
            free(sd);
            return;
        }
        zwlr_data_control_source_v1_add_listener(sd->wlr_source, &k_wlr_src_listener, sd);
        zwlr_data_control_source_v1_offer(sd->wlr_source, "text/plain;charset=utf-8");
        zwlr_data_control_source_v1_offer(sd->wlr_source, "text/plain");
        zwlr_data_control_source_v1_offer(sd->wlr_source, "UTF8_STRING");
        zwlr_data_control_device_v1_set_selection(st->wlr_dev, sd->wlr_source);
    }
    wl_display_flush(st->dpy);
}

static void handle_offer_mime(struct offer_data *od, const char *mime_type) {
    if (!od) return;
    int r = mime_rank(mime_type);
    if (r > od->best_rank) {
        char *dup = strdup(mime_type);
        if (dup) {
            free(od->best_mime);
            od->best_mime = dup;
            od->best_rank = r;
        }
    }
}

static void ext_offer_mime(void *data,
                           struct ext_data_control_offer_v1 *offer,
                           const char *mime_type) {
    (void)offer;
    handle_offer_mime((struct offer_data *)data, mime_type);
}

static const struct ext_data_control_offer_v1_listener k_ext_offer_listener = {
    .offer = ext_offer_mime,
};

static void wlr_offer_mime(void *data,
                           struct zwlr_data_control_offer_v1 *offer,
                           const char *mime_type) {
    (void)offer;
    handle_offer_mime((struct offer_data *)data, mime_type);
}

static const struct zwlr_data_control_offer_v1_listener k_wlr_offer_listener = {
    .offer = wlr_offer_mime,
};

static void free_offer_data(struct offer_data *od) {
    if (!od) return;
    if (od->ext_offer) ext_data_control_offer_v1_destroy(od->ext_offer);
    if (od->wlr_offer) zwlr_data_control_offer_v1_destroy(od->wlr_offer);
    free(od->best_mime);
    free(od);
}

static void begin_offer_receive(struct app_state *st, struct offer_data *od) {
    if (!od || !od->best_mime) {
        free_offer_data(od);
        return;
    }

    int pfd[2] = {-1, -1};
    if (pipe2(pfd, O_NONBLOCK | O_CLOEXEC) != 0) {
        free_offer_data(od);
        return;
    }
    if (od->ext_offer) {
        ext_data_control_offer_v1_receive(od->ext_offer, od->best_mime, pfd[1]);
    } else if (od->wlr_offer) {
        zwlr_data_control_offer_v1_receive(od->wlr_offer, od->best_mime, pfd[1]);
    }
    wl_display_flush(st->dpy);
    close(pfd[1]);
    free_offer_data(od);

    close_pipe_read(st);
    st->pipe_fd = pfd[0];
    st->pipe_cap = 4096;
    st->pipe_buf = malloc(st->pipe_cap);
    if (!st->pipe_buf) {
        close_pipe_read(st);
    }
}

static void ext_dev_data_offer(void *data,
                               struct ext_data_control_device_v1 *dev,
                               struct ext_data_control_offer_v1 *offer) {
    (void)data;
    (void)dev;
    struct offer_data *od = calloc(1, sizeof(*od));
    if (!od) {
        ext_data_control_offer_v1_destroy(offer);
        return;
    }
    od->ext_offer = offer;
    ext_data_control_offer_v1_add_listener(offer, &k_ext_offer_listener, od);
}

static void ext_dev_selection(void *data,
                              struct ext_data_control_device_v1 *dev,
                              struct ext_data_control_offer_v1 *offer) {
    (void)dev;
    if (!offer) return;
    struct offer_data *od =
        (struct offer_data *)ext_data_control_offer_v1_get_user_data(offer);
    begin_offer_receive((struct app_state *)data, od);
}

static void wlr_dev_data_offer(void *data,
                               struct zwlr_data_control_device_v1 *dev,
                               struct zwlr_data_control_offer_v1 *offer) {
    (void)data;
    (void)dev;
    struct offer_data *od = calloc(1, sizeof(*od));
    if (!od) {
        zwlr_data_control_offer_v1_destroy(offer);
        return;
    }
    od->wlr_offer = offer;
    zwlr_data_control_offer_v1_add_listener(offer, &k_wlr_offer_listener, od);
}

static void wlr_dev_selection(void *data,
                              struct zwlr_data_control_device_v1 *dev,
                              struct zwlr_data_control_offer_v1 *offer) {
    (void)dev;
    if (!offer) return;
    struct offer_data *od =
        (struct offer_data *)zwlr_data_control_offer_v1_get_user_data(offer);
    begin_offer_receive((struct app_state *)data, od);
}

static void handle_pipe_readable(struct app_state *st) {
    if (st->pipe_fd < 0) return;
    bool eof = false;
    for (;;) {
        if (st->pipe_len == st->pipe_cap) {
            if (st->pipe_cap >= CLIP_MAX_BYTES) {
                eof = true;
                break;
            }
            size_t ncap = st->pipe_cap * 2U;
            if (ncap > CLIP_MAX_BYTES) ncap = CLIP_MAX_BYTES;
            char *nb = realloc(st->pipe_buf, ncap);
            if (!nb) {
                eof = true;
                break;
            }
            st->pipe_buf = nb;
            st->pipe_cap = ncap;
        }
        ssize_t n = read(st->pipe_fd, st->pipe_buf + st->pipe_len, st->pipe_cap - st->pipe_len);
        if (n > 0) {
            st->pipe_len += (size_t)n;
            continue;
        }
        if (n == 0) {
            eof = true;
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        eof = true;
        break;
    }

    if (!eof) return;

    char *text = st->pipe_buf;
    size_t len = st->pipe_len;
    st->pipe_buf = NULL;
    close_pipe_read(st);
    publish_desktop_clipboard(st, text, len);
}

static void ext_dev_finished(void *data, struct ext_data_control_device_v1 *dev) {
    (void)data;
    (void)dev;
    g_stop = 1;
}

static void ext_dev_primary_selection(void *data,
                                      struct ext_data_control_device_v1 *dev,
                                      struct ext_data_control_offer_v1 *offer) {
    (void)data;
    (void)dev;
    if (offer) {
        struct offer_data *od =
            (struct offer_data *)ext_data_control_offer_v1_get_user_data(offer);
        free_offer_data(od);
    }
}

static const struct ext_data_control_device_v1_listener k_ext_dev_listener = {
    .data_offer = ext_dev_data_offer,
    .selection = ext_dev_selection,
    .finished = ext_dev_finished,
    .primary_selection = ext_dev_primary_selection,
};

static void wlr_dev_finished(void *data, struct zwlr_data_control_device_v1 *dev) {
    (void)data;
    (void)dev;
    g_stop = 1;
}

static void wlr_dev_primary_selection(void *data,
                                      struct zwlr_data_control_device_v1 *dev,
                                      struct zwlr_data_control_offer_v1 *offer) {
    (void)data;
    (void)dev;
    if (offer) {
        struct offer_data *od =
            (struct offer_data *)zwlr_data_control_offer_v1_get_user_data(offer);
        free_offer_data(od);
    }
}

static const struct zwlr_data_control_device_v1_listener k_wlr_dev_listener = {
    .data_offer = wlr_dev_data_offer,
    .selection = wlr_dev_selection,
    .finished = wlr_dev_finished,
    .primary_selection = wlr_dev_primary_selection,
};

static void reg_global(void *data,
                       struct wl_registry *reg,
                       uint32_t name,
                       const char *iface,
                       uint32_t version) {
    struct app_state *st = (struct app_state *)data;
    if (strcmp(iface, wl_seat_interface.name) == 0 && !st->seat) {
        uint32_t v = version < 7U ? version : 7U;
        st->seat = wl_registry_bind(reg, name, &wl_seat_interface, v);
    } else if (strcmp(iface, ext_data_control_manager_v1_interface.name) == 0 && !st->ext_mgr) {
        uint32_t v = version < 1U ? version : 1U;
        st->ext_mgr = wl_registry_bind(reg, name, &ext_data_control_manager_v1_interface, v);
    } else if (strcmp(iface, zwlr_data_control_manager_v1_interface.name) == 0 && !st->wlr_mgr) {
        uint32_t v = version < 2U ? version : 2U;
        st->wlr_mgr = wl_registry_bind(reg, name, &zwlr_data_control_manager_v1_interface, v);
    }
}

static void reg_remove(void *data, struct wl_registry *reg, uint32_t name) {
    (void)data;
    (void)reg;
    (void)name;
}

static const struct wl_registry_listener k_reg_listener = {
    .global = reg_global,
    .global_remove = reg_remove,
};

static int connect_unix_socket(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", path);
    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool handle_sock_readable(struct app_state *st) {
    for (;;) {
        if (st->rx_hdr_got < CLIP_HDR_BYTES) {
            ssize_t n = recv(st->sock_fd,
                             st->rx_hdr + st->rx_hdr_got,
                             CLIP_HDR_BYTES - st->rx_hdr_got,
                             MSG_DONTWAIT);
            if (n > 0) {
                st->rx_hdr_got += (size_t)n;
                if (st->rx_hdr_got < CLIP_HDR_BYTES) continue;
                uint32_t len = (uint32_t)st->rx_hdr[0] |
                               ((uint32_t)st->rx_hdr[1] << 8U) |
                               ((uint32_t)st->rx_hdr[2] << 16U) |
                               ((uint32_t)st->rx_hdr[3] << 24U);
                if (len == 0U) {
                    st->rx_hdr_got = 0;
                    continue;
                }
                if (len > CLIP_MAX_BYTES) return false;
                st->rx_len = len;
                st->rx_got = 0;
                st->rx_buf = malloc((size_t)len + 1U);
                if (!st->rx_buf) return false;
            } else if (n == 0) {
                return false;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
                return false;
            }
        }

        if (st->rx_buf && st->rx_got < st->rx_len) {
            ssize_t n = recv(st->sock_fd,
                             st->rx_buf + st->rx_got,
                             st->rx_len - st->rx_got,
                             MSG_DONTWAIT);
            if (n > 0) {
                st->rx_got += (size_t)n;
                if (st->rx_got < st->rx_len) continue;
            } else if (n == 0) {
                return false;
            } else {
                if (errno == EINTR) continue;
                if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
                return false;
            }
        }

        if (st->rx_buf && st->rx_got == st->rx_len) {
            st->rx_buf[st->rx_len] = '\0';
            free(st->last_from_android);
            st->last_from_android = st->rx_buf;
            st->last_from_android_len = st->rx_len;
            free(st->last_from_niri);
            st->last_from_niri = NULL;
            st->last_from_niri_len = 0;
            st->rx_buf = NULL;
            st->rx_hdr_got = 0;
            st->rx_got = 0;

            set_niri_selection(st, st->last_from_android, st->last_from_android_len);
            fprintf(stderr, "wayshim-clipboard-bridge: android->niri (%zu bytes)\n",
                    st->last_from_android_len);
            fflush(stderr);
        }
    }
}

#ifdef WAYSHIM_HAVE_X11_CLIPBOARD
static void handle_x11_selection_request(struct app_state *st, const XSelectionRequestEvent *req) {
    XSelectionEvent resp;
    memset(&resp, 0, sizeof(resp));
    resp.type = SelectionNotify;
    resp.display = req->display;
    resp.requestor = req->requestor;
    resp.selection = req->selection;
    resp.target = req->target;
    resp.time = req->time;
    resp.property = None;

    Atom dest = (req->property != None) ? req->property : req->target;
    if (req->selection == st->atom_clipboard && st->last_from_android && st->last_from_android_len > 0) {
        if (req->target == st->atom_targets) {
            Atom targets[5] = {
                st->atom_targets,
                st->atom_utf8,
                st->atom_text_plain_utf8,
                st->atom_text_plain,
                XA_STRING,
            };
            XChangeProperty(st->xdpy, req->requestor, dest, XA_ATOM, 32,
                            PropModeReplace, (const unsigned char *)targets, 5);
            resp.property = dest;
        } else if (req->target == st->atom_utf8 ||
                   req->target == st->atom_text_plain_utf8 ||
                   req->target == st->atom_text_plain ||
                   req->target == XA_STRING) {
            size_t len = st->last_from_android_len;
            if (len > CLIP_MAX_BYTES) len = CLIP_MAX_BYTES;
            XChangeProperty(st->xdpy, req->requestor, dest, req->target, 8,
                            PropModeReplace, (const unsigned char *)st->last_from_android,
                            (int)len);
            resp.property = dest;
        }
    }

    XSendEvent(st->xdpy, req->requestor, False, 0, (XEvent *)&resp);
    XFlush(st->xdpy);
}

static void handle_x11_selection_notify(struct app_state *st, const XSelectionEvent *ev) {
    if (ev->selection != st->atom_clipboard) return;
    if (ev->property == None) {
        if (st->x11_pending_target == st->atom_utf8) {
            st->x11_pending_target = XA_STRING;
            XConvertSelection(st->xdpy, st->atom_clipboard, XA_STRING,
                              st->atom_prop, st->xwin, CurrentTime);
            XFlush(st->xdpy);
        }
        return;
    }

    Atom actual_type = None;
    int actual_fmt = 0;
    unsigned long nitems = 0;
    unsigned long bytes_after = 0;
    unsigned char *prop = NULL;
    if (XGetWindowProperty(st->xdpy, st->xwin, ev->property, 0,
                           (long)(CLIP_MAX_BYTES / 4U), True, AnyPropertyType,
                           &actual_type, &actual_fmt, &nitems, &bytes_after, &prop) != Success) {
        return;
    }
    if (!prop) return;
    if (actual_type != st->atom_incr && actual_fmt == 8 && nitems > 0) {
        size_t len = (size_t)nitems;
        if (len > CLIP_MAX_BYTES) len = CLIP_MAX_BYTES;
        char *copy = malloc(len + 1U);
        if (copy) {
            memcpy(copy, prop, len);
            copy[len] = '\0';
            publish_desktop_clipboard(st, copy, len);
        }
    }
    XFree(prop);
}

static int run_x11_bridge(struct app_state *st, const char *sock_path) {
    const char *disp = getenv("DISPLAY");
    if (!disp || disp[0] == '\0') disp = ":0";
    st->xdpy = XOpenDisplay(disp);
    if (!st->xdpy) {
        fprintf(stderr, "wayshim-clipboard-bridge: XOpenDisplay(%s) failed\n", disp);
        return 1;
    }
    int xfixes_err = 0;
    if (!XFixesQueryExtension(st->xdpy, &st->xfixes_ev_base, &xfixes_err)) {
        fprintf(stderr, "wayshim-clipboard-bridge: XFixes unavailable on %s\n", disp);
        XCloseDisplay(st->xdpy);
        st->xdpy = NULL;
        return 1;
    }

    st->xwin = XCreateSimpleWindow(st->xdpy, DefaultRootWindow(st->xdpy), 0, 0, 1, 1, 0, 0, 0);
    st->atom_clipboard = XInternAtom(st->xdpy, "CLIPBOARD", False);
    st->atom_targets = XInternAtom(st->xdpy, "TARGETS", False);
    st->atom_utf8 = XInternAtom(st->xdpy, "UTF8_STRING", False);
    st->atom_text_plain_utf8 = XInternAtom(st->xdpy, "text/plain;charset=utf-8", False);
    st->atom_text_plain = XInternAtom(st->xdpy, "text/plain", False);
    st->atom_incr = XInternAtom(st->xdpy, "INCR", False);
    st->atom_prop = XInternAtom(st->xdpy, "WAYSHIM_CLIPBOARD", False);

    XFixesSelectSelectionInput(st->xdpy, st->xwin, st->atom_clipboard,
                               XFixesSetSelectionOwnerNotifyMask);
    XFlush(st->xdpy);

    st->sock_fd = connect_unix_socket(sock_path);
    if (st->sock_fd < 0) {
        fprintf(stderr, "wayshim-clipboard-bridge: failed to connect %s: %s\n",
                sock_path, strerror(errno));
        XDestroyWindow(st->xdpy, st->xwin);
        XCloseDisplay(st->xdpy);
        st->xdpy = NULL;
        return 1;
    }

    fprintf(stderr, "wayshim-clipboard-bridge: connected %s <-> X11 %s (XFixes)\n",
            sock_path, disp);
    fflush(stderr);

    int x11_fd = ConnectionNumber(st->xdpy);
    while (!g_stop) {
        while (XPending(st->xdpy) > 0) {
            XEvent ev;
            XNextEvent(st->xdpy, &ev);
            if (ev.type == SelectionRequest) {
                handle_x11_selection_request(st, &ev.xselectionrequest);
            } else if (ev.type == SelectionNotify) {
                handle_x11_selection_notify(st, &ev.xselection);
            } else if (ev.type == st->xfixes_ev_base + XFixesSelectionNotify) {
                const XFixesSelectionNotifyEvent *sev = (const XFixesSelectionNotifyEvent *)&ev;
                if (sev->selection == st->atom_clipboard &&
                    sev->owner != None && sev->owner != st->xwin) {
                    st->x11_pending_target = st->atom_utf8;
                    XConvertSelection(st->xdpy, st->atom_clipboard, st->atom_utf8,
                                      st->atom_prop, st->xwin, CurrentTime);
                    XFlush(st->xdpy);
                }
            }
        }
        XFlush(st->xdpy);

        struct pollfd pfds[2] = {
            {.fd = x11_fd, .events = POLLIN, .revents = 0},
            {.fd = st->sock_fd, .events = POLLIN, .revents = 0},
        };
        int pr = poll(pfds, 2U, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) break;
        if (pfds[1].revents & (POLLERR | POLLHUP)) break;
        if (pfds[1].revents & POLLIN) {
            if (!handle_sock_readable(st)) break;
        }
    }

    close(st->sock_fd);
    free(st->rx_buf);
    free(st->last_from_android);
    free(st->last_from_niri);
    XDestroyWindow(st->xdpy, st->xwin);
    XCloseDisplay(st->xdpy);
    st->xdpy = NULL;
    return 0;
}
#endif

int main(int argc, char **argv) {
    (void)argc;
    (void)argv;
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    signal(SIGPIPE, SIG_IGN);

    const char *wl_name = getenv("WAYLAND_DISPLAY");
    if (!wl_name || wl_name[0] == '\0') wl_name = "wayland-1";
    const char *sock_path = getenv("WAYSHIM_CLIPBOARD_SOCKET");
    char sock_buf[256];
    if (!sock_path || sock_path[0] == '\0') {
        const char *rt = getenv("WAYSHIM_HOST_RUNTIME_DIR");
        if (!rt || rt[0] == '\0') rt = getenv("XDG_RUNTIME_DIR");
        if (!rt || rt[0] == '\0') rt = "/run/user/1000";
        snprintf(sock_buf, sizeof(sock_buf), "%s/wayshim-clipboard.sock", rt);
        sock_path = sock_buf;
    }

    struct app_state st;
    memset(&st, 0, sizeof(st));
    st.sock_fd = -1;
    st.pipe_fd = -1;

    st.dpy = wl_display_connect(wl_name);
    if (!st.dpy) {
        fprintf(stderr, "wayshim-clipboard-bridge: failed to connect %s\n", wl_name);
        return 1;
    }
    st.reg = wl_display_get_registry(st.dpy);
    wl_registry_add_listener(st.reg, &k_reg_listener, &st);
    wl_display_roundtrip(st.dpy);

    if (!st.seat || (!st.ext_mgr && !st.wlr_mgr)) {
        if (st.seat) wl_seat_destroy(st.seat);
        if (st.reg) wl_registry_destroy(st.reg);
        wl_display_disconnect(st.dpy);
        st.seat = NULL;
        st.reg = NULL;
        st.dpy = NULL;
#ifdef WAYSHIM_HAVE_X11_CLIPBOARD
        return run_x11_bridge(&st, sock_path);
#else
        fprintf(stderr, "wayshim-clipboard-bridge: missing globals ext_mgr/wlr_mgr\n");
        return 1;
#endif
    }
    if (st.ext_mgr) {
        st.use_wlr = false;
        st.ext_dev = ext_data_control_manager_v1_get_data_device(st.ext_mgr, st.seat);
        ext_data_control_device_v1_add_listener(st.ext_dev, &k_ext_dev_listener, &st);
    } else {
        st.use_wlr = true;
        st.wlr_dev = zwlr_data_control_manager_v1_get_data_device(st.wlr_mgr, st.seat);
        zwlr_data_control_device_v1_add_listener(st.wlr_dev, &k_wlr_dev_listener, &st);
    }
    wl_display_roundtrip(st.dpy);

    st.sock_fd = connect_unix_socket(sock_path);
    if (st.sock_fd < 0) {
        fprintf(stderr, "wayshim-clipboard-bridge: failed to connect %s: %s\n",
                sock_path, strerror(errno));
        wl_display_disconnect(st.dpy);
        return 1;
    }

    fprintf(stderr, "wayshim-clipboard-bridge: connected %s <-> %s (%s)\n",
            sock_path, wl_name, st.use_wlr ? "zwlr_data_control_v1" : "ext_data_control_v1");
    fflush(stderr);

    int wl_fd = wl_display_get_fd(st.dpy);
    while (!g_stop) {
        while (wl_display_prepare_read(st.dpy) != 0) {
            if (wl_display_dispatch_pending(st.dpy) < 0) {
                g_stop = 1;
                break;
            }
        }
        if (g_stop) {
            wl_display_cancel_read(st.dpy);
            break;
        }
        wl_display_flush(st.dpy);

        struct pollfd pfds[3] = {
            {.fd = wl_fd, .events = POLLIN, .revents = 0},
            {.fd = st.sock_fd, .events = POLLIN, .revents = 0},
            {.fd = st.pipe_fd, .events = POLLIN, .revents = 0},
        };
        nfds_t nfds = (st.pipe_fd >= 0) ? 3U : 2U;
        int pr = poll(pfds, nfds, -1);
        if (pr < 0) {
            wl_display_cancel_read(st.dpy);
            if (errno == EINTR) continue;
            break;
        }

        if (pfds[0].revents & POLLIN) {
            if (wl_display_read_events(st.dpy) < 0) break;
            if (wl_display_dispatch_pending(st.dpy) < 0) break;
        } else {
            wl_display_cancel_read(st.dpy);
        }

        if (pfds[0].revents & (POLLERR | POLLHUP)) break;
        if (pfds[1].revents & (POLLERR | POLLHUP)) break;
        if (pfds[1].revents & POLLIN) {
            if (!handle_sock_readable(&st)) break;
        }
        if (nfds == 3U && (pfds[2].revents & (POLLIN | POLLHUP | POLLERR))) {
            handle_pipe_readable(&st);
        }
    }

    close_pipe_read(&st);
    close(st.sock_fd);
    free(st.rx_buf);
    free(st.last_from_android);
    free(st.last_from_niri);
    if (st.ext_dev) ext_data_control_device_v1_destroy(st.ext_dev);
    if (st.ext_mgr) ext_data_control_manager_v1_destroy(st.ext_mgr);
    if (st.wlr_dev) zwlr_data_control_device_v1_destroy(st.wlr_dev);
    if (st.wlr_mgr) zwlr_data_control_manager_v1_destroy(st.wlr_mgr);
    if (st.seat) wl_seat_destroy(st.seat);
    if (st.reg) wl_registry_destroy(st.reg);
    wl_display_disconnect(st.dpy);
    return 0;
}
