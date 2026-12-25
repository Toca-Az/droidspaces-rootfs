#!/bin/sh
chosen=$(printf "锁屏\n挂起\n重启\n关机\n退出桌面" | wofi --dmenu -p "电源: " --lines=5 --width=360)
case "$chosen" in
    锁屏) swaylock || true ;;
    挂起) systemctl suspend || true ;;
    重启) reboot || true ;;
    关机) poweroff || true ;;
    退出桌面)
        if [ -n "${NIRI_SOCKET:-}" ] && command -v niri >/dev/null 2>&1; then
            niri msg action quit --skip-confirmation || true
        elif [ -n "${HYPRLAND_INSTANCE_SIGNATURE:-}" ] && command -v hyprctl >/dev/null 2>&1; then
            hyprctl dispatch exit || true
        elif [ -n "${SWAYSOCK:-}" ] && command -v swaymsg >/dev/null 2>&1; then
            swaymsg exit || true
        else
            pkill -TERM -f "wayshim-session-start.sh" || true
        fi
        ;;
esac
