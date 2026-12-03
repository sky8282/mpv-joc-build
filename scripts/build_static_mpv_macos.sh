#!/usr/bin/env bash
set -euo pipefail

ARCH="${1:-$(uname -m)}"
MPV_SRC="$(cd "${2:-$PWD}" && pwd)"
OUT_DIR="${3:-$MPV_SRC/dist}"
OUT_BIN="$OUT_DIR/mpv"

case "$ARCH" in
    arm64)
        DEPLOY_TARGET="13.0"
        RUST_TARGET="aarch64-apple-darwin"
        BREW_PREFIX="/opt/homebrew"
        MACOS_MEDIA_PLAYER="enabled"
        SWIFT_TARGET="arm64-apple-macos13.0"
        ;;
    x86_64)
        DEPLOY_TARGET="12.0"
        RUST_TARGET="x86_64-apple-darwin"
        BREW_PREFIX="/usr/local"
        MACOS_MEDIA_PLAYER="disabled"
        SWIFT_TARGET="x86_64-apple-macos12.0"
        ;;
    *)
        echo "错误: 不支持的架构 '$ARCH'（仅支持 arm64 或 x86_64）" >&2
        exit 1
        ;;
esac

WORK_DIR="/tmp/mpv-static-build-$ARCH"
PREFIX="/tmp/mpv-static-prefix-$ARCH"
JOBS="$(sysctl -n hw.ncpu)"

CARGO_BIN="$(dirname "$(command -v cargo)")"
export PATH="$BREW_PREFIX/bin:$CARGO_BIN:/usr/bin:/bin:/usr/sbin:/sbin"

if [ "$ARCH" = "x86_64" ]; then
    command -v nasm >/dev/null 2>&1 || {
        echo "错误：未找到 NASM，请执行 brew install nasm" >&2
        exit 1
    }
fi

export MACOSX_DEPLOYMENT_TARGET="$DEPLOY_TARGET"
export CC="/usr/bin/clang"
export CXX="/usr/bin/clang++"
export CFLAGS="-O2 -arch $ARCH -mmacosx-version-min=$DEPLOY_TARGET -I$PREFIX/include"
export CXXFLAGS="-O2 -arch $ARCH -mmacosx-version-min=$DEPLOY_TARGET -I$PREFIX/include"
export LDFLAGS="-arch $ARCH -mmacosx-version-min=$DEPLOY_TARGET -L$PREFIX/lib"

# 屏蔽 Homebrew 第三方库搜索路径，防止混入 .dylib
unset PKG_CONFIG_PATH LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH CPPFLAGS
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"

# 前置检查
if [ ! -f "$MPV_SRC/meson.build" ]; then
    echo "错误: 找不到 $MPV_SRC/meson.build" >&2
    exit 1
fi
if ! grep -q "joc_native" "$MPV_SRC/meson.build"; then
    echo "错误: $MPV_SRC/meson.build 中尚未将 'joc_core' 修改为 'joc_native'" >&2
    exit 1
fi
if [ ! -f "$MPV_SRC/audio/decode/joc_native.h" ]; then
    if [ -f "$MPV_SRC/crates/joc-native/include/joc_native.h" ]; then
        cp "$MPV_SRC/crates/joc-native/include/joc_native.h" "$MPV_SRC/audio/decode/joc_native.h"
    else
        echo "错误: 缺少 $MPV_SRC/audio/decode/joc_native.h" >&2
        exit 1
    fi
fi

mkdir -p "$WORK_DIR/src" "$PREFIX/lib/pkgconfig" "$OUT_DIR"

# 0. 编译 Rust 静态库 joc-native
echo "=== 编译 Rust 静态库 libjoc_native.a ($RUST_TARGET) ==="
(
    cd "$MPV_SRC/crates/joc-native"
    cargo build --release --target "$RUST_TARGET"
)
JOC_LIB="$MPV_SRC/crates/joc-native/target/$RUST_TARGET/release/libjoc_native.a"
if [ ! -f "$JOC_LIB" ]; then
    echo "错误: 未生成 $JOC_LIB" >&2
    exit 1
fi
cp "$JOC_LIB" "$PREFIX/lib/libjoc_native.a"

