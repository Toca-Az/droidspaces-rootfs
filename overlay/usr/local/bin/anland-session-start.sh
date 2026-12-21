#!/bin/bash
set -u

exec 9>/tmp/anland-session-supervisor.lock
if ! flock -n 9; then
    exit 0
fi

export PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export HOME=/root
export TMPDIR=/tmp
export SHELL=/bin/bash
export XDG_RUNTIME_DIR=/tmp/runtime-root
export PIPEWIRE_RUNTIME_DIR=/tmp/pw-runtime
export ANLAND_HOST_RUNTIME_DIR="${ANLAND_HOST_RUNTIME_DIR:-/run/user/1000}"
export PULSE_SERVER="unix:${ANLAND_HOST_RUNTIME_DIR}/pulse/native"
export WAYLAND_DISPLAY=wayland-1
export MESA_LOADER_DRIVER_OVERRIDE=kgsl
export FD_KGSL_ENABLE_DMABUF=1
export WINE_NTSYNC=1
export PROTON_USE_NTSYNC=1
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-anland

if [ -f /etc/anland/compositor.conf ]; then
    # shellcheck source=/dev/null
    . /etc/anland/compositor.conf
fi

ANLAND_COMPOSITOR="${ANLAND_COMPOSITOR:-niri}"

resolve_compositor_profile() {
    case "$ANLAND_COMPOSITOR" in
        niri)
            DEFAULT_BIN="/usr/local/bin/niri"
            [ -x "$DEFAULT_BIN" ] || DEFAULT_BIN="$(command -v niri 2>/dev/null || echo /usr/local/bin/niri)"
            DEFAULT_ARGS=""
            DEFAULT_ENV="FD_MESA_DEBUG=sysmem"
            DEFAULT_PRELOAD="/usr/local/lib/libanland_niri_env_isolate.so:/usr/local/lib/libanland_dmabuf_preload.so"
            DEFAULT_DESKTOP="gtk"
            DEFAULT_LOG="/tmp/niri.log"
            DEFAULT_XSAT="0"
            ;;
        kde)
            DEFAULT_BIN="$(command -v kwin_wayland 2>/dev/null || echo /usr/bin/kwin_wayland)"
            DEFAULT_ARGS="--socket wayland-1 --wayland-display wayland-0 --xwayland --exit-with-session=/usr/bin/plasmashell"
            DEFAULT_ENV="QT_QPA_PLATFORM=wayland QT_QPA_PLATFORMTHEME=kde KDE_FULL_SESSION=true KDE_SESSION_VERSION=6 KWIN_COMPOSE=O2ES KWIN_FORCE_SW_CURSOR=1"
            DEFAULT_PRELOAD="/usr/local/lib/libanland_dmabuf_preload.so"
            DEFAULT_DESKTOP="KDE"
            DEFAULT_LOG="/tmp/kwin.log"
            DEFAULT_XSAT="0"
            ;;
        hyprland)
            DEFAULT_BIN="$(command -v Hyprland 2>/dev/null || command -v start-hyprland 2>/dev/null || echo /usr/bin/Hyprland)"
            DEFAULT_ARGS=""
            DEFAULT_ENV="FD_MESA_DEBUG=sysmem"
            DEFAULT_PRELOAD="/usr/local/lib/libanland_niri_env_isolate.so:/usr/local/lib/libanland_dmabuf_preload.so"
            DEFAULT_DESKTOP="Hyprland"
            DEFAULT_LOG="/tmp/hyprland.log"
            DEFAULT_XSAT="0"
            ;;
        sway)
            DEFAULT_BIN="$(command -v sway 2>/dev/null || echo /usr/bin/sway)"
            DEFAULT_ARGS=""
            DEFAULT_ENV="WLR_RENDERER=gles2"
            DEFAULT_PRELOAD="/usr/local/lib/libanland_dmabuf_preload.so"
            DEFAULT_DESKTOP="sway"
            DEFAULT_LOG="/tmp/sway.log"
            DEFAULT_XSAT="0"
            ;;
        labwc)
            DEFAULT_BIN="$(command -v labwc 2>/dev/null || echo /usr/bin/labwc)"
            DEFAULT_ARGS=""
            DEFAULT_ENV="WLR_RENDERER=gles2"
            DEFAULT_PRELOAD="/usr/local/lib/libanland_dmabuf_preload.so"
            DEFAULT_DESKTOP="wlroots"
            DEFAULT_LOG="/tmp/labwc.log"
            DEFAULT_XSAT="0"
            ;;
        custom|*)
            DEFAULT_BIN=""
            DEFAULT_ARGS=""
            DEFAULT_ENV=""
            DEFAULT_PRELOAD="/usr/local/lib/libanland_dmabuf_preload.so"
            DEFAULT_DESKTOP="wayland"
            DEFAULT_LOG="/tmp/compositor.log"
            DEFAULT_XSAT="0"
            ;;
    esac

    COMP_BIN="${ANLAND_COMPOSITOR_BIN:-$DEFAULT_BIN}"
    COMP_ARGS="${ANLAND_COMPOSITOR_ARGS:-$DEFAULT_ARGS}"
    COMP_ENV="${ANLAND_COMPOSITOR_ENV:-$DEFAULT_ENV}"
    COMP_PRELOAD="${ANLAND_COMPOSITOR_PRELOAD:-$DEFAULT_PRELOAD}"
    COMP_DESKTOP="${ANLAND_XDG_CURRENT_DESKTOP:-$DEFAULT_DESKTOP}"
    COMP_LOG="${ANLAND_COMPOSITOR_LOG:-$DEFAULT_LOG}"
    NEED_XSAT="${ANLAND_NEED_XWAYLAND_SATELLITE:-$DEFAULT_XSAT}"
}

