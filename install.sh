#!/bin/sh
# Build and install webos-sonos-osd (com.impecabel.sonososd).
# Usage: sh install.sh <TV_IP>
set -e

TV="${1:?usage: sh install.sh <TV_IP>}"
APPID=com.impecabel.sonososd
ROOT="$(cd "$(dirname "$0")" && pwd)"
VERSION="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["version"])' "$ROOT/appinfo.json")"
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
        elif os.path.basename(path) in ("webos-sonos-osd", "90-webos-sonos-osd"):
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
if [ -f "$ROOT/apps.json" ]; then
  python3 - "$ROOT/apps.json" "$VERSION" "$APPID" "$SHA256" <<'PYEOF'
import json, sys
p, ver, appid, sha = sys.argv[1], sys.argv[2], sys.argv[3], sys.argv[4]
d = json.load(open(p))
m = d["packages"][0]["manifest"]
m["version"] = ver
m["ipkUrl"] = f"{appid}_{ver}_arm.ipk"
m["ipkHash"]["sha256"] = sha
with open(p, "w") as f:
    json.dump(d, f, indent=2)
    f.write("\n")
PYEOF
  echo "apps.json updated (version=$VERSION sha256=$SHA256)"
fi

REMOTE_IPK="/media/developer/apps/sonososd_${STAMP}.ipk"
LOCAL_BIN_SHA="$(shasum -a 256 "$ROOT/build/webos-sonos-osd" | awk '{print $1}')"
ssh "root@$TV" "rm -f /tmp/webos-sonos-osd.pid; killall webos-sonos-osd 2>/dev/null || true; sleep 1; killall -9 webos-sonos-osd 2>/dev/null || true; mkdir -p /media/developer/apps; rm -f /media/developer/apps/sonososd*.ipk"
scp "$IPK" "root@$TV:$REMOTE_IPK"

echo "=== install:"
ssh "root@$TV" "luna-send -w 30000 -n 5 -f luna://com.webos.appInstallService/dev/install '{\"id\":\"$APPID\",\"ipkUrl\":\"$REMOTE_IPK\",\"subscribe\":true}'" | grep -E 'returnValue|errorText|state' || true

echo "=== files:"
REMOTE_BIN="/media/developer/apps/usr/palm/applications/$APPID/webos-sonos-osd"
for i in 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15; do
  RSHA="$(ssh "root@$TV" "sha256sum $REMOTE_BIN 2>/dev/null | awk '{print \$1}'" || true)"
  if [ "$RSHA" = "$LOCAL_BIN_SHA" ]; then
    ssh "root@$TV" "chmod 0755 $REMOTE_BIN"
    echo "files: ok"
    break
  fi
  sleep 1
done
RSHA="$(ssh "root@$TV" "sha256sum $REMOTE_BIN 2>/dev/null | awk '{print \$1}'" || true)"
[ "$RSHA" = "$LOCAL_BIN_SHA" ] || { echo "files: MISMATCH (expected $LOCAL_BIN_SHA, got $RSHA)"; exit 1; }
if [ -f "$ROOT/scripts/90-webos-sonos-osd" ] && ssh "root@$TV" "[ -d /var/lib/webosbrew/init.d ]" 2>/dev/null; then
  scp -q "$ROOT/scripts/90-webos-sonos-osd" "root@$TV:/var/lib/webosbrew/init.d/90-webos-sonos-osd"
  ssh "root@$TV" "chmod 0755 /var/lib/webosbrew/init.d/90-webos-sonos-osd"
  echo "autostart: ok"
fi
echo "installed: ok"
