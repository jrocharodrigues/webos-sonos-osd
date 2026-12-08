#!/bin/sh
# Build and install webos-sonos-osd (com.impecabel.sonososd).
# Usage: sh install.sh <TV_IP>
set -e

TV="${1:?usage: sh install.sh <TV_IP>}"
APPID=com.impecabel.sonososd
VERSION=1.0.0
ROOT="$(cd "$(dirname "$0")" && pwd)"
SDK="${WEBOS_SDK:-$(cd "$ROOT/.." && pwd)/webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot}"
TOOLCHAIN="$SDK/share/buildroot/toolchainfile.cmake"
WORK="$ROOT/.build"
STAMP="$(date +%s)"
IPK="$ROOT/${APPID}_${VERSION}_arm.ipk"

[ -f "$TOOLCHAIN" ] || { echo "webOS SDK toolchain not found at $TOOLCHAIN (set WEBOS_SDK)"; exit 1; }

export PATH="/opt/homebrew/bin:$PATH"
cmake -B "$ROOT/build" -S "$ROOT" -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN" >/dev/null
cmake --build "$ROOT/build" -j4

rm -rf "$WORK"
mkdir -p "$WORK/usr/palm/applications/$APPID" "$WORK/control"
cp "$ROOT/build/webos-sonos-osd" "$WORK/usr/palm/applications/$APPID/webos-sonos-osd"
cp "$ROOT/appinfo.json" "$WORK/usr/palm/applications/$APPID/appinfo.json"
cp "$ROOT/icon.png" "$WORK/usr/palm/applications/$APPID/icon.png"
cp "$ROOT/largeIcon.png" "$WORK/usr/palm/applications/$APPID/largeIcon.png"
cp "$ROOT/scripts/90-webos-sonos-osd" "$WORK/usr/palm/applications/$APPID/90-webos-sonos-osd"
find "$WORK" -name '._*' -delete
export COPYFILE_DISABLE=1

cat > "$WORK/control/control" <<EOF
Package: $APPID
Version: $VERSION
Section: misc
Priority: optional
Architecture: arm
Installed-Size: 128
Maintainer: N/A <nobody@example.com>
Description: Native Wayland Sonos volume OSD (with eARC fallback) for webOS
webOS-Package-Format-Version: 2
webOS-Packager-Version: x.y.x
EOF

python3 - "$WORK" "$IPK" <<'PYEOF'
import io, os, sys, tarfile
work, ipk = sys.argv[1], sys.argv[2]

def build(tarname, entries):
    buf = io.BytesIO()
    tf = tarfile.open(fileobj=buf, mode="w:gz", format=tarfile.USTAR_FORMAT)
    for path, arcname in entries:
        ti = tf.gettarinfo(path, arcname=arcname)
        ti.uid = 1001
        ti.gid = 1001
        ti.uname = ""
        ti.gname = ""
        ti.mtime = 1795560088
        if ti.isdir():
            ti.mode = 0o777
        elif os.path.basename(path) == "webos-sonos-osd":
            ti.mode = 0o755
        else:
            ti.mode = 0o644
        data = open(path, "rb").read() if ti.isfile() else None
        tf.addfile(ti, io.BytesIO(data) if data is not None else None)
    tf.close()
    open(os.path.join(work, tarname), "wb").write(buf.getvalue())

build("control.tar.gz", [(os.path.join(work, "control", "control"), "control")])
entries = []
for dirpath, _dirnames, filenames in os.walk(os.path.join(work, "usr")):
    entries.append((dirpath, os.path.relpath(dirpath, work)))
    for fn in filenames:
        entries.append((os.path.join(dirpath, fn),
                        os.path.relpath(os.path.join(dirpath, fn), work)))
build("data.tar.gz", entries)

open(os.path.join(work, "debian-binary"), "w").write("2.0\n")
members = ["debian-binary", "control.tar.gz", "data.tar.gz"]

def entry(name, data):
    hdr = name.ljust(16)[:16] + "1795560088".ljust(12) + "0".ljust(6) + "0".ljust(6) \
        + "100644".ljust(8) + str(len(data)).ljust(10) + "`\n"
    return hdr.encode() + data + (b"\n" if len(data) % 2 else b"")

out = b"!<arch>\n"
for m in members:
    with open(os.path.join(work, m), "rb") as f:
        out += entry(m, f.read())
open(ipk, "wb").write(out)
print("ipk built:", os.path.basename(ipk), os.path.getsize(ipk))
PYEOF

SHA256="$(shasum -a 256 "$IPK" | awk '{print $1}')"
cat > "$ROOT/${APPID}.manifest.json" <<EOF
{
  "id": "$APPID",
  "version": "$VERSION",
  "type": "native",
  "title": "Sonos OSD",
  "appDescription": "Native Wayland Sonos volume OSD (with eARC fallback) for webOS.",
  "iconUri": "https://raw.githubusercontent.com/jrocharodrigues/webos-sonos-osd/main/largeIcon.png",
  "sourceUrl": "https://github.com/jrocharodrigues/webos-sonos-osd",
  "ipkUrl": "com.impecabel.sonososd_${VERSION}_arm.ipk",
  "ipkHash": {
    "sha256": "$SHA256"
  },
  "rootRequired": true
}
EOF
echo "manifest built: ${APPID}.manifest.json (sha256=$SHA256)"

REMOTE_IPK="/media/developer/apps/sonososd_${STAMP}.ipk"
ssh "root@$TV" "killall -9 webos-sonos-osd 2>/dev/null || true; mkdir -p /media/developer/apps; rm -f /media/developer/apps/sonososd*.ipk"
scp "$IPK" "root@$TV:$REMOTE_IPK"

echo "=== install:"
ssh "root@$TV" "luna-send -w 30 -n 3 -f luna://com.webos.appInstallService/dev/install '{\"id\":\"$APPID\",\"ipkUrl\":\"$REMOTE_IPK\",\"subscribe\":true}'" | grep -E 'returnValue|errorText|state' || true

echo "=== files:"
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
  if ssh "root@$TV" "ls /media/developer/apps/usr/palm/applications/$APPID/webos-sonos-osd >/dev/null 2>&1"; then
    ssh "root@$TV" "chmod 0755 /media/developer/apps/usr/palm/applications/$APPID/webos-sonos-osd"
    echo "files: ok"
    break
  fi
  sleep 1
done
ssh "root@$TV" "ls /media/developer/apps/usr/palm/applications/$APPID/webos-sonos-osd >/dev/null 2>&1" || { echo "files: MISSING"; exit 1; }
if [ -f "$ROOT/scripts/90-webos-sonos-osd" ] && ssh "root@$TV" "[ -d /var/lib/webosbrew/init.d ]" 2>/dev/null; then
  scp -q "$ROOT/scripts/90-webos-sonos-osd" "root@$TV:/var/lib/webosbrew/init.d/90-webos-sonos-osd"
  ssh "root@$TV" "chmod 0755 /var/lib/webosbrew/init.d/90-webos-sonos-osd"
  echo "autostart: ok"
fi
echo "installed: ok"