resolve_compositor_profile
export XDG_CURRENT_DESKTOP="$COMP_DESKTOP"

COMP_PID=""
XSAT_PID=""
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
        ln -sfn "${ANLAND_HOST_RUNTIME_DIR}/wayland-0" "${rdir}/wayland-0"
        ln -sfn "${ANLAND_HOST_RUNTIME_DIR}/wayland-0.alloc" "${rdir}/wayland-0.alloc"
    else
        ln -sfn "${ANLAND_HOST_RUNTIME_DIR}/wayland-1" "${rdir}/wayland-1"
    fi
    ln -sfn "${ANLAND_HOST_RUNTIME_DIR}/pulse" "${rdir}/pulse"
    ln -sfn /tmp/pw-runtime/pipewire-0 "${rdir}/pipewire-0"
    ln -sfn /tmp/pw-runtime/pipewire-0-manager "${rdir}/pipewire-0-manager"
    ln -sfn "${ANLAND_HOST_RUNTIME_DIR}/anland-clipboard.sock" "${rdir}/anland-clipboard.sock"
}

sync_runtime_permissions() {
    chmod 0755 /tmp/pw-runtime 2>/dev/null || true
    chmod 0777 "${ANLAND_HOST_RUNTIME_DIR}/wayland-1" /tmp/.X11-unix/X0 /tmp/pw-runtime/pipewire-0* 2>/dev/null || true
    if command -v xhost >/dev/null 2>&1 && [ -S /tmp/.X11-unix/X0 ]; then
        DISPLAY=:0 xhost +local: >/dev/null 2>&1 || true
    fi
}

