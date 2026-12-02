#!/bin/bash
# Reproducible build of libqemu_aarch64.so (QEMU 10.1.0 linux-user, OHOS arm64).
#
# Requirements:
#   OHOS_LINUX_NDK  path to the Linux OHOS SDK native toolchain directory
#                   (contains llvm/bin/aarch64-unknown-linux-ohos-clang and sysroot/).
#   meson, ninja, pkg-config, python3, tar, curl/wget, gcc toolchain for the
#   build machine (linux x86_64 recommended, WSL works).
#
# Usage: scripts/qemu-ohos/build.sh [--clean]
# Output: scripts/qemu-ohos/build/libqemu_aarch64.so
set -euo pipefail

HERE=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
ROOT=$(cd -- "$HERE/../.." && pwd)
WORK=${QEMU_OHOS_WORK:-$HOME/.cache/starshell-qemu-ohos}
DL=$WORK/dl
SRC=$WORK/src
PREFIX=$WORK/prefix
BUILD=$HERE/build
JOBS=${QEMU_OHOS_JOBS:-$(nproc)}

NDK=${OHOS_LINUX_NDK:-${OHOS_SDK_HOME:+$OHOS_SDK_HOME/native}}
if [ -z "${NDK:-}" ] || [ ! -x "$NDK/llvm/bin/aarch64-unknown-linux-ohos-clang" ]; then
  echo "error: set OHOS_LINUX_NDK to the Linux OHOS SDK native dir (llvm/ + sysroot/)" >&2
  exit 1
fi

CC="$NDK/llvm/bin/aarch64-unknown-linux-ohos-clang"
CXX="$NDK/llvm/bin/aarch64-unknown-linux-ohos-clang++"
AR="$NDK/llvm/bin/llvm-ar"
RANLIB="$NDK/llvm/bin/llvm-ranlib"
STRIP="$NDK/llvm/bin/llvm-strip"

# Pinned upstream sources (SHA-256).
ZLIB_VER=1.3.1
ZLIB_SHA=9a93b2b7dfdac77ceba5a558a580e74667dd6fede4585b91eefb60f03b72df23
ZLIB_URL=https://github.com/madler/zlib/releases/download/v$ZLIB_VER/zlib-$ZLIB_VER.tar.gz
PCRE2_VER=10.44
PCRE2_SHA=86b9cb0aa3bcb7994faa88018292bc704cdbb708e785f7c74352ff6ea7d3175b
PCRE2_URL=https://github.com/PCRE2Project/pcre2/releases/download/pcre2-$PCRE2_VER/pcre2-$PCRE2_VER.tar.gz
LIBFFI_VER=3.4.6
LIBFFI_SHA=b0dea9df23c863a7a50e825440f3ebffabd65df1497108e5d437747843895a4e
LIBFFI_URL=https://github.com/libffi/libffi/releases/download/v$LIBFFI_VER/libffi-$LIBFFI_VER.tar.gz
GLIB_VER=2.82.0
GLIB_SHA=f4c82ada51366bddace49d7ba54b33b4e4d6067afa3008e4847f41cb9b5c38d3
GLIB_URL=https://download.gnome.org/sources/glib/2.82/glib-$GLIB_VER.tar.xz
XZ_VER=5.6.3
XZ_SHA=b1d45295d3f71f25a4c9101bd7c8d16cb56348bbef3bbc738da0351e17c73317
XZ_URL=https://github.com/tukaani-project/xz/releases/download/v$XZ_VER/xz-$XZ_VER.tar.gz
ZSTD_VER=1.5.6
ZSTD_SHA=8c29e06cf42aacc1eafc4077ae2ec6c6fcb96a626157e0593d5e82a34fd403c1
ZSTD_URL=https://github.com/facebook/zstd/releases/download/v$ZSTD_VER/zstd-$ZSTD_VER.tar.gz
BZIP2_VER=1.0.8
BZIP2_SHA=ab5a03176ee106d3f0fa90e381da478ddae405918153cca248e682cd0c4a2269
BZIP2_URL=https://sourceware.org/pub/bzip2/bzip2-$BZIP2_VER.tar.gz
QEMU_VER=10.1.0
QEMU_SHA=e0517349b50ca73ebec2fa85b06050d5c463ca65c738833bd8fc1f15f180be51
QEMU_URL=https://download.qemu.org/qemu-$QEMU_VER.tar.xz

