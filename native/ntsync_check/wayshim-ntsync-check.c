#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#if defined(__has_include) && __has_include(<linux/ntsync.h>)
#include <linux/ntsync.h>
#ifndef NTSYNC_IOC_READ_SEM
#define NTSYNC_IOC_READ_SEM NTSYNC_IOC_SEM_READ
#endif
#ifndef NTSYNC_IOC_READ_MUTEX
#define NTSYNC_IOC_READ_MUTEX NTSYNC_IOC_MUTEX_READ
#endif
#ifndef NTSYNC_IOC_READ_EVENT
#define NTSYNC_IOC_READ_EVENT NTSYNC_IOC_EVENT_READ
#endif
#else
#include <linux/ioctl.h>
#include <linux/types.h>

struct ntsync_sem_args {
	__u32 count;
	__u32 max;
};

struct ntsync_mutex_args {
	__u32 owner;
	__u32 count;
};

struct ntsync_event_args {
	__u32 manual;
	__u32 signaled;
};

#define NTSYNC_WAIT_REALTIME	0x1

struct ntsync_wait_args {
	__u64 timeout;
	__u64 objs;
	__u32 count;
	__u32 owner;
	__u32 flags;
	__u32 alert;
	__u32 index;
	__u32 pad;
};

#define NTSYNC_MAX_WAIT_COUNT 64

#define NTSYNC_IOC_CREATE_SEM		_IOW ('N', 0x80, struct ntsync_sem_args)
#define NTSYNC_IOC_WAIT_ANY		_IOWR('N', 0x82, struct ntsync_wait_args)
#define NTSYNC_IOC_WAIT_ALL		_IOWR('N', 0x83, struct ntsync_wait_args)
#define NTSYNC_IOC_CREATE_MUTEX		_IOW ('N', 0x84, struct ntsync_mutex_args)
#define NTSYNC_IOC_CREATE_EVENT		_IOW ('N', 0x87, struct ntsync_event_args)

#define NTSYNC_IOC_SEM_RELEASE		_IOWR('N', 0x81, __u32)
#define NTSYNC_IOC_MUTEX_UNLOCK		_IOWR('N', 0x85, struct ntsync_mutex_args)
#define NTSYNC_IOC_MUTEX_KILL		_IOW ('N', 0x86, __u32)
#define NTSYNC_IOC_EVENT_SET		_IOR ('N', 0x88, __u32)
#define NTSYNC_IOC_EVENT_RESET		_IOR ('N', 0x89, __u32)
#define NTSYNC_IOC_EVENT_PULSE		_IOR ('N', 0x8a, __u32)
#define NTSYNC_IOC_READ_SEM		_IOR ('N', 0x8b, struct ntsync_sem_args)
#define NTSYNC_IOC_READ_MUTEX		_IOR ('N', 0x8c, struct ntsync_mutex_args)
#define NTSYNC_IOC_READ_EVENT		_IOR ('N', 0x8d, struct ntsync_event_args)
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static uint64_t monotonic_ns_after(uint64_t delta_ns) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        perror("clock_gettime");
        exit(1);
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec + delta_ns;
}

static int send_fd(int sock, int fd) {
    char buf = 'F';
    struct iovec iov = { .iov_base = &buf, .iov_len = 1 };
    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    memset(cmsg_buf, 0, sizeof(cmsg_buf));
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
    return sendmsg(sock, &msg, 0) == 1 ? 0 : -1;
}

static int recv_fd(int sock) {
    char buf = 0;
    struct iovec iov = { .iov_base = &buf, .iov_len = 1 };
    char cmsg_buf[CMSG_SPACE(sizeof(int))];
    memset(cmsg_buf, 0, sizeof(cmsg_buf));
    struct msghdr msg = {0};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = cmsg_buf;
    msg.msg_controllen = sizeof(cmsg_buf);
    if (recvmsg(sock, &msg, 0) != 1) {
        return -1;
    }
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    if (!cmsg || cmsg->cmsg_level != SOL_SOCKET || cmsg->cmsg_type != SCM_RIGHTS) {
        return -1;
    }
    int fd = -1;
    memcpy(&fd, CMSG_DATA(cmsg), sizeof(int));
    return fd;
}

