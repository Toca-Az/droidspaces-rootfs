if [ "$(id -u)" -eq 0 ]; then
    export XDG_RUNTIME_DIR=/tmp/runtime-root
else
    export XDG_RUNTIME_DIR="/tmp/runtime-$(id -un)"
fi
if [ ! -d "$XDG_RUNTIME_DIR" ]; then
    mkdir -p "$XDG_RUNTIME_DIR" 2>/dev/null || true
    chmod 0700 "$XDG_RUNTIME_DIR" 2>/dev/null || true
fi
if [ -n "${ANLAND_HOST_RUNTIME_DIR:-}" ]; then
    _anland_host_rt="$ANLAND_HOST_RUNTIME_DIR"
elif [ -r /tmp/anland-host-runtime-dir ]; then
    _anland_host_rt=$(head -n 1 /tmp/anland-host-runtime-dir 2>/dev/null)
else
    _anland_cid=$(cat /proc/sys/kernel/hostname 2>/dev/null | tr -cd 'A-Za-z0-9._-' | cut -c1-32)
    if [ -n "$_anland_cid" ] && [ "$_anland_cid" != "localhost" ] && [ "$_anland_cid" != "default" ] && [ -d "/run/user/1000/containers/${_anland_cid}" ]; then
        _anland_host_rt="/run/user/1000/containers/${_anland_cid}"
    else
        _anland_host_rt="/run/user/1000"
    fi
    unset _anland_cid
fi
[ -n "$_anland_host_rt" ] || _anland_host_rt="/run/user/1000"
for _anland_pair in \
    "pulse:${_anland_host_rt}/pulse" \
    "pipewire-0:/tmp/pw-runtime/pipewire-0" \
    "pipewire-0-manager:/tmp/pw-runtime/pipewire-0-manager" \
    "anland-clipboard.sock:${_anland_host_rt}/anland-clipboard.sock"
do
    _anland_name="${_anland_pair%%:*}"
    _anland_target="${_anland_pair#*:}"
    if [ "$(readlink "$XDG_RUNTIME_DIR/$_anland_name" 2>/dev/null)" != "$_anland_target" ]; then
        ln -sfn "$_anland_target" "$XDG_RUNTIME_DIR/$_anland_name" 2>/dev/null || true
    fi
done
if [ "$(id -u)" -ne 0 ]; then
    _anland_w1_target="${_anland_host_rt}/wayland-1"
    if [ "$(readlink "$XDG_RUNTIME_DIR/wayland-1" 2>/dev/null)" != "$_anland_w1_target" ]; then
        ln -sfn "$_anland_w1_target" "$XDG_RUNTIME_DIR/wayland-1" 2>/dev/null || true
    fi
    unset _anland_w1_target
fi
unset _anland_pair _anland_name _anland_target
export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-1}"
if [ -S "${XDG_RUNTIME_DIR}/pulse/native" ]; then
    export PULSE_SERVER="unix:${XDG_RUNTIME_DIR}/pulse/native"
else
    export PULSE_SERVER="unix:${_anland_host_rt}/pulse/native"
fi
unset _anland_host_rt
export PIPEWIRE_RUNTIME_DIR=/tmp/pw-runtime
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-anland
export MOZ_ENABLE_WAYLAND=1
export TMPDIR=/tmp