fetch() {
  local url=$1 file=$2 sha=$3
  mkdir -p "$DL"
  if [ ! -f "$DL/$file" ]; then
    echo "==> fetch $file"
    curl -fL --retry 3 -o "$DL/$file.part" "$url"
    mv "$DL/$file.part" "$DL/$file"
  fi
  echo "$sha  $DL/$file" | sha256sum -c - >/dev/null || {
    echo "error: SHA-256 mismatch for $file" >&2; exit 1; }
}

if [ "${1:-}" = "--clean" ]; then rm -rf "$WORK" "$BUILD"; fi
mkdir -p "$DL" "$SRC" "$PREFIX" "$BUILD"

# ---- static dependencies (must be PIC: they are linked into the .so) ----
if [ ! -f "$PREFIX/lib/libglib-2.0.a" ]; then
  fetch "$ZLIB_URL" "zlib-$ZLIB_VER.tar.gz" "$ZLIB_SHA"
  fetch "$PCRE2_URL" "pcre2-$PCRE2_VER.tar.gz" "$PCRE2_SHA"
  fetch "$LIBFFI_URL" "libffi-$LIBFFI_VER.tar.gz" "$LIBFFI_SHA"
  fetch "$GLIB_URL" "glib-$GLIB_VER.tar.xz" "$GLIB_SHA"
  echo "==> zlib"
  rm -rf "$SRC/zlib" && mkdir -p "$SRC/zlib" && tar -xzf "$DL/zlib-$ZLIB_VER.tar.gz" -C "$SRC/zlib" --strip-components=1
  ( cd "$SRC/zlib" && CHOST=aarch64-linux-ohos CC="$CC" CFLAGS="-O3 -flto=thin -fPIC" AR="$AR" RANLIB="$RANLIB" \
      ./configure --prefix="$PREFIX" --static && make -j"$JOBS" && make install )
  echo "==> pcre2"
  rm -rf "$SRC/pcre2" && mkdir -p "$SRC/pcre2" && tar -xzf "$DL/pcre2-$PCRE2_VER.tar.gz" -C "$SRC/pcre2" --strip-components=1
  ( cd "$SRC/pcre2" && CC="$CC" CFLAGS="-O3 -flto=thin -fPIC" AR="$AR" RANLIB="$RANLIB" \
      ./configure --host=aarch64-linux-gnu --prefix="$PREFIX" --disable-shared --enable-static \
        --disable-pcre2grep --disable-pcre2test && make -j"$JOBS" && make install )
  echo "==> libffi"
  rm -rf "$SRC/libffi" && mkdir -p "$SRC/libffi" && tar -xzf "$DL/libffi-$LIBFFI_VER.tar.gz" -C "$SRC/libffi" --strip-components=1
  ( cd "$SRC/libffi" && CC="$CC" CFLAGS="-O3 -flto=thin -fPIC" AR="$AR" RANLIB="$RANLIB" \
      ./configure --host=aarch64-linux-gnu --prefix="$PREFIX" --disable-shared --enable-static \
      && make -j"$JOBS" && make install )
  echo "==> glib"
  rm -rf "$SRC/glib" && mkdir -p "$SRC/glib" && tar -xJf "$DL/glib-$GLIB_VER.tar.xz" -C "$SRC/glib" --strip-components=1
  cat > "$WORK/ohos-cross.txt" <<EOF
[binaries]
c = '$CC'
cpp = '$CXX'
ar = '$AR'
strip = '$STRIP'
pkg-config = '$(command -v pkg-config)'

[host_machine]
system = 'linux'
cpu_family = 'aarch64'
cpu = 'aarch64'
endian = 'little'

