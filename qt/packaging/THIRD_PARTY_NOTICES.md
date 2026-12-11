# Third-party software in Room237

Room237 is licensed under AGPL-3.0-only (LICENSE). The packages also contain:

| Component | Version | License | Source |
|---|---|---|---|
| Qt (Core, Gui, Widgets, Network, Multimedia, MultimediaWidgets, Svg, Concurrent, DBus on Linux; platform, image and TLS plugins) | 6.11.3 | LGPL-3.0-only, dynamically linked and replaceable | https://download.qt.io/official_releases/qt/6.11/6.11.3/ |
| FFmpeg shared libraries and command-line tool (`ffmpeg`, `libav*`, `libsw*`) | 7.1.5 | LGPL-2.1-or-later | https://ffmpeg.org/download.html |
| dav1d (AV1/AVIF decoder linked into FFmpeg `libavcodec`) | 1.5.5 | BSD-2-Clause | https://code.videolan.org/videolan/dav1d |
| llvm-mingw runtime (libc++, libunwind) on Windows | clang 22 | Apache-2.0 WITH LLVM-exception | https://github.com/mstorsjo/llvm-mingw |
| Tabler Icons (embedded SVG paths) | 3.x | MIT | https://github.com/tabler/tabler-icons |
| Phosphor Icons (two embedded SVG paths) | via react-icons | MIT | https://github.com/phosphor-icons/homepage |
| Lottie animations rendered to WebP (`qt/app/resources/lottie`, sources in `qt/tools/lottie`) | | carried over from the Tauri version of Room237; origin not separately documented | this repository |
| SQLite (compiled into the app) | 3.51.1 | Public domain (SQLite blessing) | https://www.sqlite.org/ |
| libwebp (compiled into the app) | 1.6.0 | BSD-3-Clause | https://chromium.googlesource.com/webm/libwebp |
| Monocypher, with its optional Ed25519 (compiled into the app) | 4.0.2 | BSD-2-Clause or CC0-1.0, at the recipient's choice | https://monocypher.org/ |
| zlib (compiled into the app) | 1.3.1 | Zlib | https://zlib.net/ |
| libfido2 (compiled into the app) | 1.17.0 | BSD-2-Clause | https://developers.yubico.com/libfido2/ |
| libcbor (compiled into the app) | 0.14.0 | MIT | https://github.com/PJK/libcbor |
| OpenSSL libcrypto (compiled into the app) | 3.5.9 | Apache-2.0 | https://www.openssl-library.org/source/ |

The packages contain no font files. The interface uses the UI font installed with the operating system (San Francisco
on macOS, Segoe UI on Windows, the desktop font on Linux). The macOS DMG background is a photograph-style image
generated for this project (`qt/packaging/macos/dmg-background.md`); it contains no text besides the room number.

H.264, HEVC and other codecs can be subject to patents in some countries. Room237 only decodes files the user already has.

Qt is dynamically linked. The LGPL-covered libraries may be replaced by compatible builds; no technical restriction on replacement is added by Room237. Source and license terms are available from the Qt source distribution above. macOS bundles use an ad-hoc signature only; changing a library requires reapplying an ad-hoc signature.

The FFmpeg CLI and Qt Multimedia share the same minimal LGPL-2.1-or-later FFmpeg 7.1.5 libraries (with dav1d for AV1/AVIF decoding). Exact build flags are recorded in `ffmpeg -version`. Decoder availability and patent permissions are separate questions.

Staged Qt/FFmpeg copies use relative diagnostic source filenames in place of the vendor's absolute build-machine filenames. This is a length-preserving string map; the shipped `diagnostic-path-map.json` records offsets and before/after hashes. The map is applied before macOS ad-hoc signing. Library interfaces and loader paths are unchanged.
