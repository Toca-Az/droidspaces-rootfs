#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

/*
 * Wayland client compatibility LD_PRELOAD shim for nested compositors
 * (e.g., Hyprland / Aquamarine) that bind wl_seat at a higher version
 * than the host Wayland server advertises.
 *
 * Wraps wl_display_connect() with a socketpair and an event-driven poll()
 * wire-protocol relay that clamps wl_registry.bind("wl_seat") version to
 * the version advertised by wl_registry.global("wl_seat").
 */

struct fd_fifo {
    int fds[256];
    int count;
};

#define MAX_GLOBALS 256

struct global_entry {
    uint32_t name;
    uint32_t ver;
};

#define MAX_REGISTRIES 16

struct wl_compat_ctx {
    int client_fd;
    int server_fd;
    uint32_t registry_ids[MAX_REGISTRIES];
    int registry_count;
    uint32_t xdg_wm_base_id;
    uint32_t xdg_surface_id;
    uint32_t xdg_toplevel_id;
    uint32_t fallback_w;
    uint32_t fallback_h;
    struct global_entry globals[MAX_GLOBALS];
    int global_count;
};

static int is_registry(const struct wl_compat_ctx *ctx, uint32_t id) {
    if (id == 0u) return 0;
    for (int i = 0; i < ctx->registry_count; i++) {
        if (ctx->registry_ids[i] == id) return 1;
    }
    return 0;
}

static int send_all(int fd, const void *buf, size_t len, struct fd_fifo *fds) {
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < len) {
        struct msghdr msg;
        struct iovec iov;
        char cbuf[CMSG_SPACE(sizeof(int) * 256)];
        memset(&msg, 0, sizeof(msg));
        iov.iov_base = (void *)(p + sent);
        iov.iov_len = len - sent;
        msg.msg_iov = &iov;
        msg.msg_iovlen = 1;

        if (fds && fds->count > 0) {
            int n = fds->count > 256 ? 256 : fds->count;
            msg.msg_control = cbuf;
            msg.msg_controllen = CMSG_SPACE(sizeof(int) * (size_t)n);
            struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
            cm->cmsg_level = SOL_SOCKET;
            cm->cmsg_type = SCM_RIGHTS;
            cm->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)n);
            memcpy(CMSG_DATA(cm), fds->fds, sizeof(int) * (size_t)n);
        }

        ssize_t r = sendmsg(fd, &msg, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                struct pollfd pfd = { .fd = fd, .events = POLLOUT };
                poll(&pfd, 1, -1);
                continue;
            }
            return -1;
        }
        if (fds && fds->count > 0) {
            int n = fds->count > 256 ? 256 : fds->count;
            for (int i = 0; i < n; i++) close(fds->fds[i]);
            if (fds->count > n) {
                memmove(fds->fds, fds->fds + n, sizeof(int) * (size_t)(fds->count - n));
            }
            fds->count -= n;
        }
        sent += (size_t)r;
    }
    return 0;
}

static uint32_t read_u32(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}

static void write_u32(uint8_t *p, uint32_t v) {
    memcpy(p, &v, 4);
}

static size_t align4(size_t n) {
    return (n + 3u) & ~3u;
}

