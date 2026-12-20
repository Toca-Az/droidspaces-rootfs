#!/bin/sh
if command -v quickshell >/dev/null 2>&1 && [ -f "$HOME/.config/quickshell/shell.qml" ]; then
    quickshell ipc call launcher toggle
else
    pkill -x wofi >/dev/null 2>&1 || exec wofi --show drun
fi
