# Vanilla for PlayStation Vita

Play Wii U games on your **PS Vita** (or PS TV) as if it were the Wii U GamePad.

This is an unofficial port of [Vanilla](https://github.com/vanilla-wiiu/vanilla), the open-source Wii U GamePad client, to the PlayStation Vita.

**[⬇ Download the latest release](https://github.com/Raspberryroot/vanilla-psvita/releases/latest)**

## How it works

The Vita can't talk to the Wii U directly: its Wi-Fi is 2.4 GHz only, and the GamePad connection needs a special 5 GHz link. So a Linux machine (for example a Steam Deck) runs `vanilla-pipe`, which connects to the Wii U and forwards everything to the Vita over your normal network.

```
Wii U  ──5 GHz──▶  Linux machine running vanilla-pipe  ──LAN/Wi-Fi──▶  PS Vita
```

The Vita works with the **normal, unmodified** `vanilla-pipe` from the [official Vanilla releases](https://github.com/vanilla-wiiu/vanilla/releases).

## Features

- **Low latency**: video is decoded by the Vita's hardware H.264 decoder the same way the Vita's own PS4 Remote Play does it (asynchronous, low-delay mode). In testing (Mario Kart 8 time trials, Steam Deck on Ethernet as the server) the Vita showed the same time as the TV.
- Front touch screen as the GamePad touch screen
- Motion controls (gyroscope and accelerometer)
- Microphone
- Sound
- Not supported: the GamePad camera (Vanilla doesn't support it on any platform)

## What you need

- A PS Vita or PS TV that can run homebrew (HENkaku/Ensō) with VitaShell
- A Wii U
- A Linux machine with a [compatible 5 GHz Wi-Fi adapter](https://github.com/vanilla-wiiu/vanilla/wiki/Wireless-Compatibility) to run `vanilla-pipe`, plus a second network connection to reach the Vita (Ethernet is best). A Steam Deck works well.

## Setup

1. Install `Vanilla.vpk` with VitaShell.
2. On the Linux machine, start the pipe in UDP mode, as root:

   ```
   sudo vanilla-pipe -udp <5ghz-wireless-interface>
   ```

3. On the Vita, open Vanilla, go to the connection settings, choose **Via Server** and enter the Linux machine's IP address.
4. Sync with the Wii U as usual (on the Wii U: *TV Remote / Gamepad settings → Pair*), then connect.

## Controls

The Vita is missing some GamePad buttons, so they're mapped like this:

| GamePad         | Vita                                                           |
|-----------------|----------------------------------------------------------------|
| Touch screen    | Front touch screen                                             |
| ZL / ZR         | Rear touchpad, left / right half (top 10 %, adjustable in Settings) |
| − (minus)       | SELECT (tap)                                                   |
| + (plus)        | START                                                          |
| HOME            | SELECT + Triangle                                              |
| TV              | SELECT + Square                                                |
| L3 / R3         | SELECT + L / SELECT + R                                        |
| Gyro / accel    | Vita motion sensors                                            |
| Vanilla menu    | SELECT + START                                                 |

In Settings, **Swap L/R and ZL/ZR** turns the shoulder buttons into ZL/ZR and the rear touchpad into L/R (handy for games that use ZL/ZR a lot).

While a stream is running, the PS button, its quick menu and the power-off menu are blocked, as in the Vita's own PS4 Remote Play (leaving the app mid-stream can freeze the stream). Disconnect through the Vanilla menu (SELECT + START) to use them again, or allow them in Settings (**PS Button in Game**).

On a PS TV with a DualShock, L2/R2/L3/R3 work directly.

## Tips

- Keep the Vita close to the router. Its 2.4 GHz Wi-Fi is the weakest link.
- Connect the Linux machine to the router by cable if you can.
- If the rear touchpad triggers ZL/ZR by accident, lower the active area in Settings (or turn it off).
- Want to see the picture on the Linux machine too? [vanilla-watch](https://github.com/Raspberryroot/vanilla_watch) shows what the Vita gets in a window.

## Building

See [`vita/README.md`](vita/README.md). In short: install [VitaSDK](https://vitasdk.org), build the dependencies with `vita/build-deps.sh`, then build with CMake using the VitaSDK toolchain file. The result is `Vanilla.vpk`.

## Credits

- **Vanilla** is made by the [Vanilla developers](https://github.com/vanilla-wiiu/vanilla). All credit for the Wii U GamePad client goes to them.
- **The Vita port** was written by Claude (Anthropic's AI assistant). Raspberryroot tested it on real hardware and reported the problems; he did not write the code.

## License

GNU General Public License v2, like Vanilla itself. See [LICENSE](LICENSE).