[properties]
needs_exe_wrapper = true
EOF
  export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"
  ( cd "$SRC/glib" && meson setup _build --cross-file "$WORK/ohos-cross.txt" --prefix="$PREFIX" \
      -Ddefault_library=static -Db_staticpic=true -Dc_args='-flto=thin -fPIC' -Dtests=false -Dinstalled_tests=false \
      -Ddocumentation=false -Dselinux=disabled -Dlibmount=disabled -Dlibelf=disabled \
      -Ddtrace=disabled -Dsystemtap=disabled -Dsysprof=disabled -Dglib_debug=disabled \
      --buildtype=release && meson compile -C _build && meson install -C _build --destdir "$WORK/glib-dest" )
  mkdir -p "$PREFIX"
  cp -a "$WORK/glib-dest$PREFIX/." "$PREFIX/"
  rm -rf "$WORK/glib-dest"
fi
if [ ! -f "$PREFIX/lib/liblzma.a" ]; then
  fetch "$XZ_URL" "xz-$XZ_VER.tar.gz" "$XZ_SHA"
  echo "==> xz (liblzma)"
  rm -rf "$SRC/xz" && mkdir -p "$SRC/xz" && tar -xzf "$DL/xz-$XZ_VER.tar.gz" -C "$SRC/xz" --strip-components=1
  ( cd "$SRC/xz" && CC="$CC" CFLAGS="-O3 -flto=thin -fPIC" AR="$AR" RANLIB="$RANLIB" \
      ./configure --host=aarch64-linux-gnu --prefix="$PREFIX" --disable-shared --enable-static \
        --disable-xz --disable-xzdec --disable-lzmadec --disable-lzmainfo --disable-scripts --disable-doc --disable-nls \
      && make -j"$JOBS" && make install )
fi
if [ ! -f "$PREFIX/lib/libzstd.a" ]; then
  fetch "$ZSTD_URL" "zstd-$ZSTD_VER.tar.gz" "$ZSTD_SHA"
  echo "==> zstd (libzstd)"
  rm -rf "$SRC/zstd" && mkdir -p "$SRC/zstd" && tar -xzf "$DL/zstd-$ZSTD_VER.tar.gz" -C "$SRC/zstd" --strip-components=1
  ( cd "$SRC/zstd/lib" && make -j"$JOBS" CC="$CC" CFLAGS="-O3 -flto=thin -fPIC" AR="$AR" RANLIB="$RANLIB" libzstd.a \
      && make install-static install-includes PREFIX="$PREFIX" )
fi
if [ ! -f "$PREFIX/lib/libbz2.a" ]; then
  fetch "$BZIP2_URL" "bzip2-$BZIP2_VER.tar.gz" "$BZIP2_SHA"
  echo "==> bzip2 (libbz2)"
  rm -rf "$SRC/bzip2" && mkdir -p "$SRC/bzip2" && tar -xzf "$DL/bzip2-$BZIP2_VER.tar.gz" -C "$SRC/bzip2" --strip-components=1
  ( cd "$SRC/bzip2" && make -j"$JOBS" CC="$CC" CFLAGS="-O3 -flto=thin -fPIC -D_FILE_OFFSET_BITS=64" AR="$AR" RANLIB="$RANLIB" libbz2.a \
      && mkdir -p "$PREFIX/lib" "$PREFIX/include" \
      && cp libbz2.a "$PREFIX/lib/libbz2.a" && cp bzlib.h "$PREFIX/include/bzlib.h" )
fi

