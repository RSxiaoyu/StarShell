# Third-Party Notices

StarShell 本身以 [MIT License](LICENSE) 发布。本文件汇总随 StarShell 一起分发或在构建时
链接/打包的第三方组件、其版权归属与许可条款。仓库根目录另附 GPL-2.0 全文（`COPYING`）
与 LGPL-2.1 全文（`COPYING.LIB`）。

## 组件清单

| 组件 | 位置 / 产物 | 许可 | 版权归属 |
| --- | --- | --- | --- |
| ghostty / libghostty-vt | `native/vendor/ghostty`（git submodule，静态链接进 `libterm_bridge.so`） | MIT | Copyright (c) 2024 Mitchell Hashimoto, Ghostty contributors |
| QEMU 10.1.0 linux-user + TCI | `libqemu_aarch64.so`（`scripts/qemu-ohos/` 构建） | GPL-2.0 | Copyright (c) 2003-2025 Fabrice Bellard and the QEMU Project developers |
| XZ Utils (`liblzma` 5.6.3) | 静态链入 `libqemu_aarch64.so`（`scripts/qemu-ohos/build.sh`） | 0BSD | Copyright (C) The XZ Utils authors and contributors |
| Zstandard (`libzstd` 1.5.6) | 静态链入 `libqemu_aarch64.so`（`scripts/qemu-ohos/build.sh`） | BSD-3-Clause | Copyright (c) Meta Platforms, Inc. and affiliates |
| GNU C Library 2.43（预编译） | `entry/src/main/resources/rawfile/glibc/`（`scripts/glibc-ohos/` 构建） | LGPL-2.1-or-later | Copyright (C) 1991-2025 Free Software Foundation, Inc. |
| JetBrains Mono Regular | `native/crates/term-text/assets/JetBrainsMono-Regular.ttf` | SIL OFL-1.1 | Copyright 2020 The JetBrains Mono Project Authors |
| Mozilla CA 证书包 | `entry/src/main/resources/rawfile/ssl/cacert.pem` | MPL-2.0 | Copyright (c) Mozilla Foundation |

## 说明

### ghostty（MIT）

`native/vendor/ghostty` 以 MIT 许可分发，完整条款见该目录下的 `LICENSE`。其版权与许可声明如下：

```text
MIT License

Copyright (c) 2024 Mitchell Hashimoto, Ghostty contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
```

### QEMU linux-user（GPL-2.0）

`libqemu_aarch64.so` 由 QEMU 10.1.0 linux-user 派生构建（TCI 解释器、OHOS 适配补丁），
以 GPL-2.0 分发，完整条款见仓库根目录 `COPYING`。

- 固定上游 tarball 与 SHA-256 校验、完整补丁链（`scripts/qemu-ohos/patches/`）及可复现构建
  脚本见 [`scripts/qemu-ohos/README.md`](scripts/qemu-ohos/README.md) 与 `scripts/qemu-ohos/build.sh`。
- 对应源码：按上述脚本在构建机下载并打补丁即可得到与二进制完全对应的源码；QEMU 源码本身
  亦可从 <https://download.qemu.org/qemu-10.1.0.tar.xz> 获取（SHA-256 已在构建脚本中固定）。

### XZ Utils / `liblzma` 5.6.3（0BSD）与 Zstandard / `libzstd` 1.5.6（BSD-3-Clause）

- 两者均由 `scripts/qemu-ohos/build.sh` 按固定 SHA-256 从 GitHub 官方发布源拉取并静态链入 `libqemu_aarch64.so`（用于同架构原生 Thunking），分别以 0BSD 与 BSD-3-Clause 许可分发。

### GNU C Library 2.43（LGPL-2.1-or-later）

`entry/src/main/resources/rawfile/glibc/` 下的 `libc.so.6`、`ld-linux-aarch64.so.1` 等为
GNU glibc 2.43 的预编译产物，由 `scripts/glibc-ohos/build.sh` 从 GNU 官方源码加 StarShell
补丁构建（补丁由 `scripts/glibc-ohos/apply_patches.py` 生成/应用），以 LGPL-2.1-or-later 分发，
完整条款见仓库根目录 `COPYING.LIB`。对应源码可通过同一脚本获取与重建。

### JetBrains Mono（SIL OFL-1.1）

`JetBrainsMono-Regular.ttf` 内嵌于 `term-text` crate（`include_bytes!`），按 SIL Open Font
License 1.1 分发。完整条款见本文件末尾附录；字体版权声明：

```text
Copyright 2020 The JetBrains Mono Project Authors (https://github.com/JetBrains/JetBrainsMono)
```

### Mozilla CA 证书包（MPL-2.0）

`cacert.pem` 为 Mozilla 维护的 CA 证书包（经 <https://curl.se/ca/cacert.pem> 分发），
以 MPL-2.0 分发；文件内注释保留了原始来源与许可说明。

### Ubuntu 26.04.1 LTS 用户态（随 HAP 打包）

`entry/src/main/resources/rawfile/rootfs/` 中的 Ubuntu rootfs 由 `scripts/fetch_rootfs.ps1`
按固定 SHA-256 下载并原样打包，其中各软件包版权归其各自作者所有、按各自许可分发；发行版
自带的许可与版权文本随 rootfs 一并提供（`/usr/share/doc/*/copyright`）。

### Rust 传递依赖汇总（`native/Cargo.lock`）