static void handle_c2s(struct wl_compat_ctx *ctx, uint8_t *pkt, size_t len) {
    uint32_t obj = read_u32(pkt);
    uint32_t hdr = read_u32(pkt + 4);
    uint16_t opcode = (uint16_t)(hdr & 0xffffu);

    /* wl_display (1) :: get_registry (1) -> new_id */
    if (obj == 1u && opcode == 1u && len >= 12u) {
        uint32_t rid = read_u32(pkt + 8);
        if (!is_registry(ctx, rid) && ctx->registry_count < MAX_REGISTRIES) {
            ctx->registry_ids[ctx->registry_count++] = rid;
        }
        return;
    }

    /* wl_registry :: bind (0) -> name(u), interface(s), version(u), id(n) */
    if (is_registry(ctx, obj) && opcode == 0u && len >= 20u) {
        uint32_t name = read_u32(pkt + 8);
        uint32_t slen = read_u32(pkt + 12);
        size_t padded = align4(slen);
        if (slen > 0u && 16u + padded + 8u <= len) {
            const char *iface = (const char *)(pkt + 16);
            uint32_t req_ver = read_u32(pkt + 16u + padded);
            uint32_t new_id = read_u32(pkt + 16u + padded + 4u);
            if (iface[slen - 1u] == '\0' && strcmp(iface, "xdg_wm_base") == 0) {
                ctx->xdg_wm_base_id = new_id;
                if (req_ver > 4u) req_ver = 4u;
            }
            uint32_t max_ver = req_ver;
            for (int i = 0; i < ctx->global_count; i++) {
                if (ctx->globals[i].name == name) {
                    if (ctx->globals[i].ver > 0u && max_ver > ctx->globals[i].ver) {
                        max_ver = ctx->globals[i].ver;
                    }
                    break;
                }
            }
            write_u32(pkt + 16u + padded, max_ver);
        }
        return;
    }

    /* xdg_wm_base :: get_xdg_surface (2) -> id(n), surface(o) */
    if (ctx->xdg_wm_base_id != 0u && obj == ctx->xdg_wm_base_id && opcode == 2u && len >= 16u) {
        ctx->xdg_surface_id = read_u32(pkt + 8);
        return;
    }

    /* xdg_surface :: get_toplevel (1) -> id(n) */
    if (ctx->xdg_surface_id != 0u && obj == ctx->xdg_surface_id && opcode == 1u && len >= 12u) {
        ctx->xdg_toplevel_id = read_u32(pkt + 8);
        return;
    }
}

static void handle_s2c(struct wl_compat_ctx *ctx, uint8_t *pkt, size_t len) {
    uint32_t obj = read_u32(pkt);
    uint32_t hdr = read_u32(pkt + 4);
    uint16_t opcode = (uint16_t)(hdr & 0xffffu);

    /* wl_registry :: global (0) -> name(u), interface(s), version(u) */
    if (is_registry(ctx, obj) && opcode == 0u && len >= 20u) {
        uint32_t name = read_u32(pkt + 8);
        uint32_t slen = read_u32(pkt + 12);
        size_t padded = align4(slen);
        if (slen > 0u && 16u + padded + 4u <= len) {
            uint32_t ver = read_u32(pkt + 16u + padded);
            int idx = -1;
            for (int i = 0; i < ctx->global_count; i++) {
                if (ctx->globals[i].name == name) {
                    idx = i;
                    break;
                }
            }
            if (idx < 0 && ctx->global_count < MAX_GLOBALS) {
                idx = ctx->global_count++;
            }
            if (idx >= 0) {
                ctx->globals[idx].name = name;
                ctx->globals[idx].ver = ver;
            }
        }
        return;
    }

    /* xdg_toplevel :: configure (0) -> width(i), height(i), states(a) */
    if (ctx->xdg_toplevel_id != 0u && obj == ctx->xdg_toplevel_id) {
        if (opcode == 0u && len >= 20u) {
            uint32_t w = read_u32(pkt + 8);
            uint32_t h = read_u32(pkt + 12);
            if (w == 0u && h == 0u) {
                write_u32(pkt + 8, ctx->fallback_w);
                write_u32(pkt + 12, ctx->fallback_h);
            }
        }
    }
}

static int pump_fd(int src_fd, int dst_fd, struct wl_compat_ctx *ctx, int is_c2s,
                   uint8_t *buf, size_t buf_cap, size_t *buf_len, struct fd_fifo *fds) {
    struct msghdr msg;
    struct iovec iov;
    char cbuf[CMSG_SPACE(sizeof(int) * 256)];
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = buf + *buf_len;
    iov.iov_len = buf_cap - *buf_len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);

    ssize_t r = recvmsg(src_fd, &msg, MSG_CMSG_CLOEXEC);
    if (r <= 0) {
        if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
            return 0;
        return -1;
    }
    *buf_len += (size_t)r;

    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&msg); cm != NULL; cm = CMSG_NXTHDR(&msg, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            int n = (int)((cm->cmsg_len - CMSG_LEN(0)) / sizeof(int));
            int *rfds = (int *)CMSG_DATA(cm);
            for (int i = 0; i < n; i++) {
                if (fds->count < 256) fds->fds[fds->count++] = rfds[i];
                else close(rfds[i]);
            }
        }
    }

    size_t off = 0;
    while (off + 8u <= *buf_len) {
        uint32_t hdr = read_u32(buf + off + 4u);
        uint16_t mlen = (uint16_t)(hdr >> 16);
        if (mlen < 8u || off + mlen > *buf_len) break;
        if (is_c2s) handle_c2s(ctx, buf + off, mlen);
        else handle_s2c(ctx, buf + off, mlen);
        off += mlen;
    }

    if (off > 0) {
        if (send_all(dst_fd, buf, off, fds) < 0) return -1;
        if (*buf_len > off) {
            memmove(buf, buf + off, *buf_len - off);
        }
        *buf_len -= off;
    }
    return 0;
}