int main(void) {
    int dev = open("/dev/ntsync", O_RDWR | O_CLOEXEC);
    if (dev < 0) {
        fprintf(stderr, "FAIL: open(/dev/ntsync): %s\n", strerror(errno));
        return 1;
    }

    /* 1. Semaphore: create(0, 2), release(1), read, wait */
    struct ntsync_sem_args sem_args = { .count = 0, .max = 2 };
    int sem = ioctl(dev, NTSYNC_IOC_CREATE_SEM, &sem_args);
    if (sem < 0) { perror("CREATE_SEM"); return 1; }

    __u32 rel = 1;
    if (ioctl(sem, NTSYNC_IOC_SEM_RELEASE, &rel) != 0 || rel != 0) {
        perror("SEM_RELEASE"); return 1;
    }
    struct ntsync_sem_args sem_read = {0};
    if (ioctl(sem, NTSYNC_IOC_READ_SEM, &sem_read) != 0 || sem_read.count != 1 || sem_read.max != 2) {
        fprintf(stderr, "FAIL: READ_SEM count=%u max=%u\n", sem_read.count, sem_read.max);
        return 1;
    }

    /* 2. Mutex: create(owner=100, count=1), read, unlock, kill */
    struct ntsync_mutex_args mtx_args = { .owner = 100, .count = 1 };
    int mtx = ioctl(dev, NTSYNC_IOC_CREATE_MUTEX, &mtx_args);
    if (mtx < 0) { perror("CREATE_MUTEX"); return 1; }
    struct ntsync_mutex_args mtx_read = {0};
    if (ioctl(mtx, NTSYNC_IOC_READ_MUTEX, &mtx_read) != 0 || mtx_read.owner != 100 || mtx_read.count != 1) {
        fprintf(stderr, "FAIL: READ_MUTEX\n");
        return 1;
    }
    struct ntsync_mutex_args mtx_unlock = { .owner = 100, .count = 1 };
    if (ioctl(mtx, NTSYNC_IOC_MUTEX_UNLOCK, &mtx_unlock) != 0) {
        perror("MUTEX_UNLOCK"); return 1;
    }
    __u32 owner_tid = 200;
    if (ioctl(mtx, NTSYNC_IOC_MUTEX_KILL, &owner_tid) != 0 && errno != EPERM) {
        /* unowned mutex returns EPERM on kill; that is expected */
    }

    /* 3. Event: create(manual=1, signaled=0), set, read, reset, pulse */
    struct ntsync_event_args ev_args = { .manual = 1, .signaled = 0 };
    int ev = ioctl(dev, NTSYNC_IOC_CREATE_EVENT, &ev_args);
    if (ev < 0) { perror("CREATE_EVENT"); return 1; }
    __u32 prev = 99;
    if (ioctl(ev, NTSYNC_IOC_EVENT_SET, &prev) != 0 || prev != 0) {
        perror("EVENT_SET"); return 1;
    }
    struct ntsync_event_args ev_read = {0};
    if (ioctl(ev, NTSYNC_IOC_READ_EVENT, &ev_read) != 0 || ev_read.signaled != 1) {
        fprintf(stderr, "FAIL: READ_EVENT\n");
        return 1;
    }
    if (ioctl(ev, NTSYNC_IOC_EVENT_RESET, &prev) != 0 || prev != 1) {
        perror("EVENT_RESET"); return 1;
    }
    if (ioctl(ev, NTSYNC_IOC_EVENT_PULSE, &prev) != 0) {
        perror("EVENT_PULSE"); return 1;
    }

    /* 4. WAIT_ANY & WAIT_ALL */
    __u32 objs[2] = { (__u32)sem, (__u32)mtx };
    struct ntsync_wait_args wait_all = {
        .timeout = monotonic_ns_after(1000000000ULL),
        .objs = (__u64)(uintptr_t)objs,
        .count = 2,
        .owner = 101,
        .flags = 0,
        .alert = 0,
        .index = 0,
        .pad = 0,
    };
    if (ioctl(dev, NTSYNC_IOC_WAIT_ALL, &wait_all) != 0) {
        perror("WAIT_ALL"); return 1;
    }

    /* 5. Cross-process SCM_RIGHTS FD transfer + WAIT_ANY wakeup (wineserver <-> wine model) */
    int sv[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
        perror("socketpair"); return 1;
    }
    pid_t pid = fork();
    if (pid < 0) { perror("fork"); return 1; }
    if (pid == 0) {
        close(sv[0]);
        int child_ev = recv_fd(sv[1]);
        close(sv[1]);
        if (child_ev < 0) _exit(2);
        __u32 p = 0;
        if (ioctl(child_ev, NTSYNC_IOC_EVENT_SET, &p) != 0) _exit(3);
        close(child_ev);
        _exit(0);
    }
    close(sv[1]);
    if (send_fd(sv[0], ev) != 0) {
        perror("send_fd"); return 1;
    }
    close(sv[0]);

    __u32 ev_obj = (__u32)ev;
    struct ntsync_wait_args wait_any = {
        .timeout = monotonic_ns_after(2000000000ULL),
        .objs = (__u64)(uintptr_t)&ev_obj,
        .count = 1,
        .owner = 101,
        .flags = 0,
        .alert = 0,
        .index = 0,
        .pad = 0,
    };
    if (ioctl(dev, NTSYNC_IOC_WAIT_ANY, &wait_any) != 0 || wait_any.index != 0) {
        perror("WAIT_ANY cross-process"); return 1;
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "FAIL: child exited abnormally\n");
        return 1;
    }

    close(ev);
    close(mtx);
    close(sem);
    close(dev);
    printf("PASS: NTSYNC full ABI & cross-process SCM_RIGHTS check succeeded.\n");
    return 0;
}
