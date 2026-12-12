# webos-sonos-osd

Native C++11 Wayland + Luna Service 2 Sonos volume OSD (with eARC fallback) for rooted LG webOS TVs (`com.impecabel.sonososd`).

![Preview](assets/preview.png)

## Features
- **Sonos UPnP/GENA volume tracking (0 ms wake, zero jumps)**: Auto-discovers Sonos soundbars over SSDP (`ZonePlayer:1`), subscribes to `RenderingControl/Event` GENA push notifications, and opens `/dev/input/event*` read-only to wake the overlay in 0 ms and trigger 35 ms `GetVolume` polling while volume keys are pressed. All remote keys pass straight through to webOS untouched.
- **Automatic fallbacks**:
  - **TV Speaker / Bluetooth / Optical**: Passes all volume/mute keys through unchanged and stays hidden.
  - **Non-Sonos eARC or Sonos offline/unreachable**: Automatically drops back to HDMI-CEC pass-through + `/var/log/cecmessages` (`RX507A`) + `com.webos.service.eim/getArcVolume` after 2 consecutive UPnP failures, and retries SSDP in the background.
- **Translucent native-style OSD**: 60 Hz Wayland SHM renderer with tabular centered digits, unmapped when hidden, and three built-in styles (`--style f` circular progress ring [default], `--style a` vertical slider, `--style c` `+/-` pill). Mute delegates to webOS's native mute UI.

## Install via webOS Homebrew Channel (Custom Repository)

1. Open **Homebrew Channel** on your rooted LG TV.
2. Go to **Settings** → **Repositories** → **Add Repository** and enter:
   ```
   https://raw.githubusercontent.com/jrocharodrigues/webos-sonos-osd/main/apps.json
   ```
3. Go back to the **Apps** list, select **Sonos OSD**, and install it.
4. Launch **Sonos OSD** once — it automatically installs `/var/lib/webosbrew/init.d/90-webos-sonos-osd` via Homebrew Channel and starts the background daemon (no SSH needed).

## Build & Install from Source (rooted webOS TV)
Requires the webOS ARM Buildroot SDK (`WEBOS_SDK` or `../webos-sdk/arm-webos-linux-gnueabi_sdk-buildroot`).

```sh
sh install.sh <TV_IP>
scp scripts/90-webos-sonos-osd root@<TV_IP>:/var/lib/webosbrew/init.d/90-webos-sonos-osd
ssh root@<TV_IP> 'chmod +x /var/lib/webosbrew/init.d/90-webos-sonos-osd && /var/lib/webosbrew/init.d/90-webos-sonos-osd'
```

## Optional: Hide LG's Native Volume Overlay & Enable 1-Point Steps (`inputhook`)

On webOS 11+ (Flutter SystemUI), LG's built-in volume bar (`+/-`) cannot be disabled via settings, and Sonos steps by 2 per click over HDMI-CEC. If you have **LG Input Hook** (`org.webosbrew.inputhook`) installed, remap Volume Up (`115`), Volume Down (`114`), and Mute (`113`) to unused keycodes `1197`, `1198`, and `1199` in `/home/root/.config/lginputhook/keybinds.json`:

```json
{
  "115": { "action": "replace", "keycode": 1197 },
  "114": { "action": "replace", "keycode": 1198 },
  "113": { "action": "replace", "keycode": 1199 }
}
```

`webos-sonos-osd` listens for `1197`/`1198`/`1199` directly on evdev (including hold-to-repeat), controls Sonos in **1-point** steps via UPnP, hides LG's native volume bar completely, and falls back to `com.webos.service.audio` whenever Sonos eARC is not active.

## Compatibility & Testing

- **Tested hardware**: Tested only on **Sonos Beam (Gen 2)** over eARC on LG webOS.
- **Other Sonos soundbars**: Uses Sonos's standard UPnP `ZonePlayer:1` / `RenderingControl:1` (`GetVolume`, `SetVolume`, `SetMute`, and GENA eventing on port `1400`) and matches `Beam`, `Arc` (including `Arc Ultra`), `Ray`, `Playbar`, and `Playbase` in `device_description.xml`. Because all Sonos home theater soundbars use the same UPnP `RenderingControl` protocol, it should work with other Sonos soundbars as well, though they have not been directly tested yet.
- **Non-Sonos eARC devices**: Automatically falls back to HDMI-CEC pass-through + `/var/log/cecmessages` / `getArcVolume`.

## Inspiration

Inspired by [Webos-EARC-Volume-Overlay](https://github.com/Nikolay1243/Webos-EARC-Volume-Overlay) by Nikolay1243.

## Disclaimer

This is an independent, unofficial open-source project and is not affiliated with, endorsed by, or sponsored by Sonos, Inc., LG Electronics, Inc., or the webOSbrew project. All trademarks belong to their respective owners.
