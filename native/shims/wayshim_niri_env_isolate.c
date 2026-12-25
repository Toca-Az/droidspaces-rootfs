#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <spawn.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/*
 * Thread-safe child-process environment isolation shim for Niri.
 *
 * Niri requires FD_MESA_DEBUG=sysmem to avoid Adreno 830 GMEM tiling corruption
 * when OnePlus Game Assistant overlays render concurrently on /dev/kgsl-3d0.
 * Calling unsetenv() inside Niri after startup is not thread-safe, so instead
 * this shim leaves Niri's own environ untouched and strips FD_MESA_DEBUG= from
 * envp at child spawn/exec boundaries (pidfd_spawnp, posix_spawnp, posix_spawn,
 * execve, execvpe, execvp, execv).
 */

extern char **environ;

static bool should_strip_env_entry(const char *entry)
{
    if (!entry)
        return false;
    return strncmp(entry, "FD_MESA_DEBUG=", 14) == 0 ||
           strncmp(entry, "WAYSHIM_PRELOAD_ONCE=", 20) == 0 ||
           strncmp(entry, "WAYSHIM_CHILD_PRELOAD=", 21) == 0;
}

/*
 * Parse WAYSHIM_CHILD_PRELOAD="<target_basename>:<preload_lib_path>".
 * Returns the library path if `target` matches <target_basename> and the
 * library is readable; otherwise returns NULL.
 */
static const char *match_child_preload(const char *target)
{
    if (!target)
        return NULL;
    const char *spec = getenv("WAYSHIM_CHILD_PRELOAD");
    if (!spec || !*spec)
        return NULL;
    const char *sep = strchr(spec, ':');
    if (!sep || sep == spec || !sep[1])
        return NULL;

    const char *base = strrchr(target, '/');
    const char *name = base ? (base + 1) : target;
    size_t target_len = (size_t)(sep - spec);
    if (strlen(name) != target_len || strncmp(name, spec, target_len) != 0)
        return NULL;

    const char *lib_path = sep + 1;
    if (access(lib_path, R_OK) != 0)
        return NULL;
    return lib_path;
}

static char **filter_envp(const char *target,
                          char *const envp[],
                          char ***heap_out,
                          char **preload_buf_out)
{
    *heap_out = NULL;
    *preload_buf_out = NULL;
    if (!envp)
        return NULL;

    const char *child_preload = match_child_preload(target);

    size_t count = 0;
    bool has_stripped = false;
    const char *existing_preload = NULL;
    for (size_t i = 0; envp[i] != NULL; ++i) {
        if (should_strip_env_entry(envp[i])) {
            has_stripped = true;
        } else {
            if (strncmp(envp[i], "LD_PRELOAD=", 11) == 0)
                existing_preload = envp[i];
            ++count;
        }
    }

    bool need_append = false;
    bool need_new_preload = false;
    if (child_preload) {
        if (!existing_preload) {
            need_new_preload = true;
        } else if (strstr(existing_preload + 11, child_preload) == NULL) {
            need_append = true;
        }
    }

    if (!has_stripped && !need_new_preload && !need_append)
        return (char **)envp;

    size_t extra = need_new_preload ? 1 : 0;
    char **filtered = (char **)malloc((count + extra + 1) * sizeof(char *));
    if (!filtered)
        return (char **)envp;

    if (need_append || need_new_preload) {
        const char *val = existing_preload ? (existing_preload + 11) : "";
        size_t val_len = strlen(val);
        size_t lib_len = strlen(child_preload);
        bool need_colon = (val_len > 0 && val[val_len - 1] != ':');
        size_t total = 11 + val_len + (need_colon ? 1 : 0) + lib_len + 1;
        char *buf = (char *)malloc(total);
        if (buf) {
            memcpy(buf, "LD_PRELOAD=", 11);
            memcpy(buf + 11, val, val_len);
            size_t pos = 11 + val_len;
            if (need_colon)
                buf[pos++] = ':';
            memcpy(buf + pos, child_preload, lib_len + 1);
            *preload_buf_out = buf;
        }
    }

    size_t j = 0;
    for (size_t i = 0; envp[i] != NULL; ++i) {
        if (should_strip_env_entry(envp[i]))
            continue;
        if (need_append && envp[i] == existing_preload && *preload_buf_out) {
            filtered[j++] = *preload_buf_out;
        } else {
            filtered[j++] = envp[i];
        }
    }
    if (need_new_preload && *preload_buf_out)
        filtered[j++] = *preload_buf_out;
    filtered[j] = NULL;
    *heap_out = filtered;
    return filtered;
}

