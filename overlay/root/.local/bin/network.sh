#!/bin/bash
export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin${PATH:+:$PATH}"
PIDFILE="/tmp/waybar-network.pid"
if [ -f "$PIDFILE" ]; then
    OLD_PID=$(cat "$PIDFILE" 2>/dev/null || true)
    if [ -n "$OLD_PID" ] && [ "$OLD_PID" != "$$" ]; then
        pkill -P "$OLD_PID" 2>/dev/null || true
        kill "$OLD_PID" 2>/dev/null || true
    fi
fi
echo "$$" > "$PIDFILE"
trap 'pkill -P "$$" 2>/dev/null || true; exit 0' EXIT TERM INT PIPE

emit_state() {
    local phys_dev="" vpn_dev="" ip="" icon="" text="" tooltip="Disconnected" cls="disconnected"
    while read -r line; do
        case "$line" in
            default\ *)
                local d
                d=$(printf '%s\n' "$line" | sed -n 's/.* dev \([^ ]*\).*/\1/p')
                case "$d" in
                    ""|lo|dummy0) continue ;;
                    tun*|wg*|ppp*)
                        [ -z "$vpn_dev" ] && vpn_dev="$d"
                        ;;
                    *)
                        if [ -z "$phys_dev" ]; then
                            phys_dev="$d"
                        fi
                        ;;
                esac
                ;;
        esac
    done < <(ip route show table all 2>/dev/null)

    if [ -n "$phys_dev" ]; then
        ip=$(ip -4 -o addr show dev "$phys_dev" 2>/dev/null | awk '{print $4}' | head -n 1)
        if [ -n "$ip" ]; then
            case "$phys_dev" in
                wlan*|wlp*) icon="" ;;
                eth*|en*|usb*|rndis*) icon="󰈀" ;;
                rmnet*|ccmni*) icon="󰀂" ;;
                *) icon="" ;;
            esac
            text="$icon"
            tooltip="$phys_dev ($ip)${vpn_dev:+ + $vpn_dev}"
            cls="connected"
        fi
    fi

    printf '{"text":"%s","tooltip":"%s","class":"%s"}\n' "$text" "$tooltip" "$cls"
}

last_out=""
print_if_changed() {
    local out
    out=$(emit_state)
    if [ "$out" != "$last_out" ]; then
        last_out="$out"
        printf '%s\n' "$out"
    fi
}

print_if_changed

while IFS= read -r _line; do
    while IFS= read -r -t 0 _extra; do
        IFS= read -r _extra || break
    done
    print_if_changed
done < <(exec stdbuf -oL ip monitor route link addr)