static void *relay_thread(void *arg) {
    struct wl_compat_ctx *ctx = (struct wl_compat_ctx *)arg;
    uint8_t cbuf[65536];
    uint8_t sbuf[65536];
    size_t clen = 0, slen = 0;
    struct fd_fifo cfds = { .count = 0 };
    struct fd_fifo sfds = { .count = 0 };

    struct pollfd pfds[2];
    pfds[0].fd = ctx->client_fd;
    pfds[0].events = POLLIN;
    pfds[1].fd = ctx->server_fd;
    pfds[1].events = POLLIN;

    while (poll(pfds, 2, -1) >= 0) {
        if (pfds[0].revents & POLLIN) {
            if (pump_fd(ctx->client_fd, ctx->server_fd, ctx, 1, cbuf, sizeof(cbuf), &clen, &cfds) < 0)
                break;
        }
        if (pfds[1].revents & POLLIN) {
            if (pump_fd(ctx->server_fd, ctx->client_fd, ctx, 0, sbuf, sizeof(sbuf), &slen, &sfds) < 0)
                break;
        }
        if ((pfds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
            (pfds[1].revents & (POLLERR | POLLHUP | POLLNVAL))) {
            break;
        }
    }

    for (int i = 0; i < cfds.count; i++) close(cfds.fds[i]);
    for (int i = 0; i < sfds.count; i++) close(sfds.fds[i]);
    close(ctx->client_fd);
    close(ctx->server_fd);
    free(ctx);
    return NULL;
}

static int connect_wayland_socket(const char *name) {
    if (!name || name[0] == '\0') name = getenv("WAYLAND_DISPLAY");
    if (!name || name[0] == '\0') name = "wayland-0";

    char path[256];
    if (name[0] == '/') {
        snprintf(path, sizeof(path), "%s", name);
    } else {
        const char *xdg = getenv("XDG_RUNTIME_DIR");
        if (!xdg || xdg[0] == '\0') return -1;
        snprintf(path, sizeof(path), "%s/%s", xdg, name);
    }

    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;

    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        close(fd);
        return -1;
    }
    memcpy(addr.sun_path, path, strlen(path));

    if (connect(fd, (const struct sockaddr *)&addr, sizeof(addr)) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

typedef void *(*real_wl_display_connect_fn)(const char *name);
typedef void *(*real_wl_display_connect_to_fd_fn)(int fd);

void *wl_display_connect(const char *name) {
    real_wl_display_connect_fn real_connect =
        (real_wl_display_connect_fn)dlsym(RTLD_NEXT, "wl_display_connect");
    real_wl_display_connect_to_fd_fn real_connect_fd =
        (real_wl_display_connect_to_fd_fn)dlsym(RTLD_NEXT, "wl_display_connect_to_fd");

    if (!real_connect || !real_connect_fd) return NULL;

    int srv_fd = connect_wayland_socket(name);
    if (srv_fd < 0) return real_connect(name);

    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) < 0) {
        close(srv_fd);
        return real_connect(name);
    }

    struct wl_compat_ctx *ctx = (struct wl_compat_ctx *)calloc(1, sizeof(*ctx));
    if (!ctx) {
        close(sv[0]);
        close(sv[1]);
        close(srv_fd);
        return real_connect(name);
    }
    ctx->client_fd = sv[1];
    ctx->server_fd = srv_fd;
    ctx->fallback_w = 1696u;
    ctx->fallback_h = 1200u;

    pthread_t th;
    if (pthread_create(&th, NULL, relay_thread, ctx) != 0) {
        free(ctx);
        close(sv[0]);
        close(sv[1]);
        close(srv_fd);
        return real_connect(name);
    }
    pthread_detach(th);

    void *dpy = real_connect_fd(sv[0]);
    if (!dpy) {
        close(sv[0]);
    }
    return dpy;
}