static void *resolve_next(void **slot, const char *name)
{
    void *fn = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = dlsym(RTLD_NEXT, name);
        __atomic_store_n(slot, fn, __ATOMIC_RELEASE);
    }
    return fn;
}

int pidfd_spawnp(int *pidfd,
                 const char *file,
                 const posix_spawn_file_actions_t *facts,
                 const posix_spawnattr_t *attrp,
                 char *const argv[],
                 char *const envp[])
{
    typedef int (*fn_t)(int *, const char *, const posix_spawn_file_actions_t *,
                        const posix_spawnattr_t *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "pidfd_spawnp");
    if (!real_fn) {
        errno = ENOSYS;
        return ENOSYS;
    }

    char **heap_env = NULL;
    char *preload_buf = NULL;
    char **clean_env = filter_envp(file, envp, &heap_env, &preload_buf);
    int rc = real_fn(pidfd, file, facts, attrp, argv, clean_env);
    free(heap_env);
    free(preload_buf);
    return rc;
}

int posix_spawnp(pid_t *pid,
                 const char *file,
                 const posix_spawn_file_actions_t *facts,
                 const posix_spawnattr_t *attrp,
                 char *const argv[],
                 char *const envp[])
{
    typedef int (*fn_t)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                        const posix_spawnattr_t *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "posix_spawnp");
    if (!real_fn)
        return ENOSYS;

    char **heap_env = NULL;
    char *preload_buf = NULL;
    char **clean_env = filter_envp(file, envp, &heap_env, &preload_buf);
    int rc = real_fn(pid, file, facts, attrp, argv, clean_env);
    free(heap_env);
    free(preload_buf);
    return rc;
}

int posix_spawn(pid_t *pid,
                const char *path,
                const posix_spawn_file_actions_t *facts,
                const posix_spawnattr_t *attrp,
                char *const argv[],
                char *const envp[])
{
    typedef int (*fn_t)(pid_t *, const char *, const posix_spawn_file_actions_t *,
                        const posix_spawnattr_t *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "posix_spawn");
    if (!real_fn)
        return ENOSYS;

    char **heap_env = NULL;
    char *preload_buf = NULL;
    char **clean_env = filter_envp(path, envp, &heap_env, &preload_buf);
    int rc = real_fn(pid, path, facts, attrp, argv, clean_env);
    free(heap_env);
    free(preload_buf);
    return rc;
}

int execve(const char *pathname, char *const argv[], char *const envp[])
{
    typedef int (*fn_t)(const char *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "execve");
    if (!real_fn) {
        errno = ENOSYS;
        return -1;
    }

    char **heap_env = NULL;
    char *preload_buf = NULL;
    char **clean_env = filter_envp(pathname, envp, &heap_env, &preload_buf);
    int rc = real_fn(pathname, argv, clean_env);
    int saved_errno = errno;
    free(heap_env);
    free(preload_buf);
    errno = saved_errno;
    return rc;
}

int execvpe(const char *file, char *const argv[], char *const envp[])
{
    typedef int (*fn_t)(const char *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_fn = (fn_t)resolve_next(&slot, "execvpe");
    if (!real_fn) {
        errno = ENOSYS;
        return -1;
    }

    char **heap_env = NULL;
    char *preload_buf = NULL;
    char **clean_env = filter_envp(file, envp, &heap_env, &preload_buf);
    int rc = real_fn(file, argv, clean_env);
    int saved_errno = errno;
    free(heap_env);
    free(preload_buf);
    errno = saved_errno;
    return rc;
}

int execvp(const char *file, char *const argv[])
{
    typedef int (*fn_t)(const char *, char *const[], char *const[]);
    static void *slot = NULL;
    fn_t real_execvpe = (fn_t)resolve_next(&slot, "execvpe");
    if (!real_execvpe) {
        errno = ENOSYS;
        return -1;
    }

    char **heap_env = NULL;
    char *preload_buf = NULL;
    char **clean_env = filter_envp(file, environ, &heap_env, &preload_buf);
    int rc = real_execvpe(file, argv, clean_env);
    int saved_errno = errno;
    free(heap_env);
    free(preload_buf);
    errno = saved_errno;
    return rc;
}

int execv(const char *pathname, char *const argv[])
{
    return execve(pathname, argv, environ);
}
