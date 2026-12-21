#!/bin/sh
export PATH="/usr/local/bin:/usr/bin:/bin${PATH:+:$PATH}"
if command -v quickshell >/dev/null 2>&1 && [ -f "$HOME/.config/quickshell/shell.qml" ]; then
    quickshell ipc call launcher toggle
elif [ -x /usr/local/bin/anland-launcher ]; then
    exec /usr/local/bin/anland-launcher
else
    pkill -x wofi >/dev/null 2>&1 || exec wofi --show drun
fi
