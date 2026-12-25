#!/bin/bash
set -u

exec 9>/tmp/wayshim-session-supervisor.lock
if ! flock -n 9; then
    exit 0
fi

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TMPDIR=/tmp
export SHELL=/bin/bash
export XDG_RUNTIME_DIR=/tmp/runtime-root
export PIPEWIRE_RUNTIME_DIR=/tmp/pw-runtime
export WAYLAND_DISPLAY=wayland-1
export MESA_LOADER_DRIVER_OVERRIDE=kgsl
export FD_KGSL_ENABLE_DMABUF=1
export WINE_NTSYNC=1
export PROTON_USE_NTSYNC=1
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-wayshim

if [ -f /etc/wayshim/compositor.conf ]; then
    # shellcheck source=/dev/null
    . /etc/wayshim/compositor.conf
fi

if [ -z "${WAYSHIM_CONTAINER_ID:-}" ]; then
    _raw_host=$(cat /proc/sys/kernel/hostname 2>/dev/null || uname -n 2>/dev/null || echo "")
    WAYSHIM_CONTAINER_ID=$(printf '%s' "$_raw_host" | tr -cd 'A-Za-z0-9._-' | cut -c1-32)
    unset _raw_host
fi

if [ -z "${WAYSHIM_HOST_RUNTIME_DIR:-}" ]; then
    if [ "${WAYSHIM_SOCKET_ISOLATION:-1}" != "0" ] && \
       [ -n "$WAYSHIM_CONTAINER_ID" ] && \
       [ "$WAYSHIM_CONTAINER_ID" != "localhost" ] && \
       [ "$WAYSHIM_CONTAINER_ID" != "default" ]; then
        WAYSHIM_HOST_RUNTIME_DIR="/run/user/1000/containers/${WAYSHIM_CONTAINER_ID}"
    else
        WAYSHIM_HOST_RUNTIME_DIR="/run/user/1000"
    fi
fi
export WAYSHIM_CONTAINER_ID
export WAYSHIM_HOST_RUNTIME_DIR
export PULSE_SERVER="unix:${WAYSHIM_HOST_RUNTIME_DIR}/pulse/native"

if [ "${WAYSHIM_HOST_RUNTIME_DIR}" != "/run/user/1000" ]; then
    mkdir -p -m 0777 /run/user/1000/containers "${WAYSHIM_HOST_RUNTIME_DIR}" 2>/dev/null || true
    chmod 0777 /run/user/1000/containers "${WAYSHIM_HOST_RUNTIME_DIR}" 2>/dev/null || true
fi
printf '%s\n' "${WAYSHIM_HOST_RUNTIME_DIR}" > /tmp/wayshim-host-runtime-dir 2>/dev/null || true

WAYSHIM_COMPOSITOR="${WAYSHIM_COMPOSITOR:-niri}"

if [ -f "/etc/wayshim/profiles/${WAYSHIM_COMPOSITOR}.conf" ]; then
    # shellcheck source=/dev/null
    . "/etc/wayshim/profiles/${WAYSHIM_COMPOSITOR}.conf"
fi

# Re-source compositor.conf so user overrides take precedence over profile defaults.
if [ -f /etc/wayshim/compositor.conf ]; then
    # shellcheck source=/dev/null
    . /etc/wayshim/compositor.conf
fi

COMP_BIN="${WAYSHIM_COMPOSITOR_BIN:-}"
COMP_ARGS="${WAYSHIM_COMPOSITOR_ARGS:-}"
COMP_ENV="${WAYSHIM_COMPOSITOR_ENV:-}"
COMP_PRELOAD="${WAYSHIM_COMPOSITOR_PRELOAD:-/usr/local/lib/libwayshim_dmabuf_preload.so}"
COMP_DESKTOP="${WAYSHIM_XDG_CURRENT_DESKTOP:-wayland}"
COMP_LOG="${WAYSHIM_COMPOSITOR_LOG:-/tmp/compositor.log}"
NEED_XSAT="${WAYSHIM_NEED_XWAYLAND_SATELLITE:-0}"
COMP_XAUTH_GLOB="${WAYSHIM_XAUTH_GLOB:-}"

export XDG_CURRENT_DESKTOP="$COMP_DESKTOP"

COMP_PID=""
XSAT_PID=""
WATCH_PID=""
XHOST_WATCH_PID=""
CLIP_WATCH_PID=""
PORTAL_INIT_PID=""
STOP_REQUESTED=0