download_and_extract() {
    local name="$1"
    local url="$2"
    local dir="$3"
    local ext="${4:-tar.xz}"
    if [ $# -ge 4 ]; then
        shift 4
    else
        shift $#
    fi
    if [ ! -d "$WORK_DIR/src/$dir" ]; then
        local archive="$WORK_DIR/src/$name.$ext"
        local urls=("$url")
        while [ $# -gt 0 ]; do
            urls+=("$1")
            shift
        done
        local ok=0
        for u in "${urls[@]}"; do
            echo "=== 下载 $name: $u ==="
            if curl -fL --connect-timeout 20 --max-time 180 --retry 2 --retry-delay 5 "$u" -o "$archive" \
                && tar -xf "$archive" -C "$WORK_DIR/src"; then
                ok=1
                break
            fi
            echo "警告: 下载或解压失败，切换下一个镜像..." >&2
            rm -rf "$archive" "$WORK_DIR/src/$dir"
        done
        if [ "$ok" -ne 1 ]; then
            echo "错误: $name 所有下载源均失败" >&2
            exit 1
        fi
    fi
}

# 1. FreeType (static)
if [ ! -f "$PREFIX/lib/libfreetype.a" ]; then
    download_and_extract "freetype" \
        "https://download-mirror.savannah.gnu.org/releases/freetype/freetype-2.13.3.tar.xz" \
        "freetype-2.13.3" "tar.xz" \
        "https://sourceforge.net/projects/freetype/files/freetype2/2.13.3/freetype-2.13.3.tar.xz/download" \
        "https://download.savannah.gnu.org/releases/freetype/freetype-2.13.3.tar.xz"
    echo "=== 编译静态 FreeType ==="
    cd "$WORK_DIR/src/freetype-2.13.3"
    ./configure \
        --prefix="$PREFIX" \
        --enable-static --disable-shared \
        --with-zlib=internal \
        --with-bzip2=no \
        --with-png=no \
        --with-harfbuzz=no \
        --with-brotli=no
    make -j"$JOBS"
    make install
fi

# 2. FriBidi (static)
if [ ! -f "$PREFIX/lib/libfribidi.a" ]; then
    download_and_extract "fribidi" \
        "https://github.com/fribidi/fribidi/releases/download/v1.0.16/fribidi-1.0.16.tar.xz" \
        "fribidi-1.0.16"
    echo "=== 编译静态 FriBidi ==="
    cd "$WORK_DIR/src/fribidi-1.0.16"
    ./configure \
        --prefix="$PREFIX" \
        --enable-static --disable-shared \
        --disable-docs
    make -j"$JOBS"
    make install
fi

# 3. HarfBuzz (static, CoreText)
if [ ! -f "$PREFIX/lib/libharfbuzz.a" ]; then
    if [ ! -d "$WORK_DIR/src/harfbuzz" ]; then
        echo "=== 克隆 HarfBuzz 10.1.0 ==="
        git clone --depth=1 --branch 10.1.0 https://github.com/harfbuzz/harfbuzz.git "$WORK_DIR/src/harfbuzz"
    fi
    echo "=== 编译静态 HarfBuzz ==="
    cd "$WORK_DIR/src/harfbuzz"
    rm -rf build-static
    meson setup build-static \
        --prefix="$PREFIX" \
        --default-library=static \
        --buildtype=release \
        --auto-features=disabled \
        -Dfreetype=enabled \
        -Dcoretext=enabled \
        -Dtests=disabled \
        -Ddocs=disabled \
        -Dutilities=disabled
    ninja -C build-static -j"$JOBS" install
fi

# 4. libass (static, CoreText)
if [ ! -f "$PREFIX/lib/libass.a" ]; then
    download_and_extract "libass" \
        "https://github.com/libass/libass/releases/download/0.17.3/libass-0.17.3.tar.xz" \
        "libass-0.17.3"
    echo "=== 编译静态 libass ==="
    cd "$WORK_DIR/src/libass-0.17.3"
    ./configure \
        --prefix="$PREFIX" \
        --enable-static --disable-shared \
        --enable-coretext \
        --disable-fontconfig \
        --disable-libunibreak \
        --disable-asm
    make -j"$JOBS"
    make install
fi

# 5. libplacebo (static, 零第三方外链)
if [ ! -f "$PREFIX/lib/libplacebo.a" ]; then
    if [ ! -d "$WORK_DIR/src/libplacebo" ]; then
        echo "=== 克隆 libplacebo ==="
        git clone --depth=1 --recursive https://github.com/haasn/libplacebo.git "$WORK_DIR/src/libplacebo"
    fi
    echo "=== 编译静态 libplacebo ==="
    cd "$WORK_DIR/src/libplacebo"
    rm -rf build-static
    meson setup build-static \
        --prefix="$PREFIX" \
        --default-library=static \
        --buildtype=release \
        --auto-features=disabled \
        -Ddemos=false \
        -Dtests=false \
        -Dbench=false \
        -Dfuzz=false
    ninja -C build-static -j"$JOBS" install
fi

# 6. FFmpeg 7.1.1 (static, 仅链接 macOS 原生框架与系统库)
if [ ! -f "$PREFIX/lib/libavcodec.a" ]; then
    if [ ! -d "$WORK_DIR/src/ffmpeg-7.1.1" ]; then
        echo "=== 克隆 FFmpeg 7.1.1 ==="
        git clone --depth=1 --branch n7.1.1 https://github.com/FFmpeg/FFmpeg.git "$WORK_DIR/src/ffmpeg-7.1.1"
    fi
    echo "=== 编译静态 FFmpeg 7.1.1 ($ARCH) ==="
    cd "$WORK_DIR/src/ffmpeg-7.1.1"
    ./configure \
        --prefix="$PREFIX" \
        --arch="$ARCH" \
        --enable-static \
        --disable-shared \
        --disable-programs \
        --disable-doc \
        --disable-debug \
        --disable-autodetect \
        --enable-pthreads \
        --enable-zlib \
        --enable-bzlib \
        --enable-iconv \
        --enable-securetransport \
        --enable-audiotoolbox \
        --enable-videotoolbox \
        --enable-pic
    make -j"$JOBS"
    make install
fi

# 7. Lua 5.2.4 (static)
if [ ! -f "$PREFIX/lib/liblua.a" ]; then
    download_and_extract "lua-5.2.4" \
        "https://www.lua.org/ftp/lua-5.2.4.tar.gz" \
        "lua-5.2.4" "tar.gz"
    echo "=== 编译静态 Lua 5.2.4 ==="
    cd "$WORK_DIR/src/lua-5.2.4"
    make -C src clean
    make -C src liblua.a CC="clang" SYSCFLAGS="-DLUA_USE_MACOSX" MYCFLAGS="$CFLAGS" -j"$JOBS"
    mkdir -p "$PREFIX/include/lua52"
    cp src/lua.h src/luaconf.h src/lualib.h src/lauxlib.h "$PREFIX/include/lua52/"
    cp src/liblua.a "$PREFIX/lib/liblua.a"
    cat > "$PREFIX/lib/pkgconfig/lua52.pc" <<EOF
prefix=$PREFIX
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include/lua52

Name: Lua
Description: An Extensible Extension Language
Version: 5.2.4
Libs: -L\${libdir} -llua -lm
Cflags: -I\${includedir}
EOF
fi

find "$PREFIX/lib" -name "*.dylib" -delete

# 8. 编译单文件 mpv
echo "=== 编译单文件 mpv ($ARCH) ==="
MPV_BUILD="$WORK_DIR/mpv-build-static"
rm -rf "$MPV_BUILD"

JOC_EXTRA_ARGS=()
OPT_FILE="$MPV_SRC/meson.options"
[ ! -f "$OPT_FILE" ] && OPT_FILE="$MPV_SRC/meson_options.txt"
if [ -f "$OPT_FILE" ] && grep -Eq "option\('joc'" "$OPT_FILE"; then
    JOC_EXTRA_ARGS+=("-Djoc=enabled")
fi

REAL_PKG_CONFIG="$(command -v pkg-config)"
cat > "$WORK_DIR/pkg-config-static" <<EOF
#!/bin/sh
for arg in "\$@"; do
    case "\$arg" in
        --libs|--libs-*|--cflags|--cflags-*)
            exec "$REAL_PKG_CONFIG" --static "\$@"
            ;;
    esac
done
exec "$REAL_PKG_CONFIG" "\$@"
EOF
chmod +x "$WORK_DIR/pkg-config-static"
export PKG_CONFIG="$WORK_DIR/pkg-config-static"
export LDFLAGS="-arch $ARCH -mmacosx-version-min=$DEPLOY_TARGET -L$PREFIX/lib -lc++"

meson setup "$MPV_BUILD" "$MPV_SRC" \
    --buildtype=release \
    --auto-features=disabled \
    -Dstrip=true \
    -Dcplayer=true \
    -Dlibmpv=false \
    -Dcoreaudio=enabled \
    -Dcocoa=enabled \
    -Dgl=enabled \
    -Dgl-cocoa=enabled \
    -Dvideotoolbox-gl=enabled \
    -Dmacos-10-15-4-features=enabled \
    -Dmacos-11-features=enabled \
    -Dmacos-11-3-features=enabled \
    -Dmacos-12-features=enabled \
    -Dmacos-cocoa-cb=enabled \
    -Dmacos-media-player="$MACOS_MEDIA_PLAYER" \
    -Dswift-build=enabled \
    -Dswift-flags="-target $SWIFT_TARGET" \
    -Dlua=lua52 \
    -Diconv=enabled \
    -Dzlib=enabled \
    -Djoc-core-dir="$PREFIX/lib" \
    ${JOC_EXTRA_ARGS[@]+"${JOC_EXTRA_ARGS[@]}"}

ninja -C "$MPV_BUILD" -j"$JOBS"

cp "$MPV_BUILD/mpv" "$OUT_BIN"
chmod +x "$OUT_BIN"
codesign --force --sign - "$OUT_BIN"

echo ""
echo "========================================"
echo "单文件 mpv 已生成: $OUT_BIN"
ls -lh "$OUT_BIN"
lipo -info "$OUT_BIN"

echo "=== 外部非系统依赖检查（应为空） ==="
BAD_DEPS=$(otool -L "$OUT_BIN" | tail -n +2 | awk '{print $1}' | grep -vE '^(/System/|/usr/lib/)' || true)
if [ -z "$BAD_DEPS" ]; then
    echo "通过：零第三方动态库依赖，真正的单文件 mpv！"
else
    echo "警告：仍检测到以下非系统依赖："
    echo "$BAD_DEPS"
    exit 1
fi

echo "=== 验证 ad-joc 选项 ==="
"$OUT_BIN" --list-options | grep ad-joc
