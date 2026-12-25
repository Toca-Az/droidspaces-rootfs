// Zero-polling Unix socket & compositor lifecycle watcher using inotify + pidfd_open.
// Replaces shell sleep/stat/kill-0 polling loops in wayshim-session-start.sh.

#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static void install_signal_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_signal;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
}

static int open_pidfd(pid_t pid) {
#ifdef SYS_pidfd_open
    int fd = (int)syscall(SYS_pidfd_open, pid, 0U);
    return fd;
#else
    (void)pid;
    errno = ENOSYS;
    return -1;
#endif
}

static bool check_socket_stat(const char *path, uint64_t *ino_out) {
    struct stat st;
    if (stat(path, &st) != 0) {
        return false;
    }
    if (!S_ISSOCK(st.st_mode)) {
        return false;
    }
    if (ino_out != NULL) {
        *ino_out = (uint64_t)st.st_ino;
    }
    return true;
}

static bool parse_u64(const char *s, uint64_t *out) {
    if (!s || !*s) {
        return false;
    }
    char *end = NULL;
    errno = 0;
    unsigned long long val = strtoull(s, &end, 10);
    if (errno != 0 || !end || *end != '\0') {
        return false;
    }
    *out = (uint64_t)val;
    return true;
}

static bool parse_pid(const char *s, pid_t *out) {
    uint64_t val = 0;
    if (!parse_u64(s, &val) || val == 0 || val > INT32_MAX) {
        return false;
    }
    *out = (pid_t)val;
    return true;
}

static int build_path(char *buf, size_t sz, const char *dir, const char *name) {
    int n = snprintf(buf, sz, "%s/%s", dir, name);
    if (n < 0 || (size_t)n >= sz) {
        return -1;
    }
    return 0;
}

static int drain_inotify_match(int ifd, const char *target_name, bool *dir_gone) {
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool matched = false;
    *dir_gone = false;

    for (;;) {
        ssize_t len = read(ifd, buf, sizeof(buf));
        if (len < 0) {
            if (errno == EINTR) {
                if (g_stop) {
                    return -1;
                }
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            return -1;
        }
        if (len == 0) {
            break;
        }

        const char *ptr = buf;
        while (ptr < buf + len) {
            const struct inotify_event *ev = (const struct inotify_event *)ptr;
            if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) {
                *dir_gone = true;
                matched = true;
            } else if (ev->mask & IN_Q_OVERFLOW) {
                matched = true;
            } else if (ev->len > 0 && strcmp(ev->name, target_name) == 0) {
                matched = true;
            }
            ptr += sizeof(struct inotify_event) + ev->len;
        }
    }

    return matched ? 1 : 0;
}

static int cmd_wait(const char *dir, const char *name, bool has_pid, pid_t pid) {
    char path[PATH_MAX];
    if (build_path(path, sizeof(path), dir, name) != 0) {
        fprintf(stderr, "wayshim-sock-watch: path too long\n");
        return 1;
    }

    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) {
        perror("wayshim-sock-watch: inotify_init1");
        return 1;
    }

    int wd = inotify_add_watch(ifd, dir, IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF);
    if (wd < 0) {
        perror("wayshim-sock-watch: inotify_add_watch");
        close(ifd);
        return 1;
    }

    int pfd = -1;
    if (has_pid) {
        pfd = open_pidfd(pid);
        if (pfd < 0) {
            int rc = (errno == ESRCH) ? 2 : 1;
            if (rc == 1) {
                perror("wayshim-sock-watch: pidfd_open");
            }
            close(ifd);
            return rc;
        }
    }

    if (check_socket_stat(path, NULL)) {
        if (pfd >= 0) close(pfd);
        close(ifd);
        return 0;
    }

    for (;;) {
        if (g_stop) {
            if (pfd >= 0) close(pfd);
            close(ifd);
            return 130;
        }

        struct pollfd fds[2];
        nfds_t nfds = 1;
        fds[0].fd = ifd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        if (pfd >= 0) {
            fds[1].fd = pfd;
            fds[1].events = POLLIN;
            fds[1].revents = 0;
            nfds = 2;
        }

        int pr = poll(fds, nfds, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("wayshim-sock-watch: poll");
            if (pfd >= 0) close(pfd);
            close(ifd);
            return 1;
        }

        if (pfd >= 0 && (fds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            close(pfd);
            close(ifd);
            return 2;
        }

        if (fds[0].revents & POLLIN) {
            bool dir_gone = false;
            int dr = drain_inotify_match(ifd, name, &dir_gone);
            if (dr < 0) {
                if (pfd >= 0) close(pfd);
                close(ifd);
                return g_stop ? 130 : 1;
            }
            if (dir_gone) {
                if (pfd >= 0) close(pfd);
                close(ifd);
                return 1;
            }
            if (dr > 0 && check_socket_stat(path, NULL)) {
                if (pfd >= 0) close(pfd);
                close(ifd);
                return 0;
            }
        }
    }
}