tune_perf_pid() {
    local pid="$1"
    [ -n "$pid" ] || return 0
    if command -v renice >/dev/null 2>&1; then
        renice -n -5 -p "$pid" >/dev/null 2>&1 || true
    fi
}

terminate_pid() {
    local pid="$1"
    [ -n "$pid" ] || return 0
    kill -0 "$pid" 2>/dev/null || return 0
    kill -TERM -- "-$pid" 2>/dev/null || kill -TERM "$pid" 2>/dev/null || true
    wait "$pid" 2>/dev/null || true
}

cleanup() {
    STOP_REQUESTED=1
    terminate_pid "$WATCH_PID"
    terminate_pid "$XHOST_WATCH_PID"
    terminate_pid "$CLIP_WATCH_PID"
    terminate_pid "$PORTAL_INIT_PID"
    terminate_pid "$XSAT_PID"
    terminate_pid "$COMP_PID"
    exit 0
}
trap cleanup TERM INT

setup_user_runtime_dir() {
    local user_name="$1"
    local uid_val="$2"
    local gid_val="$3"
    local rdir="/tmp/runtime-${user_name}"
    mkdir -p "$rdir"
    chmod 0700 "$rdir" 2>/dev/null || true
    chown "${uid_val}:${gid_val}" "$rdir" 2>/dev/null || true
    if [ "$user_name" = "root" ]; then
        ln -sfn "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-0" "${rdir}/wayland-0"
        ln -sfn "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-0.alloc" "${rdir}/wayland-0.alloc"
    else
        ln -sfn "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-1" "${rdir}/wayland-1"
    fi
    ln -sfn "${WAYSHIM_HOST_RUNTIME_DIR}/pulse" "${rdir}/pulse"
    ln -sfn /tmp/pw-runtime/pipewire-0 "${rdir}/pipewire-0"
    ln -sfn /tmp/pw-runtime/pipewire-0-manager "${rdir}/pipewire-0-manager"
    ln -sfn "${WAYSHIM_HOST_RUNTIME_DIR}/wayshim-clipboard.sock" "${rdir}/wayshim-clipboard.sock"
}

sync_runtime_permissions() {
    chmod 0755 /tmp/pw-runtime 2>/dev/null || true
    chmod 0777 "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-1" /tmp/.X11-unix/X0 /tmp/pw-runtime/pipewire-0* 2>/dev/null || true
    if command -v xhost >/dev/null 2>&1 && [ -S /tmp/.X11-unix/X0 ]; then
        DISPLAY=:0 xhost +local: >/dev/null 2>&1 || true
    fi
}

ensure_session_services() {
    if [ ! -S /tmp/dbus-wayshim ]; then
        /usr/bin/dbus-daemon --session --fork --address=unix:path=/tmp/dbus-wayshim || true
    fi
    mkdir -p -m 0755 /tmp/pw-runtime "${WAYSHIM_HOST_RUNTIME_DIR}/pulse"
    chmod 0755 /tmp/pw-runtime "${WAYSHIM_HOST_RUNTIME_DIR}/pulse" 2>/dev/null || true
    setup_user_runtime_dir root 0 0
    local home_dir user_name user_uid user_gid
    for home_dir in /home/*; do
        [ -d "$home_dir" ] || continue
        user_name=$(basename "$home_dir")
        if user_uid=$(id -u "$user_name" 2>/dev/null) && user_gid=$(id -g "$user_name" 2>/dev/null); then
            setup_user_runtime_dir "$user_name" "$user_uid" "$user_gid"
        fi
    done
    if ! pgrep -x pipewire >/dev/null 2>&1; then
        /usr/bin/pipewire </dev/null >/tmp/pipewire.log 2>&1 9>&- &
        /usr/local/bin/wayshim-sock-watch wait /tmp/pw-runtime pipewire-0 >/dev/null 2>&1 || true
        /usr/bin/wireplumber </dev/null >/tmp/wireplumber.log 2>&1 9>&- &
        /usr/bin/pw-metadata -n settings 0 clock.force-quantum 512 >/dev/null 2>&1 || true
    fi
    if ! pgrep -x pipewire-pulse >/dev/null 2>&1; then
        XDG_RUNTIME_DIR="${WAYSHIM_HOST_RUNTIME_DIR}" /usr/bin/pipewire-pulse </dev/null >/tmp/pipewire-pulse.log 2>&1 9>&- &
    fi
    sync_runtime_permissions
    if ! pgrep -f "^/usr/local/bin/wayshim-wayland-bridge" >/dev/null 2>&1; then
        /usr/local/bin/wayshim-wayland-bridge --runtime-dir "${WAYSHIM_HOST_RUNTIME_DIR}" </dev/null >/tmp/wayshim-bridge.log 2>&1 9>&- &
    fi
    if [ -x /usr/local/bin/wayshim-input-udev-sync ] && ! pgrep -f "^/usr/local/bin/wayshim-input-udev-sync" >/dev/null 2>&1; then
        /usr/local/bin/wayshim-input-udev-sync </dev/null >/tmp/wayshim-udev-sync.log 2>&1 9>&- &
    fi
    if command -v wpctl >/dev/null 2>&1; then
        (
            local wp_out spk_id mic_id
            wp_out=$(wpctl status 2>/dev/null || true)
            spk_id=$(printf '%s\n' "$wp_out" | sed -n 's/.*[^0-9]\([0-9][0-9]*\)\.\s*Wayshim remote speaker.*/\1/p' | head -n 1)
            mic_id=$(printf '%s\n' "$wp_out" | sed -n 's/.*[^0-9]\([0-9][0-9]*\)\.\s*Wayshim remote microphone.*/\1/p' | head -n 1)
            [ -n "$spk_id" ] && wpctl set-mute "$spk_id" 0 >/dev/null 2>&1 || true
            [ -n "$mic_id" ] && wpctl set-default "$mic_id" >/dev/null 2>&1 || true
        ) </dev/null >/dev/null 2>&1 9>&- &
    fi
}

