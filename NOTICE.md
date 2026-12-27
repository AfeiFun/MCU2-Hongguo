# 来源与第三方许可

本项目整体以 GNU GPL v3.0 发布，见 [LICENSE](LICENSE)。

## 协议模块

`protocol/upstream/` 与由其打包生成的 `protocol.js` 衍生自：

- [jackotom/hongguo-drama](https://github.com/jackotom/hongguo-drama)（GPL-3.0）

原始协议实现中的第三方算法、签名与接口说明保留在对应源文件的版权注释中。本仓库不包含任何红果账号 Cookie、手机号、设备状态或用户数据。

## 随仓库分发的第三方组件

| 组件 | 许可证 | 位置 |
|---|---|---|
| [QuickJS-NG](https://github.com/quickjs-ng/quickjs) | MIT | `third_party/quickjs/`，许可证见 `third_party/quickjs/LICENSE` |
| [Dear ImGui](https://github.com/ocornut/imgui) | MIT | `third_party/imgui/`，许可证见 `third_party/imgui/LICENSE.txt` |
| [stb_image](https://github.com/nothings/stb) | Public Domain / MIT | `third_party/stb/stb_image.h` |
| [QR Code generator library](https://www.nayuki.io/page/qr-code-generator-library) | MIT | `third_party/qrcodegen/` |
| [nlohmann/json](https://github.com/nlohmann/json) | MIT | `third_party/nlohmann/json.hpp` |

## 构建期依赖

- `protocol/` 使用 `esbuild`（MIT）与 `buffer`（MIT）打包协议模块；`node_modules/` 不提交到仓库。
- 预编译二进制通过 Ubuntu 24.04 x86_64 工具链构建。

## 运行时系统库

车机上的 FFmpeg（libavcodec/libavutil/libswresample）、OpenSSL、ALSA、libva、Mesa/EGL/OpenGL ES、X11、FreeType、zlib 等由系统提供，不随本仓库分发，各自适用其许可证。

## 商标声明

Tesla、Model 3、红果短剧、Douyin、Android 等名称或商标归各自权利人所有。本项目为个人非官方实验项目，与 Tesla、红果短剧及其关联公司不存在任何隶属、授权或背书关系。