`native/Cargo.lock` 共锁定 98 个外部 Rust crate（通过 `cargo metadata --locked` 统计），均采用兼容 MIT 分发的开源许可（含多许可任选）：

| SPDX 许可表达式 | Crate 数量 | 代表性 Crate |
| --- | --- | --- |
| `MIT OR Apache-2.0` / `MIT/Apache-2.0` | 60 | `ash`, `cosmic-text`, `flate2`, `tar`, `rustybuzz`, `thiserror`, `bitflags`, `crc32fast`, `filetime` |
| `MIT` | 13 | `napi-ohos`, `napi-derive-ohos`, `ohos-xcomponent-binding`, `fontdb`, `harfrust`, `libm` |
| `Apache-2.0 OR MIT` | 9 | `swash`, `zeno`, `yazi`, `rustc-hash`, `pin-project-lite`, `nohash-hasher`, `ctor` |
| `Zlib OR Apache-2.0 OR MIT` / `MIT OR Apache-2.0 OR Zlib` | 5 | `bytemuck`, `bytemuck_derive`, `tinyvec`, `raw-window-handle`, `miniz_oxide` |
| `Zlib` | 2 | `slotmap`, `zlib-rs` |
| `ISC` | 2 | `libloading` |
| `Apache-2.0 WITH LLVM-exception OR Apache-2.0 OR MIT` | 2 | `linux-raw-sys`, `rustix` |
| `0BSD OR MIT OR Apache-2.0` | 1 | `adler2` |
| `Unlicense OR MIT` | 1 | `memchr` |
| `Apache-2.0` | 1 | `unicode-linebreak` |
| `(MIT OR Apache-2.0) AND Unicode-3.0` | 1 | `unicode-ident` |
| `Apache-2.0 OR GPL-2.0-only` | 1 | `self_cell`（选用 `Apache-2.0`） |

---

## 附录：SIL Open Font License 1.1 全文

```text

Copyright 2020 The JetBrains Mono Project Authors (https://github.com/JetBrains/JetBrainsMono)

This Font Software is licensed under the SIL Open Font License, Version 1.1.
This license is copied below, and is also available with a FAQ at:
https://openfontlicense.org


-----------------------------------------------------------
SIL OPEN FONT LICENSE Version 1.1 - 26 February 2007
-----------------------------------------------------------

PREAMBLE
The goals of the Open Font License (OFL) are to stimulate worldwide
development of collaborative font projects, to support the font creation
efforts of academic and linguistic communities, and to provide a free and
open framework in which fonts may be shared and improved in partnership
with others.

The OFL allows the licensed fonts to be used, studied, modified and
redistributed freely as long as they are not sold by themselves. The
fonts, including any derivative works, can be bundled, embedded, 
redistributed and/or sold with any software provided that any reserved
names are not used by derivative works. The fonts and derivatives,
however, cannot be released under any other type of license. The
requirement for fonts to remain under this license does not apply
to any document created using the fonts or their derivatives.

DEFINITIONS
"Font Software" refers to the set of files released by the Copyright
Holder(s) under this license and clearly marked as such. This may
include source files, build scripts and documentation.

"Reserved Font Name" refers to any names specified as such after the
copyright statement(s).

"Original Version" refers to the collection of Font Software components as
distributed by the Copyright Holder(s).

"Modified Version" refers to any derivative made by adding to, deleting,
or substituting -- in part or in whole -- any of the components of the
Original Version, by changing formats or by porting the Font Software to a
new environment.

"Author" refers to any designer, engineer, programmer, technical
writer or other person who contributed to the Font Software.

PERMISSION & CONDITIONS
Permission is hereby granted, free of charge, to any person obtaining
a copy of the Font Software, to use, study, copy, merge, embed, modify,
redistribute, and sell modified and unmodified copies of the Font
Software, subject to the following conditions:

1) Neither the Font Software nor any of its individual components,
in Original or Modified Versions, may be sold by itself.

2) Original or Modified Versions of the Font Software may be bundled,
redistributed and/or sold with any software, provided that each copy
contains the above copyright notice and this license. These can be
included either as stand-alone text files, human-readable headers or
in the appropriate machine-readable metadata fields within text or
binary files as long as those fields can be easily viewed by the user.

3) No Modified Version of the Font Software may use the Reserved Font
Name(s) unless explicit written permission is granted by the corresponding
Copyright Holder. This restriction only applies to the primary font name as
presented to the users.

4) The name(s) of the Copyright Holder(s) or the Author(s) of the Font
Software shall not be used to promote, endorse or advertise any
Modified Version, except to acknowledge the contribution(s) of the
Copyright Holder(s) and the Author(s) or with their explicit written
permission.

5) The Font Software, modified or unmodified, in part or in whole,
must be distributed entirely under this license, and must not be
distributed under any other license. The requirement for fonts to
remain under this license does not apply to any document created
using the Font Software.

TERMINATION
This license becomes null and void if any of the above conditions are
not met.

DISCLAIMER
THE FONT SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO ANY WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT
OF COPYRIGHT, PATENT, TRADEMARK, OR OTHER RIGHT. IN NO EVENT SHALL THE
COPYRIGHT HOLDER BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER LIABILITY,
INCLUDING ANY GENERAL, SPECIAL, INDIRECT, INCIDENTAL, OR CONSEQUENTIAL
DAMAGES, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
FROM, OUT OF THE USE OR INABILITY TO USE THE FONT SOFTWARE OR FROM
OTHER DEALINGS IN THE FONT SOFTWARE.
```