# ---- QEMU linux-user as a dlopen()able shared library ----
fetch "$QEMU_URL" "qemu-$QEMU_VER.tar.xz" "$QEMU_SHA"
if [ ! -d "$SRC/qemu/linux-user" ]; then
  rm -rf "$SRC/qemu" && mkdir -p "$SRC/qemu"
  tar -xJf "$DL/qemu-$QEMU_VER.tar.xz" -C "$SRC/qemu" --strip-components=1
  for p in "$HERE"/patches/upstream/*.patch "$HERE"/patches/*.patch; do
    [ -e "$p" ] || continue
    echo "==> apply $(basename "$p")"
    ( cd "$SRC/qemu" && tr -d '\r' < "$p" | patch -p1 -s )
  done
fi

export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"
export CC CXX AR RANLIB STRIP
export PATH="$NDK/llvm/bin:$PATH"
PGO_CFLAGS=""
PGO_LDFLAGS=""
case "${QEMU_PGO_MODE:-none}" in
  gen)
    PGO_DIR="${QEMU_PGO_DIR:-/data/storage/el2/base/haps/entry/cache/qemu-pgo}"
    PGO_CFLAGS=" -fprofile-generate=$PGO_DIR"
    PGO_LDFLAGS=" -fprofile-generate=$PGO_DIR -Wl,-u,__llvm_profile_write_file"
    echo "==> QEMU PGO instrumentation enabled (dir=$PGO_DIR)"
    ;;
  use)
    if [ -z "${QEMU_PGO_PROFDATA:-}" ] || [ ! -f "$QEMU_PGO_PROFDATA" ]; then
      echo "error: QEMU_PGO_MODE=use requires QEMU_PGO_PROFDATA pointing to a .profdata file" >&2
      exit 1
    fi
    PGO_CFLAGS=" -fprofile-use=$QEMU_PGO_PROFDATA -Wno-profile-instr-out-of-date -Wno-profile-instr-unprofiled"
    PGO_LDFLAGS=" -fprofile-use=$QEMU_PGO_PROFDATA"
    echo "==> QEMU PGO profile-guided optimization enabled ($QEMU_PGO_PROFDATA)"
    ;;
esac
rm -rf "$WORK/obj" && mkdir -p "$WORK/obj"
( cd "$WORK/obj" && \
  "$SRC/qemu/configure" --target-list=aarch64-linux-user --cross-prefix= --host-cc=cc \
    --extra-cflags="-O3 -flto=thin -fomit-frame-pointer -fzero-call-used-regs=skip -march=armv8.2-a+crc+lse -fno-semantic-interposition -fvisibility=hidden -I$PREFIX/include -D__user= -D_LINUX_SYSINFO_H$PGO_CFLAGS" \
    --extra-ldflags="-flto=thin -Wl,-Bsymbolic-functions -Wl,--gc-sections -L$PREFIX/lib -llzma -lzstd -lpcre2-8 -lbz2$PGO_LDFLAGS" \
    --disable-system --disable-tools --disable-docs --disable-guest-agent --disable-plugins \
    --disable-brlapi --disable-curl --disable-gcrypt --disable-gnutls --disable-nettle \
    --disable-opengl --disable-seccomp --disable-vnc --disable-curses --disable-gtk \
    --disable-sdl --disable-vte --disable-linux-aio --disable-cap-ng --disable-libiscsi \
    --disable-libnfs --disable-lzo --disable-snappy --disable-bzip2 --disable-glusterfs \
    --disable-rdma --disable-libusb --disable-usb-redir --disable-vde --disable-vhost-net \
    --disable-vhost-user --disable-virglrenderer --disable-virtfs --disable-xen --disable-libdw --disable-werror \
    --enable-linux-user --enable-starshell-libqemu \
    --disable-debug-info --disable-debug-tcg --enable-tcg-interpreter )

echo "==> build libqemu_aarch64.so"
( cd "$WORK/obj" && ninja libqemu_aarch64.so )
"$STRIP" --strip-unneeded "$WORK/obj/libqemu_aarch64.so"
cp "$WORK/obj/libqemu_aarch64.so" "$BUILD/libqemu_aarch64.so"
echo "==> $BUILD/libqemu_aarch64.so"
ls -l "$BUILD/libqemu_aarch64.so"
"$NDK/llvm/bin/llvm-readelf" -d "$BUILD/libqemu_aarch64.so" | grep NEEDED || true
"$NDK/llvm/bin/llvm-nm" -D --defined-only "$BUILD/libqemu_aarch64.so" | grep starshell || true