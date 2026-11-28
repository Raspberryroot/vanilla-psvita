# Vanilla for PlayStation Vita

This is a port of the Vanilla client (the GUI) to the PlayStation Vita.

The Vita can't talk to the Wii U directly. Its Wi-Fi is 2.4 GHz only, and the
connection needs a modified 5 GHz link. So the Vita always connects
**via a server**: a Linux machine runs `vanilla-pipe`, which connects to the
Wii U over 5 GHz and forwards everything to the Vita over your normal network.

```
Wii U  ──5 GHz──▶  Linux PC running vanilla-pipe  ──LAN/Wi-Fi──▶  PS Vita
```

## Requirements

- A Vita (or PS TV) that can run homebrew (HENkaku/Ensō) with VitaShell
- A Linux machine with a compatible 5 GHz Wi-Fi adapter for `vanilla-pipe`
  (see the project wiki's Wireless Compatibility page), plus a *second*
  network connection to reach the Vita (Ethernet is best)

## Setup

1. Install `Vanilla.vpk` with VitaShell.
2. On the Linux machine, start the pipe in UDP mode, as root:

   ```
   sudo vanilla-pipe -udp <5ghz-wireless-interface>
   ```

3. On the Vita, open Vanilla, go to the connection settings, choose
   **Via Server** and enter the Linux machine's IP address.
4. Sync with the Wii U as usual (Wii U: *TV Remote / Gamepad settings → Pair*),
   then connect.

## Controls

The Vita is missing some GamePad buttons, so they're mapped like this:

| GamePad         | Vita                                   |
|-----------------|----------------------------------------|
| Touch screen    | Front touch screen                     |
| ZL / ZR         | Rear touchpad (top 10 %, adjustable in Settings), left / right |
| − (minus)       | SELECT (tap)                           |
| + (plus)        | START                                  |
| HOME            | SELECT + Triangle                      |
| TV              | SELECT + Square                        |
| L3 / R3         | SELECT + L / SELECT + R                |
| Gyro / accel    | Vita motion sensors                    |
| Vanilla menu    | SELECT + START                         |

In Settings, **Swap L/R and ZL/ZR** turns the shoulder buttons into ZL/ZR and the rear touchpad into L/R (handy for games that use ZL/ZR a lot).

While a stream is running, the PS button, its quick menu and the power-off menu are blocked, as in the Vita's own PS4 Remote Play (leaving the app mid-stream can freeze the stream). Disconnect through the Vanilla menu (SELECT + START) to use them again, or allow them in Settings (**PS Button in Game**).

On a PS TV with a DualShock, L2/R2/L3/R3 work directly.

## Tips

- Keep the Vita close to the router. Its 2.4 GHz Wi-Fi is the weakest link.
- If video stutters, look for a Wi-Fi power-saving option in the Vita's
  Power Save settings and turn it off.
- The config file is in `ux0:data/Vanilla`. Normal builds write no log; for
  troubleshooting, build with `-DVITA_DEBUG_LOG=ON` to get
  `ux0:data/Vanilla/vanilla.log` with statistics and a latency trace.
- Video is decoded the way the Vita's own PS4 Remote Play does it
  (asynchronous decoding, low-delay mode), so frames are shown as soon as
  they're decoded.
- Video is decoded by the Vita's hardware H.264 decoder. If it fails to
  start, Vanilla falls back to software decoding, which will be slow.

## Building

You need [VitaSDK](https://vitasdk.org). Build the dependencies (SDL2,
SDL2_ttf, SDL2_image, freetype, libxml2, FFmpeg, zlib) into the SDK first:

```
export VITASDK=/usr/local/vitasdk
vita/build-deps.sh /tmp/vita-deps
```

Then build Vanilla:

```
cmake -S . -B build-vita -DCMAKE_TOOLCHAIN_FILE=$VITASDK/share/vita.toolchain.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build-vita
```

The result is `build-vita/gui/Vanilla.vpk`.