build_preload_list() {
    local raw="$1" out="" item
    IFS=':' read -r -a _items <<< "$raw"
    for item in "${_items[@]}"; do
        [ -n "$item" ] || continue
        if [ -f "$item" ]; then
            out="${out:+${out}:}${item}"
        fi
    done
    printf '%s' "$out"
}

wait_for_socket() {
    /usr/local/bin/wayshim-sock-watch "$@" </dev/null 9>&- &
    WATCH_PID=$!
    local rc=0
    wait "$WATCH_PID" || rc=$?
    WATCH_PID=""
    return "$rc"
}

resolve_xauth() {
    local _f
    if [ -n "$COMP_XAUTH_GLOB" ]; then
        # shellcheck disable=SC2086
        for _f in $(ls -1t $COMP_XAUTH_GLOB 2>/dev/null); do
            if [ -f "$_f" ]; then
                printf '%s' "$_f"
                return 0
            fi
        done
    fi
    if [ -f /root/.Xauthority ]; then
        printf '%s' "/root/.Xauthority"
        return 0
    fi
    return 1
}

grant_xhost() {
    [ -S /tmp/.X11-unix/X0 ] || return 0
    chmod 0777 /tmp/.X11-unix/X0 2>/dev/null || true
    command -v xhost >/dev/null 2>&1 || return 0
    local _xauth=""
    _xauth=$(resolve_xauth || true)
    if env ${XAUTHORITY:+XAUTHORITY="$XAUTHORITY"} ${_xauth:+XAUTHORITY="$_xauth"} DISPLAY=:0 xhost +local: >/dev/null 2>&1; then
        local _hdir _uname
        for _hdir in /home/*; do
            [ -d "$_hdir" ] || continue
            _uname=$(basename "$_hdir")
            id "$_uname" >/dev/null 2>&1 && env ${_xauth:+XAUTHORITY="$_xauth"} DISPLAY=:0 xhost "+SI:localuser:${_uname}" >/dev/null 2>&1 || true
        done
    fi
}

start_clipboard_bridge() {
    [ -S "${WAYSHIM_HOST_RUNTIME_DIR}/wayshim-clipboard.sock" ] || return 0
    if [ -z "$CLIP_PID" ] || ! kill -0 "$CLIP_PID" 2>/dev/null; then
        local _xauth=""
        _xauth=$(resolve_xauth || true)
        env XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-1 DISPLAY="${DISPLAY:-:0}" \
            ${_xauth:+XAUTHORITY="$_xauth"} \
            WAYSHIM_CLIPBOARD_SOCKET="${WAYSHIM_HOST_RUNTIME_DIR}/wayshim-clipboard.sock" \
            /usr/local/bin/wayshim-clipboard-bridge </dev/null >/tmp/wayshim-clip.log 2>&1 9>&- &
        CLIP_PID=$!
    fi
}

RAPID_FAILS=0

while [ "$STOP_REQUESTED" -eq 0 ]; do
    if ! wait_for_socket wait "${WAYSHIM_HOST_RUNTIME_DIR}" wayland-0; then
        [ "$STOP_REQUESTED" -eq 1 ] && exit 0
        sleep 0.5
        continue
    fi

    ensure_session_services
    mkdir -p -m 1777 /tmp/.X11-unix 2>/dev/null || true

    if [ -z "$COMP_BIN" ] || [ ! -x "$COMP_BIN" ]; then
        echo "wayshim-session-start: compositor binary not found: ${COMP_BIN:-<empty>} (profile=${WAYSHIM_COMPOSITOR})" >"$COMP_LOG"
        sleep 2
        continue
    fi

    SOCK_INO=$(stat -c %i "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-0" 2>/dev/null || echo "")
    START_TS=$(date +%s)

    ACTIVE_PRELOAD=$(build_preload_list "$COMP_PRELOAD")
    LAUNCH_ENV=(XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-0 "WAYSHIM_ALLOC_SOCK=${WAYSHIM_HOST_RUNTIME_DIR}/wayland-0.alloc")
    if [ -n "$ACTIVE_PRELOAD" ]; then
        LAUNCH_ENV+=(WAYSHIM_PRELOAD_ONCE=1 "LD_PRELOAD=${ACTIVE_PRELOAD}")
    fi
    if [ -n "$COMP_ENV" ]; then
        for kv in $COMP_ENV; do
            LAUNCH_ENV+=("$kv")
        done
    fi

    rm -f /tmp/runtime-root/wayland-1 /tmp/runtime-root/wayland-1.lock
    # shellcheck disable=SC2086
    [ -n "$COMP_XAUTH_GLOB" ] && rm -f $COMP_XAUTH_GLOB
    # shellcheck disable=SC2086
    setsid env "${LAUNCH_ENV[@]}" "$COMP_BIN" $COMP_ARGS >"$COMP_LOG" 2>&1 9>&- &
    COMP_PID=$!
    tune_perf_pid "$COMP_PID"

    PROXY_PID=$(pgrep -f "^/usr/local/bin/wayshim-wayland-proxy" 2>/dev/null | head -n 1 || true)
    CLIP_PID=$(pgrep -f "^/usr/local/bin/wayshim-clipboard-bridge" 2>/dev/null | head -n 1 || true)
    pkill -f "^/usr/(libexec|lib)/xdg-desktop-portal$" 2>/dev/null || true
    pkill -f "^/usr/(libexec|lib)/xdg-desktop-portal-gtk" 2>/dev/null || true
    PORTAL_BIN=""
    PORTAL_GTK_BIN=""
    for _p in /usr/libexec/xdg-desktop-portal /usr/lib/xdg-desktop-portal; do
        if [ -x "$_p" ]; then PORTAL_BIN="$_p"; break; fi
    done
    for _p in /usr/libexec/xdg-desktop-portal-gtk /usr/lib/xdg-desktop-portal-gtk; do
        if [ -x "$_p" ]; then PORTAL_GTK_BIN="$_p"; break; fi
    done
    PORTAL_INIT_PID=""
    XSAT_PID=""
    XHOST_WATCH_PID=""
    CLIP_WATCH_PID=""

    if wait_for_socket wait /tmp/runtime-root wayland-1 --pid "$COMP_PID"; then
        if [ "${WAYSHIM_WAYLAND_PROXY:-1}" = "1" ] && [ -x /usr/local/bin/wayshim-wayland-proxy ] && \
           { [ -z "$PROXY_PID" ] || ! kill -0 "$PROXY_PID" 2>/dev/null; }; then
            rm -f "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-1" "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-proxy"
            /usr/local/bin/wayshim-wayland-proxy --runtime-dir "${WAYSHIM_HOST_RUNTIME_DIR}" --upstream /tmp/runtime-root/wayland-1 --listen "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-1" </dev/null >/tmp/wayshim-proxy.log 2>&1 9>&- &
            PROXY_PID=$!
            wait_for_socket wait "${WAYSHIM_HOST_RUNTIME_DIR}" wayland-1 --pid "$PROXY_PID" || true
            ln -sfn "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-1" "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-proxy"
            tune_perf_pid "$PROXY_PID"
        elif [ "${WAYSHIM_WAYLAND_PROXY:-1}" != "1" ]; then
            chmod 0755 /tmp/runtime-root 2>/dev/null || true
            chmod 0777 /tmp/runtime-root/wayland-1 2>/dev/null || true
            ln -sfn /tmp/runtime-root/wayland-1 "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-1"
            ln -sfn /tmp/runtime-root/wayland-1 "${WAYSHIM_HOST_RUNTIME_DIR}/wayland-proxy"
        fi
        if [ "$NEED_XSAT" = "1" ] && [ -x /usr/local/bin/xwayland-satellite ] && \
           { [ -z "$XSAT_PID" ] || ! kill -0 "$XSAT_PID" 2>/dev/null; }; then
            XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-1 /usr/local/bin/xwayland-satellite </dev/null >/tmp/xwayland-satellite.log 2>&1 9>&- &
            XSAT_PID=$!
        fi
        if [ -S "${WAYSHIM_HOST_RUNTIME_DIR}/wayshim-clipboard.sock" ]; then
            start_clipboard_bridge
        elif [ -z "$CLIP_PID" ] || ! kill -0 "$CLIP_PID" 2>/dev/null; then
            (
                if /usr/local/bin/wayshim-sock-watch wait "${WAYSHIM_HOST_RUNTIME_DIR}" wayshim-clipboard.sock --pid "$COMP_PID" >/dev/null 2>&1; then
                    start_clipboard_bridge
                fi
            ) </dev/null >/dev/null 2>&1 9>&- &
            CLIP_WATCH_PID=$!
        fi
        if [ -n "$PORTAL_BIN" ]; then
            (
                if [ -n "$PORTAL_GTK_BIN" ]; then
                    if command -v dbus-update-activation-environment >/dev/null 2>&1; then
                        XDG_RUNTIME_DIR=/tmp/runtime-root dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR PIPEWIRE_RUNTIME_DIR XDG_CURRENT_DESKTOP >/dev/null 2>&1 || true
                    fi
                    XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-1 \
                        "$PORTAL_GTK_BIN" </dev/null >/tmp/xdg-portal-gtk.log 2>&1 9>&- &
                    if command -v gdbus >/dev/null 2>&1; then
                        gdbus wait --session --timeout=5 org.freedesktop.impl.portal.desktop.gtk >/dev/null 2>&1 || true
                    fi
                fi
                if command -v dbus-update-activation-environment >/dev/null 2>&1; then
                    XDG_RUNTIME_DIR=/tmp/runtime-root dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR PIPEWIRE_RUNTIME_DIR XDG_CURRENT_DESKTOP >/dev/null 2>&1 || true
                fi
                XDG_RUNTIME_DIR=/tmp/runtime-root "$PORTAL_BIN" </dev/null >/tmp/xdg-portal.log 2>&1 9>&- &
                if command -v gdbus >/dev/null 2>&1; then
                    gdbus call --session --dest org.freedesktop.impl.portal.PermissionStore \
                        --object-path /org/freedesktop/impl/portal/PermissionStore \
                        --method org.freedesktop.impl.portal.PermissionStore.SetPermission \
                        devices true camera "" "['yes']" </dev/null >/dev/null 2>&1 || true
                fi
            ) </dev/null >/dev/null 2>&1 9>&- &
            PORTAL_INIT_PID=$!
        fi
        sync_runtime_permissions
        if [ -S /tmp/.X11-unix/X0 ]; then
            grant_xhost
            start_clipboard_bridge
        else
            (
                if /usr/local/bin/wayshim-sock-watch wait /tmp/.X11-unix X0 --pid "$COMP_PID" >/dev/null 2>&1; then
                    grant_xhost
                    start_clipboard_bridge
                fi
            ) </dev/null >/dev/null 2>&1 9>&- &
            XHOST_WATCH_PID=$!
        fi

        WATCH_RC=0
        wait_for_socket session "${WAYSHIM_HOST_RUNTIME_DIR}" wayland-0 "$SOCK_INO" "$COMP_PID" || WATCH_RC=$?
        if [ "$WATCH_RC" -eq 10 ]; then
            terminate_pid "$COMP_PID"
        fi
    fi

    terminate_pid "$XHOST_WATCH_PID"
    terminate_pid "$CLIP_WATCH_PID"
    terminate_pid "$PORTAL_INIT_PID"
    terminate_pid "$XSAT_PID"
    wait "$COMP_PID" 2>/dev/null || true
    COMP_PID=""

    END_TS=$(date +%s)
    if [ $((END_TS - START_TS)) -lt 2 ]; then
        RAPID_FAILS=$((RAPID_FAILS + 1))
    else
        RAPID_FAILS=0
    fi

    if [ "$RAPID_FAILS" -ge 5 ]; then
        sleep 1
    else
        sleep 0.1
    fi
done
