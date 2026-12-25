if [ "$(id -u)" -eq 0 ]; then
    export XDG_RUNTIME_DIR=/tmp/runtime-root
else
    export XDG_RUNTIME_DIR="/tmp/runtime-$(id -un)"
fi
if [ ! -d "$XDG_RUNTIME_DIR" ]; then
    mkdir -p "$XDG_RUNTIME_DIR" 2>/dev/null || true
    chmod 0700 "$XDG_RUNTIME_DIR" 2>/dev/null || true
fi
if [ -n "${WAYSHIM_HOST_RUNTIME_DIR:-}" ]; then
    _wayshim_host_rt="$WAYSHIM_HOST_RUNTIME_DIR"
elif [ -r /tmp/wayshim-host-runtime-dir ]; then
    _wayshim_host_rt=$(head -n 1 /tmp/wayshim-host-runtime-dir 2>/dev/null)
else
    _wayshim_cid=$(cat /proc/sys/kernel/hostname 2>/dev/null | tr -cd 'A-Za-z0-9._-' | cut -c1-32)
    if [ -n "$_wayshim_cid" ] && [ "$_wayshim_cid" != "localhost" ] && [ "$_wayshim_cid" != "default" ] && [ -d "/run/user/1000/containers/${_wayshim_cid}" ]; then
        _wayshim_host_rt="/run/user/1000/containers/${_wayshim_cid}"
    else
        _wayshim_host_rt="/run/user/1000"
    fi
    unset _wayshim_cid
fi
[ -n "$_wayshim_host_rt" ] || _wayshim_host_rt="/run/user/1000"
for _wayshim_pair in \
    "pulse:${_wayshim_host_rt}/pulse" \
    "pipewire-0:/tmp/pw-runtime/pipewire-0" \
    "pipewire-0-manager:/tmp/pw-runtime/pipewire-0-manager" \
    "wayshim-clipboard.sock:${_wayshim_host_rt}/wayshim-clipboard.sock"
do
    _wayshim_name="${_wayshim_pair%%:*}"
    _wayshim_target="${_wayshim_pair#*:}"
    if [ "$(readlink "$XDG_RUNTIME_DIR/$_wayshim_name" 2>/dev/null)" != "$_wayshim_target" ]; then
        ln -sfn "$_wayshim_target" "$XDG_RUNTIME_DIR/$_wayshim_name" 2>/dev/null || true
    fi
done
if [ "$(id -u)" -ne 0 ]; then
    _wayshim_w1_target="${_wayshim_host_rt}/wayland-1"
    if [ "$(readlink "$XDG_RUNTIME_DIR/wayland-1" 2>/dev/null)" != "$_wayshim_w1_target" ]; then
        ln -sfn "$_wayshim_w1_target" "$XDG_RUNTIME_DIR/wayland-1" 2>/dev/null || true
    fi
    unset _wayshim_w1_target
fi
unset _wayshim_pair _wayshim_name _wayshim_target
export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-1}"
if [ -S "${XDG_RUNTIME_DIR}/pulse/native" ]; then
    export PULSE_SERVER="unix:${XDG_RUNTIME_DIR}/pulse/native"
else
    export PULSE_SERVER="unix:${_wayshim_host_rt}/pulse/native"
fi
unset _wayshim_host_rt
export PIPEWIRE_RUNTIME_DIR=/tmp/pw-runtime
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-wayshim
export MOZ_ENABLE_WAYLAND=1
export TMPDIR=/tmp