static int cmd_session(const char *dir, const char *name, uint64_t expected_ino, pid_t pid) {
    char path[PATH_MAX];
    if (build_path(path, sizeof(path), dir, name) != 0) {
        fprintf(stderr, "wayshim-sock-watch: path too long\n");
        return 1;
    }

    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) {
        perror("wayshim-sock-watch: inotify_init1");
        return 1;
    }

    int wd = inotify_add_watch(
        ifd, dir,
        IN_DELETE | IN_MOVED_FROM | IN_CREATE | IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF);
    if (wd < 0) {
        perror("wayshim-sock-watch: inotify_add_watch");
        close(ifd);
        return 1;
    }

    int pfd = open_pidfd(pid);
    if (pfd < 0) {
        int rc = (errno == ESRCH) ? 0 : 1;
        if (rc == 1) {
            perror("wayshim-sock-watch: pidfd_open");
        }
        close(ifd);
        return rc;
    }

    uint64_t cur_ino = 0;
    if (!check_socket_stat(path, &cur_ino) || cur_ino != expected_ino) {
        close(pfd);
        close(ifd);
        return 10;
    }

    for (;;) {
        if (g_stop) {
            close(pfd);
            close(ifd);
            return 130;
        }

        struct pollfd fds[2];
        fds[0].fd = ifd;
        fds[0].events = POLLIN;
        fds[0].revents = 0;
        fds[1].fd = pfd;
        fds[1].events = POLLIN;
        fds[1].revents = 0;

        int pr = poll(fds, 2, -1);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("wayshim-sock-watch: poll");
            close(pfd);
            close(ifd);
            return 1;
        }

        if (fds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
            close(pfd);
            close(ifd);
            return 0;
        }

        if (fds[0].revents & POLLIN) {
            bool dir_gone = false;
            int dr = drain_inotify_match(ifd, name, &dir_gone);
            if (dr < 0) {
                close(pfd);
                close(ifd);
                return g_stop ? 130 : 1;
            }
            if (dir_gone) {
                close(pfd);
                close(ifd);
                return 10;
            }
            if (dr > 0) {
                cur_ino = 0;
                if (!check_socket_stat(path, &cur_ino) || cur_ino != expected_ino) {
                    close(pfd);
                    close(ifd);
                    return 10;
                }
            }
        }
    }
}

static void usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  wayshim-sock-watch wait <dir> <name> [--pid <pid>]\n"
            "  wayshim-sock-watch session <dir> <name> <expected_ino> <pid>\n");
}

int main(int argc, char **argv) {
    install_signal_handlers();

    if (argc < 2) {
        usage();
        return 1;
    }

    if (strcmp(argv[1], "wait") == 0) {
        if (argc != 4 && argc != 6) {
            usage();
            return 1;
        }
        bool has_pid = false;
        pid_t pid = 0;
        if (argc == 6) {
            if (strcmp(argv[4], "--pid") != 0 || !parse_pid(argv[5], &pid)) {
                usage();
                return 1;
            }
            has_pid = true;
        }
        return cmd_wait(argv[2], argv[3], has_pid, pid);
    }

    if (strcmp(argv[1], "session") == 0) {
        if (argc != 6) {
            usage();
            return 1;
        }
        uint64_t expected_ino = 0;
        pid_t pid = 0;
        if (!parse_u64(argv[4], &expected_ino) || !parse_pid(argv[5], &pid)) {
            usage();
            return 1;
        }
        return cmd_session(argv[2], argv[3], expected_ino, pid);
    }

    usage();
    return 1;
}
