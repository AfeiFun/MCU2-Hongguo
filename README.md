# MCU2-Hongguo

在 Tesla Intel MCU2 车机上**原生运行**的红果短剧客户端：零 Chromium、零 Node.js，直接使用 EGL 合成、FFmpeg VAAPI 硬件解码、ALSA 媒体通道和嵌入式 QuickJS 协议层。

> [!WARNING]
> 这是个人实验项目，与 Tesla、红果短剧及其母公司无关，未经任何官方认证。项目需要车机 root 权限，可能影响中控、音频和保修；请只在停车时安装和调试，风险自负。

## 实机画面

| 沉浸式全屏 | 播放页与分集 |
|---|---|
| ![沉浸式全屏](assets/screenshots/fullscreen.jpg) | ![播放页与分集](assets/screenshots/player.jpg) |

![播放控制与分集列表](assets/screenshots/episodes.jpg)

## 已验证环境

| 项目 | 版本 |
|---|---|
| 车型 | 2019 Model 3 Performance |
| 车机 | Intel MCU2，Intel Atom A3950（`x86_64`），3 个可用应用核 |
| 区域 / 固件 | 中国区 `2026.26.200.11` |
| 编译环境 | Ubuntu 24.04 x86_64（Docker `--platform linux/amd64`） |

必须在车机上已有 root 与 SSH 能力，并存在 `/usr/tesla/UI/assets/web-apps`。本项目不提供提权方法。

## 特点