ensure_session_services() {
    if [ ! -S /tmp/dbus-anland ]; then
        /usr/bin/dbus-daemon --session --fork --address=unix:path=/tmp/dbus-anland || true
    fi
    mkdir -p -m 0755 /tmp/pw-runtime "${ANLAND_HOST_RUNTIME_DIR}/pulse"
    chmod 0755 /tmp/pw-runtime "${ANLAND_HOST_RUNTIME_DIR}/pulse" 2>/dev/null || true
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
        sleep 0.2
        /usr/bin/wireplumber </dev/null >/tmp/wireplumber.log 2>&1 9>&- &
        sleep 0.2
        /usr/bin/pw-metadata -n settings 0 clock.force-quantum 512 >/dev/null 2>&1 || true
    fi
    if ! pgrep -x pipewire-pulse >/dev/null 2>&1; then
        XDG_RUNTIME_DIR="${ANLAND_HOST_RUNTIME_DIR}" /usr/bin/pipewire-pulse </dev/null >/tmp/pipewire-pulse.log 2>&1 9>&- &
        sleep 0.2
    fi
    sync_runtime_permissions
    if ! pgrep -f "^/usr/local/bin/anland-wayland-bridge" >/dev/null 2>&1; then
        /usr/local/bin/anland-wayland-bridge --runtime-dir "${ANLAND_HOST_RUNTIME_DIR}" </dev/null >/tmp/anland-bridge.log 2>&1 9>&- &
    fi
    if [ -x /usr/local/bin/anland-input-udev-sync ] && ! pgrep -f "^/usr/local/bin/anland-input-udev-sync" >/dev/null 2>&1; then
        /usr/local/bin/anland-input-udev-sync </dev/null >/tmp/anland-udev-sync.log 2>&1 9>&- &
    fi
    if command -v wpctl >/dev/null 2>&1; then
        local spk_id mic_id
        spk_id=$(wpctl status 2>/dev/null | sed -n 's/.*[^0-9]\([0-9][0-9]*\)\.\s*Anland remote speaker.*/\1/p' | head -n 1)
        mic_id=$(wpctl status 2>/dev/null | sed -n 's/.*[^0-9]\([0-9][0-9]*\)\.\s*Anland remote microphone.*/\1/p' | head -n 1)
        [ -n "$spk_id" ] && wpctl set-mute "$spk_id" 0 >/dev/null 2>&1 || true
        [ -n "$mic_id" ] && wpctl set-default "$mic_id" >/dev/null 2>&1 || true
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

RAPID_FAILS=0

while [ "$STOP_REQUESTED" -eq 0 ]; do
    while [ ! -S "${ANLAND_HOST_RUNTIME_DIR}/wayland-0" ]; do
        [ "$STOP_REQUESTED" -eq 1 ] && exit 0
        sleep 0.2
    done

    ensure_session_services

    if [ -z "$COMP_BIN" ] || [ ! -x "$COMP_BIN" ]; then
        echo "anland-session-start: compositor binary not found: ${COMP_BIN:-<empty>} (profile=${ANLAND_COMPOSITOR})" >"$COMP_LOG"
        sleep 2
        continue
    fi

    SOCK_INO=$(stat -c %i "${ANLAND_HOST_RUNTIME_DIR}/wayland-0" 2>/dev/null || echo "")
    START_TS=$(date +%s)

    ACTIVE_PRELOAD=$(build_preload_list "$COMP_PRELOAD")
    LAUNCH_ENV=(XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-0 "ANLAND_ALLOC_SOCK=${ANLAND_HOST_RUNTIME_DIR}/wayland-0.alloc")
    if [ -n "$ACTIVE_PRELOAD" ]; then
        LAUNCH_ENV+=(ANLAND_PRELOAD_ONCE=1 "LD_PRELOAD=${ACTIVE_PRELOAD}")
    fi
    if [ -n "$COMP_ENV" ]; then
        for kv in $COMP_ENV; do
            LAUNCH_ENV+=("$kv")
        done
    fi

    rm -f /tmp/runtime-root/wayland-1 /tmp/runtime-root/wayland-1.lock
    # shellcheck disable=SC2086
    setsid env "${LAUNCH_ENV[@]}" "$COMP_BIN" $COMP_ARGS >"$COMP_LOG" 2>&1 9>&- &
    COMP_PID=$!
    tune_perf_pid "$COMP_PID"

    PROXY_PID=$(pgrep -f "^/usr/local/bin/anland-wayland-proxy" 2>/dev/null | head -n 1 || true)
    CLIP_PID=$(pgrep -f "^/usr/local/bin/anland-clipboard-bridge" 2>/dev/null | head -n 1 || true)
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
    PORTAL_GTK_PID=""
    PORTAL_PID=""
    XSAT_PID=""
    XHOST_DONE=0
    LAST_XWL_PID=""
    PERMS_SYNCED=0

    while kill -0 "$COMP_PID" 2>/dev/null; do
        if [ -S /tmp/runtime-root/wayland-1 ]; then
            if [ -x /usr/local/bin/anland-wayland-proxy ] && \
               { [ -z "$PROXY_PID" ] || ! kill -0 "$PROXY_PID" 2>/dev/null; }; then
                rm -f "${ANLAND_HOST_RUNTIME_DIR}/wayland-1" "${ANLAND_HOST_RUNTIME_DIR}/wayland-proxy"
                /usr/local/bin/anland-wayland-proxy --runtime-dir "${ANLAND_HOST_RUNTIME_DIR}" --upstream /tmp/runtime-root/wayland-1 --listen "${ANLAND_HOST_RUNTIME_DIR}/wayland-1" </dev/null >/tmp/anland-proxy.log 2>&1 9>&- &
                PROXY_PID=$!
                for _i in $(seq 1 10); do
                    [ -S "${ANLAND_HOST_RUNTIME_DIR}/wayland-1" ] && break
                    sleep 0.05
                done
                ln -sfn "${ANLAND_HOST_RUNTIME_DIR}/wayland-1" "${ANLAND_HOST_RUNTIME_DIR}/wayland-proxy"
                tune_perf_pid "$PROXY_PID"
                XHOST_DONE=0
    LAST_XWL_PID=""
    PERMS_SYNCED=0
            fi
            if [ "$NEED_XSAT" = "1" ] && [ -x /usr/local/bin/xwayland-satellite ] && \
               { [ -z "$XSAT_PID" ] || ! kill -0 "$XSAT_PID" 2>/dev/null; }; then
                XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-1 /usr/local/bin/xwayland-satellite </dev/null >/tmp/xwayland-satellite.log 2>&1 9>&- &
                XSAT_PID=$!
            fi
            if [ -S "${ANLAND_HOST_RUNTIME_DIR}/anland-clipboard.sock" ] && \
               { [ -z "$CLIP_PID" ] || ! kill -0 "$CLIP_PID" 2>/dev/null; }; then
                XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-1 "ANLAND_CLIPBOARD_SOCKET=${ANLAND_HOST_RUNTIME_DIR}/anland-clipboard.sock" \
                    /usr/local/bin/anland-clipboard-bridge </dev/null >/tmp/anland-clip.log 2>&1 9>&- &
                CLIP_PID=$!
            fi
            if [ -n "$PORTAL_BIN" ]; then
                if [ -n "$PORTAL_GTK_BIN" ] && \
                   { [ -z "$PORTAL_GTK_PID" ] || ! kill -0 "$PORTAL_GTK_PID" 2>/dev/null; }; then
                    if [ -n "$PORTAL_PID" ] && kill -0 "$PORTAL_PID" 2>/dev/null; then
                        kill "$PORTAL_PID" 2>/dev/null || true
                        wait "$PORTAL_PID" 2>/dev/null || true
                        PORTAL_PID=""
                    fi
                    if command -v dbus-update-activation-environment >/dev/null 2>&1; then
                        XDG_RUNTIME_DIR=/tmp/runtime-root dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR PIPEWIRE_RUNTIME_DIR XDG_CURRENT_DESKTOP >/dev/null 2>&1 || true
                    fi
                    XDG_RUNTIME_DIR=/tmp/runtime-root WAYLAND_DISPLAY=wayland-1 \
                        "$PORTAL_GTK_BIN" </dev/null >/tmp/xdg-portal-gtk.log 2>&1 9>&- &
                    PORTAL_GTK_PID=$!
                    PORTAL_READY=0
                    for _i in $(seq 1 25); do
                        if dbus-send --session --print-reply --dest=org.freedesktop.DBus \
                            /org/freedesktop/DBus org.freedesktop.DBus.NameHasOwner \
                            string:org.freedesktop.impl.portal.desktop.gtk 2>/dev/null | grep -q "boolean true"; then
                            PORTAL_READY=1
                            break
                        fi
                        sleep 0.2
                    done
                    [ "$PORTAL_READY" -eq 1 ] || sleep 0.5
                fi
                if [ -z "$PORTAL_PID" ] || ! kill -0 "$PORTAL_PID" 2>/dev/null; then
                    if command -v dbus-update-activation-environment >/dev/null 2>&1; then
                        XDG_RUNTIME_DIR=/tmp/runtime-root dbus-update-activation-environment WAYLAND_DISPLAY XDG_RUNTIME_DIR PIPEWIRE_RUNTIME_DIR XDG_CURRENT_DESKTOP >/dev/null 2>&1 || true
                    fi
                    XDG_RUNTIME_DIR=/tmp/runtime-root "$PORTAL_BIN" </dev/null >/tmp/xdg-portal.log 2>&1 9>&- &
                    PORTAL_PID=$!
                fi
            fi
            if [ "$PERMS_SYNCED" -eq 0 ]; then
                sync_runtime_permissions
                PERMS_SYNCED=1
            fi
            CUR_XWL_PID=$(pgrep -x Xwayland 2>/dev/null | head -n 1 || true)
            if [ -n "$CUR_XWL_PID" ] && [ "$CUR_XWL_PID" != "$LAST_XWL_PID" ]; then
                XHOST_DONE=0
                LAST_XWL_PID="$CUR_XWL_PID"
            fi
            if [ "$XHOST_DONE" -eq 0 ] && [ -S /tmp/.X11-unix/X0 ] && command -v xhost >/dev/null 2>&1; then
                if DISPLAY=:0 xhost +local: >/dev/null 2>&1; then
                    for _hdir in /home/*; do
                        [ -d "$_hdir" ] || continue
                        _uname=$(basename "$_hdir")
                        id "$_uname" >/dev/null 2>&1 && DISPLAY=:0 xhost "+SI:localuser:${_uname}" >/dev/null 2>&1 || true
                    done
                    XHOST_DONE=1
                fi
            fi
        fi
        sleep 2
        CUR_INO=$(stat -c %i "${ANLAND_HOST_RUNTIME_DIR}/wayland-0" 2>/dev/null || echo "")
        if [ -z "$CUR_INO" ] || [ "$CUR_INO" != "$SOCK_INO" ]; then
            terminate_pid "$COMP_PID"
            break
        fi
    done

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
