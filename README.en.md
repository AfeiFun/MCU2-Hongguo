# MCU2-Hongguo

[简体中文](README.md) | [English](README.en.md)

A **native** Hongguo Drama client for Tesla Intel MCU2 head units: no Chromium, no Node.js. It uses EGL composition, FFmpeg VAAPI hardware decoding, the ALSA media path, and an embedded QuickJS protocol layer directly.

> [!WARNING]
> This is a personal experimental project, unrelated to Tesla, Hongguo Drama, or their parent companies, and is not officially certified. The project requires root access on the head unit and may affect the center display, audio, and warranty coverage. Install and debug it only while parked, at your own risk.

## Screenshots

| Immersive full screen | Player and episodes |
|---|---|
| ![Immersive full screen](assets/screenshots/fullscreen.jpg) | ![Player and episodes](assets/screenshots/player.jpg) |

![Playback controls and episode list](assets/screenshots/episodes.jpg)

## Verified environment

| Item | Version |
|---|---|
| Vehicle | 2019 Model 3 Performance |
| Head unit | Intel MCU2, Intel Atom A3950 (`x86_64`), 3 available application cores |
| Region / firmware | China region `2026.26.200.11` |
| Build environment | Ubuntu 24.04 x86_64 (Docker `--platform linux/amd64`) |

The head unit must already have root and SSH access, and `/usr/tesla/UI/assets/web-apps` must exist. This project does not provide a privilege-escalation method.

## Features

- **Native rendering**: `hongguo-shell` intercepts the Chromium placeholder process, while `hongguod` composites directly into `WebApp.tesla.hongguo` through EGL 1.5 + OpenGL ES 2. It supports 1920×1200 full screen and a 1180×1040 card layout.
- **Hardware decoding**: pure C++ MP4 demuxing + OpenSSL AES-128-CTR CENC streaming decryption, followed by FFmpeg 6 VAAPI (`/dev/dri/renderD128`) H.264 / HEVC hardware decoding and DMA-BUF zero-copy display.
- **Audio and car controls**: direct ALSA `media1` output, automatic management of the `AudiodService chromium1 cabin` route and `media1bridge` start/stop, steering-wheel scroll-wheel pause/episode switching, and D-Bus full-screen switching.
- **Embedded protocol layer**: protocol modules from the upstream native package of [jackotom/hongguo-drama](https://github.com/jackotom/hongguo-drama) are bundled into `protocol.js` and executed by QuickJS-NG inside `hongguod`.
- **Hongguo account (optional)**: the car screen displays a QR code to sign in with the Hongguo Drama mobile app. Sign-in state is stored only on the head unit at `/home/thirdparty/hongguo/state/account_session.json` (mode `0600`). After signing in, cloud data is available on the Favorites and History pages.
- **Head-unit UI**: Dear ImGui + FreeType fonts, built-in Simplified Chinese / English (one-tap switch in the top bar, persisted across restarts), favorites/history, playback speed, seeking, auto-play next episode, and LAN phone QR search (port `18788`).
- **ABI constraint**: builds force `-march=x86-64 -mtune=generic`, and the build script verifies with `objdump` that `hongguod` contains no AVX/AVX2 instructions, matching the Intel Atom MCU2.

## Quick installation (prebuilt package)

`deploy/MCU2-Hongguo/` contains a prebuilt head-unit package corresponding to this repository's source code:

```sh
# Copy the deployment package to the head unit
scp -r deploy/MCU2-Hongguo root@<head-unit-address>:/tmp/

# Install and start on the head unit
ssh root@<head-unit-address>
sh /tmp/MCU2-Hongguo/install.sh
sh /home/thirdparty/hongguo/scripts/start-hongguo.sh
```

Installation incrementally mounts the `tesla.hongguo` icon without overwriting an existing `tesla.carplay`. If you also use [MCU2-CarPlay](https://github.com/AfeiFun/MCU2-CarPlay), add the following to the end of `/home/thirdparty/carplay/scripts/start-carplay.sh`:

```sh
if [ -f /home/thirdparty/hongguo/scripts/start-hongguo.sh ]; then
    sh /home/thirdparty/hongguo/scripts/start-hongguo.sh >/tmp/start-hongguo.out 2>&1 || true
fi
```

Also have the CarPlay startup script run `mount-webapp.sh mount --no-restart` first, then Hongguo's `mount-webapp.sh mount --no-restart`, and restart QtCar once at the end.

Stop or uninstall the icon:

```sh
sh /home/thirdparty/hongguo/scripts/stop-hongguo.sh
sh /home/thirdparty/hongguo/scripts/mount-webapp.sh umount
```

## Building from source

```sh
# 1. Install protocol-bundling dependencies and generate protocol/dist/protocol.js
cd protocol
npm ci
npm run build
cd ..

# 2. Build in Ubuntu 24.04 x86_64 Docker and generate deploy/MCU2-Hongguo/
bash scripts/build-mcu2-docker.sh
```

The default build:

- builds `hongguod`, `hongguo-shell`, and the test programs;
- verifies that `hongguod` contains zero AVX/AVX2 instructions;
- generates `deploy/MCU2-Hongguo/SHA256SUMS`.

Optional live end-to-end test (downloads a real episode and performs one FFmpeg decode):

```sh
HONGGUO_LIVE_TEST=1 bash scripts/build-mcu2-docker.sh
```

## Directory layout

```text
src/                    C++ native client, MP4/CENC, VAAPI, ALSA, EGL/ImGui
protocol/               QuickJS entry point, upstream protocol module copy, and esbuild bundling script
third_party/            QuickJS-NG, Dear ImGui, stb_image, qrcodegen, nlohmann/json
webapp/tesla.hongguo/   Head-unit WebApp manifest, icon, and configuration
scripts/                Build, installation, mount, and start/stop scripts
deploy/MCU2-Hongguo/    Prebuilt package that can be copied directly to the head unit
tests/                  Protocol, MP4 decryption, and video/audio decoding verification programs
```

## Known limitations

- Targets x86_64 Intel MCU2 head units only; AMD and newer Intel MCU3 have not been verified.
- Supports only H.264 / HEVC sources that can be hardware-decoded; ByteVC2 is not supported.
- Source APIs and the Hongguo account protocol may change upstream; if they stop working, update `protocol/upstream/` and rebuild the bundle.
- Head-unit audio channels, D-Bus names, and window details depend on Tesla firmware; other firmware versions may require adjustments.
- Cover textures and complete MP4 files are cached during continuous playback; long-running memory use was measured at about 200–260 MiB.

## Security notes

- The repository contains no MFi certificates, private keys, Tailscale state, account cookies, phone numbers, or verification codes.
- Head-unit account sign-in state is stored only in the local state directory with default permissions `0600`; do not upload or commit `/home/thirdparty/hongguo/state/`.
- Running requires root access; evaluate the risk yourself and operate only while parked.

## License

This project is released under **GPL-3.0**; see [LICENSE](LICENSE). The protocol module is derived from [jackotom/hongguo-drama](https://github.com/jackotom/hongguo-drama). See [NOTICE.md](NOTICE.md) for third-party components and license information.

## Related projects

- [AfeiFun/TslaRoot](https://github.com/AfeiFun/TslaRoot): USB root, RootSSH, Tailscale remote access, and OTA blocking toolkit for Tesla Intel MCU2.
- [AfeiFun/MCU2-CarPlay](https://github.com/AfeiFun/MCU2-CarPlay): Native CarPlay and wired screen mirroring for Tesla Intel MCU2.