- **原生渲染**：`hongguo-shell` 拦截 Chromium 占位进程，`hongguod` 通过 EGL 1.5 + OpenGL ES 2 直接合成到 `WebApp.tesla.hongguo`，支持 1920×1200 全屏与 1180×1040 卡片模式。
- **硬件解码**：纯 C++ MP4 解封装 + OpenSSL AES-128-CTR CENC 流式解密 → FFmpeg 6 VAAPI（`/dev/dri/renderD128`）H.264 / HEVC 硬解，DMA-BUF 零拷贝上屏。
- **音频与车控**：ALSA `media1` 直出，自动管理 `AudiodService chromium1 cabin` 路由与 `media1bridge` 上下线；支持方向盘滚轮暂停/切集、D-Bus 全屏切换。
- **内嵌协议层**：协议模块由 [jackotom/hongguo-drama](https://github.com/jackotom/hongguo-drama) 的上游原生模块打包成 `protocol.js`，由 QuickJS-NG 在 `hongguod` 内执行。
- **红果账号（可选）**：车屏显示二维码，使用手机红果短剧 App 扫码登录；登录态只保存在车机 `/home/thirdparty/hongguo/state/account_session.json`（权限 `0600`）。登录后可在「收藏」「历史」页查看红果云端数据。
- **车载界面**：Dear ImGui + FreeType 字体、内置简体中文 / English（顶栏一键切换并持久化）、收藏/历史、倍速、拖动进度、自动连播、局域网手机扫码搜剧（端口 `18788`）。
- **ABI 约束**：强制 `-march=x86-64 -mtune=generic`，构建脚本会用 `objdump` 校验 `hongguod` 无 AVX/AVX2 指令，适配 Intel Atom MCU2。

## 快速安装（使用预编译包）

`deploy/MCU2-Hongguo/` 已包含本仓库源码对应的预编译上车包：

```sh
# 把部署包传到车机
scp -r deploy/MCU2-Hongguo root@<车机地址>:/tmp/

# 车机上安装并启动
ssh root@<车机地址>
sh /tmp/MCU2-Hongguo/install.sh
sh /home/thirdparty/hongguo/scripts/start-hongguo.sh
```

安装后会增量挂载 `tesla.hongguo` 图标，不覆盖已有的 `tesla.carplay`。如果你同时使用 [MCU2-CarPlay](https://github.com/AfeiFun/MCU2-CarPlay)，可在 `/home/thirdparty/carplay/scripts/start-carplay.sh` 末尾加入：

```sh
if [ -f /home/thirdparty/hongguo/scripts/start-hongguo.sh ]; then
    sh /home/thirdparty/hongguo/scripts/start-hongguo.sh >/tmp/start-hongguo.out 2>&1 || true
fi
```

并且让 CarPlay 启动脚本先执行 `mount-webapp.sh mount --no-restart`，再执行红果的 `mount-webapp.sh mount --no-restart`，最后统一重启一次 QtCar。

停止/卸载图标：

```sh
sh /home/thirdparty/hongguo/scripts/stop-hongguo.sh
sh /home/thirdparty/hongguo/scripts/mount-webapp.sh umount
```

## 从源码构建

```sh
# 1. 安装协议打包依赖并生成 protocol/dist/protocol.js
cd protocol
npm ci
npm run build
cd ..

# 2. 使用 Ubuntu 24.04 x86_64 Docker 编译并生成 deploy/MCU2-Hongguo/
bash scripts/build-mcu2-docker.sh
```

默认构建会：

- 编译 `hongguod`、`hongguo-shell` 与测试程序；
- 校验 `hongguod` 中 AVX/AVX2 指令数为 0；
- 生成 `deploy/MCU2-Hongguo/SHA256SUMS`。

可选实网端到端测试（会下载真实单集并做一次 FFmpeg 解码）：

```sh
HONGGUO_LIVE_TEST=1 bash scripts/build-mcu2-docker.sh
```

## 目录结构

```text
src/                    C++ 原生客户端、MP4/CENC、VAAPI、ALSA、EGL/ImGui
protocol/               QuickJS 入口、上游协议模块副本与 esbuild 打包脚本
third_party/            QuickJS-NG、Dear ImGui、stb_image、qrcodegen、nlohmann/json
webapp/tesla.hongguo/   车机 WebApp 清单、图标与配置
scripts/                构建、安装、挂载与启停脚本
deploy/MCU2-Hongguo/    可直接传到车机的预编译包
tests/                  协议、MP4 解密与视频/音频解码验证程序
```

## 已知限制

- 仅面向 x86_64 Intel MCU2 车机，未验证 AMD 或较新的 Intel MCU3。
- 只支持 H.264 / HEVC 可硬解片源；ByteVC2 不支持。
- 片源接口和红果账号协议可能随上游变化，失效时需更新 `protocol/upstream/` 并重新打包。
- 车机音频通道、D-Bus 名称和窗口细节依赖 Tesla 固件；不同固件版本可能需要调整。
- 连续播放后会缓存封面纹理与完整 MP4，实测长期运行内存约 200–260 MiB。

## 安全提示

- 仓库不包含 MFi 证书、私钥、Tailscale 状态、账号 Cookie、手机号或验证码。
- 车机账号登录态只保存在车机本地状态目录，默认权限 `0600`；不要把 `/home/thirdparty/hongguo/state/` 上传或提交。
- 运行时需要 root 权限；请自行评估风险，并仅在停车时操作。

## 开源协议

本项目整体以 **GPL-3.0** 发布，见 [LICENSE](LICENSE)。协议模块衍生自 [jackotom/hongguo-drama](https://github.com/jackotom/hongguo-drama)，第三方组件和许可证说明见 [NOTICE.md](NOTICE.md)。

## 相关项目

- [AfeiFun/TslaRoot](https://github.com/AfeiFun/TslaRoot)：Tesla Intel MCU2 的 U 盘 Root、RootSSH、Tailscale 远程入口与 OTA 拦截工具集。
- [AfeiFun/MCU2-CarPlay](https://github.com/AfeiFun/MCU2-CarPlay)：Tesla Intel MCU2 原生 CarPlay 与有线屏幕镜像。

## English summary

Native Hongguo Drama client for Tesla Intel MCU2 head units. It runs without Chromium or Node.js, using EGL 1.5 compositing, FFmpeg VAAPI hardware decoding (H.264/HEVC), ALSA audio, and an embedded QuickJS runtime for the protocol bundle. The built-in UI supports Simplified Chinese and English, switchable from the top bar and saved across restarts. A prebuilt package is available under `deploy/MCU2-Hongguo/`. Root access is required; this is an unofficial experimental project released under GPL-3.0. For USB root, RootSSH, Tailscale, and OTA tooling, see [AfeiFun/TslaRoot](https://github.com/AfeiFun/TslaRoot); for native CarPlay and wired mirroring, see [AfeiFun/MCU2-CarPlay](https://github.com/AfeiFun/MCU2-CarPlay).
