if [ "$(id -u)" -eq 0 ]; then
    export XDG_RUNTIME_DIR=/tmp/runtime-root
else
    export XDG_RUNTIME_DIR="/tmp/runtime-$(id -un)"
fi
if [ ! -d "$XDG_RUNTIME_DIR" ]; then
    mkdir -p "$XDG_RUNTIME_DIR" 2>/dev/null || true
    chmod 0700 "$XDG_RUNTIME_DIR" 2>/dev/null || true
fi
for _anland_pair in \
    "wayland-1:/run/user/1000/wayland-1" \
    "pulse:/run/user/1000/pulse" \
    "pipewire-0:/tmp/pw-runtime/pipewire-0" \
    "pipewire-0-manager:/tmp/pw-runtime/pipewire-0-manager" \
    "anland-clipboard.sock:/run/user/1000/anland-clipboard.sock"
do
    _anland_name="${_anland_pair%%:*}"
    _anland_target="${_anland_pair#*:}"
    if [ ! -L "$XDG_RUNTIME_DIR/$_anland_name" ]; then
        ln -sfn "$_anland_target" "$XDG_RUNTIME_DIR/$_anland_name" 2>/dev/null || true
    fi
done
unset _anland_pair _anland_name _anland_target
export WAYLAND_DISPLAY="${WAYLAND_DISPLAY:-wayland-1}"
export PULSE_SERVER=unix:/run/user/1000/pulse/native
export PIPEWIRE_RUNTIME_DIR=/tmp/pw-runtime
export DBUS_SESSION_BUS_ADDRESS=unix:path=/tmp/dbus-anland
export MOZ_ENABLE_WAYLAND=1
export TMPDIR=/tmp
