#!/bin/sh
CAP=$(cat /sys/class/power_supply/battery/capacity 2>/dev/null || echo 100)
STATUS=$(cat /sys/class/power_supply/battery/status 2>/dev/null || echo Discharging)
if [ "$STATUS" = "Charging" ]; then
    ICON=""
elif [ "$CAP" -ge 90 ]; then
    ICON=""
elif [ "$CAP" -ge 60 ]; then
    ICON=""
elif [ "$CAP" -ge 40 ]; then
    ICON=""
elif [ "$CAP" -ge 15 ]; then
    ICON=""
else
    ICON=""
fi
echo "$ICON $CAP%"
