#!/bin/bash
set -euo pipefail

# Distro-agnostic post-install setup for Wayshim container runtime
# (used by both Debian .deb postinst and generic .tar.gz rootfs overlays).

if [ "$(id -u)" -ne 0 ]; then
    echo "Error: must be run as root" >&2
    exit 1
fi

# 1. Mask systemd-udevd (prevent interference with Android host ueventd)
#    and user-runtime-dir@.service (prevent systemd-logind from mounting/unmounting
#    over Droidspaces' bind-mounted /run/user/1000 host socket directory).
UDEV_UNITS="systemd-udevd.service systemd-udevd-kernel.socket systemd-udevd-control.socket systemd-udev-trigger.service user-runtime-dir@.service"
mkdir -p /etc/systemd/system
for unit in $UDEV_UNITS; do
    ln -sfn /dev/null "/etc/systemd/system/${unit}"
done
if command -v systemctl >/dev/null 2>&1; then
    systemctl mask $UDEV_UNITS >/dev/null 2>&1 || true
fi

# 2. Configure hardware & network extra groups:
#    - Debian/Ubuntu: /etc/adduser.conf for future adduser calls
#    - All distros (Arch/Fedora/Debian/Ubuntu): add existing /home/* users to present groups
WAYSHIM_GROUPS=(audio video plugdev input render droidspaces-gpu android_input aid_inet aid_net_raw)

if [ -f /etc/adduser.conf ]; then
    if grep -qE '^#?ADD_EXTRA_GROUPS=' /etc/adduser.conf; then
        sed -i 's|^#\?ADD_EXTRA_GROUPS=.*|ADD_EXTRA_GROUPS=1|' /etc/adduser.conf
    else
        echo 'ADD_EXTRA_GROUPS=1' >> /etc/adduser.conf
    fi
    EXTRA_LINE="EXTRA_GROUPS=\"${WAYSHIM_GROUPS[*]}\""
    if grep -qE '^#?EXTRA_GROUPS=' /etc/adduser.conf; then
        sed -i "s|^#\?EXTRA_GROUPS=.*|${EXTRA_LINE}|" /etc/adduser.conf
    else
        echo "$EXTRA_LINE" >> /etc/adduser.conf
    fi
fi

if command -v usermod >/dev/null 2>&1; then
    EXISTING_GROUPS=()
    for grp in "${WAYSHIM_GROUPS[@]}"; do
        if getent group "$grp" >/dev/null 2>&1; then
            EXISTING_GROUPS+=("$grp")
        fi
    done
    if [ "${#EXISTING_GROUPS[@]}" -gt 0 ]; then
        GRP_CSV="$(IFS=,; echo "${EXISTING_GROUPS[*]}")"
        for home_dir in /home/*; do
            [ -d "$home_dir" ] || continue
            user_name=$(basename "$home_dir")
            if id "$user_name" >/dev/null 2>&1; then
                usermod -aG "$GRP_CSV" "$user_name" 2>/dev/null || true
            fi
        done
    fi
fi

# 3. Remove legacy wayshim-audio.sh that hardcoded XDG_RUNTIME_DIR=/run/user/1000
rm -f /etc/profile.d/wayshim-audio.sh

# 4. Enable wayshim-niri.service
mkdir -p /etc/systemd/system/multi-user.target.wants
ln -sfn /etc/systemd/system/wayshim-niri.service /etc/systemd/system/multi-user.target.wants/wayshim-niri.service

# 5. Install NTSYNC udev rule
if [ ! -f /etc/udev/rules.d/99-ntsync.rules ]; then
    mkdir -p /etc/udev/rules.d
    printf 'KERNEL=="ntsync", MODE="0666", TAG+="uaccess"\n' > /etc/udev/rules.d/99-ntsync.rules
    chmod 0644 /etc/udev/rules.d/99-ntsync.rules
fi

# 6. Ensure /usr/local/lib is indexed by ldconfig
if [ -d /etc/ld.so.conf.d ] && [ ! -f /etc/ld.so.conf.d/wayshim-local.conf ]; then
    printf '/usr/local/lib\n' > /etc/ld.so.conf.d/wayshim-local.conf
fi
if command -v ldconfig >/dev/null 2>&1; then
    ldconfig >/dev/null 2>&1 || true
fi

exit 0
