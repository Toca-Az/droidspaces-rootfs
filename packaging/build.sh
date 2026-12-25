#!/usr/bin/env bash
set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
VERSION="${WAYSHIM_VERSION:-$(git -C "$ROOT_DIR" describe --tags --always --dirty 2>/dev/null || echo "0.1.0")}"
# Sanitize version for dpkg (must start with digit, only [A-Za-z0-9.+~-])
VERSION="${VERSION#v}"
if [[ ! "$VERSION" =~ ^[0-9] ]]; then
    VERSION="0.1.0~${VERSION}"
fi
VERSION="${VERSION//_/-}"

BUILD_DIR="${ROOT_DIR}/build"
STAGE_DIR="${BUILD_DIR}/stage"
DEB_DIR="${BUILD_DIR}/deb"
OUT_DIR="${OUT_DIR:-${ROOT_DIR}/dist}"

rm -rf "$STAGE_DIR" "$DEB_DIR"
mkdir -p "$OUT_DIR"

cmake -S "$ROOT_DIR" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD_DIR" -j"$(nproc)"
ctest --test-dir "$BUILD_DIR" --output-on-failure

DESTDIR="$STAGE_DIR" cmake --install "$BUILD_DIR" --prefix /

# Ensure scripts and binaries have expected permissions and LF line endings
chmod 0755 "$STAGE_DIR"/usr/local/bin/* "$STAGE_DIR"/root/.local/bin/* "$STAGE_DIR"/usr/local/share/wayshim/scripts/*
for f in "$STAGE_DIR"/usr/local/bin/* "$STAGE_DIR"/root/.local/bin/* "$STAGE_DIR"/etc/profile.d/* "$STAGE_DIR"/etc/systemd/system/* "$STAGE_DIR"/etc/wayshim/* "$STAGE_DIR"/usr/local/share/wayshim/scripts/*; do
    if [ -f "$f" ] && head -c 2 "$f" | grep -q '^#!'; then
        sed -i 's/\r$//' "$f"
    fi
done
sed -i 's/\r$//' "$STAGE_DIR"/etc/profile.d/* "$STAGE_DIR"/etc/systemd/system/* "$STAGE_DIR"/etc/wayshim/*.conf "$STAGE_DIR"/etc/wayshim/profiles/* 2>/dev/null || true

# Verify shell/python syntax and minimal-PATH assumptions before packaging
for f in "$STAGE_DIR"/usr/local/bin/* "$STAGE_DIR"/root/.local/bin/* "$STAGE_DIR"/usr/local/share/wayshim/scripts/*; do
    [ -f "$f" ] || continue
    shebang="$(head -n 1 "$f")"
    case "$shebang" in
        *bash*) bash -n "$f" ;;
        */sh*) sh -n "$f" ;;
        *python3*) python3 -m py_compile "$f" ;;
    esac
done
env -i PATH=/usr/bin:/bin bash -c '
    export PATH="/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin"
    for cmd in id getent cut stat chmod chown ln mkdir rm sed grep pgrep; do
        command -v "$cmd" >/dev/null || { echo "Missing required tool: $cmd" >&2; exit 1; }
    done
'

# Build rootfs overlay tarball
TAR_PATH="${OUT_DIR}/wayshim-niri-runtime_${VERSION}_arm64.tar.gz"
tar -C "$STAGE_DIR" -czf "$TAR_PATH" .

# Build .deb package
mkdir -p "${DEB_DIR}/DEBIAN"
cp -a "${STAGE_DIR}/." "${DEB_DIR}/"
sed "s|@VERSION@|${VERSION}|g" "${ROOT_DIR}/packaging/debian/control.in" > "${DEB_DIR}/DEBIAN/control"
install -m 0755 "${ROOT_DIR}/packaging/debian/postinst" "${DEB_DIR}/DEBIAN/postinst"
install -m 0644 "${ROOT_DIR}/packaging/debian/conffiles" "${DEB_DIR}/DEBIAN/conffiles"

DEB_PATH="${OUT_DIR}/wayshim-niri-runtime_${VERSION}_arm64.deb"
dpkg-deb --build --root-owner-group "$DEB_DIR" "$DEB_PATH"

echo "Built:"
echo "  $TAR_PATH"
echo "  $DEB_PATH"
