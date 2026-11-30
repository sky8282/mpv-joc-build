#!/usr/bin/env bash
set -euo pipefail

MPV_SRC="/Volumes/sata/Documents/DMG程序/mpv-joc-11-23/mpv-joc-build"
JOC_LIB="/Volumes/sata/Documents/DMG程序/mpv-joc-11-23/mpv-joc-build/crates/joc-native/target/release/libjoc_native.a"
OUT_BIN="/Users/sky/Desktop/mpv"

WORK_DIR="/tmp/mpv-static-build"
PREFIX="/tmp/mpv-static-prefix"
JOBS="$(sysctl -n hw.ncpu)"

export PATH="/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin"
export MACOSX_DEPLOYMENT_TARGET="13.0"

# 关键：彻底屏蔽 Homebrew 的 pkg-config 与链接路径，防止混入任何 .dylib
unset PKG_CONFIG_PATH LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH CPPFLAGS
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"
export CFLAGS="-O2 -mmacosx-version-min=13.0 -I$PREFIX/include"
export CXXFLAGS="-O2 -mmacosx-version-min=13.0 -I$PREFIX/include"
export LDFLAGS="-mmacosx-version-min=13.0 -L$PREFIX/lib"

run_meson() {
    if command -v meson >/dev/null 2>&1; then
        meson "$@"
    elif [ -x /opt/homebrew/opt/python@3.14/bin/python3.14 ]; then
        /opt/homebrew/opt/python@3.14/bin/python3.14 -m mesonbuild.mesonmain "$@"
    else
        python3 -m mesonbuild.mesonmain "$@"
    fi
}

# 前置检查
if [ ! -f "$JOC_LIB" ]; then
    echo "错误: 找不到 $JOC_LIB" >&2
    exit 1
fi
if [ ! -f "$MPV_SRC/meson.build" ]; then
    echo "错误: 找不到 $MPV_SRC/meson.build" >&2
    exit 1
fi
if ! grep -q "joc_native" "$MPV_SRC/meson.build"; then
    echo "错误: $MPV_SRC/meson.build 中尚未将 'joc_core' 修改为 'joc_native'" >&2
    exit 1
fi
if [ ! -f "$MPV_SRC/audio/decode/joc_native.h" ]; then
    echo "错误: 缺少 $MPV_SRC/audio/decode/joc_native.h，请先从 joc-native/include/joc_native.h 复制" >&2
    exit 1
fi

mkdir -p "$WORK_DIR/src" "$PREFIX/lib/pkgconfig"

# 拷贝 libjoc_native.a 到纯 ASCII 路径，避免链接器受中文目录影响
cp "$JOC_LIB" "$PREFIX/lib/libjoc_native.a"

download_and_extract() {
    local name="$1"
    local url="$2"
    local dir="$3"
    if [ ! -d "$WORK_DIR/src/$dir" ]; then
        echo "=== 下载 $name ==="
        curl -fL --retry 3 "$url" -o "$WORK_DIR/src/$name.tar.xz"
        tar -xf "$WORK_DIR/src/$name.tar.xz" -C "$WORK_DIR/src"
    fi
}

# 1. FreeType (static)
if [ ! -f "$PREFIX/lib/libfreetype.a" ]; then
    download_and_extract "freetype" \
        "https://download.savannah.gnu.org/releases/freetype/freetype-2.13.3.tar.xz" \
        "freetype-2.13.3"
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
    run_meson setup build-static \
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
    run_meson setup build-static \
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
    download_and_extract "ffmpeg" \
        "https://ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz" \
        "ffmpeg-7.1.1"
    echo "=== 编译静态 FFmpeg 7.1.1 ==="
    cd "$WORK_DIR/src/ffmpeg-7.1.1"
    ./configure \
        --prefix="$PREFIX" \
        --arch=arm64 \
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

if [ ! -f "$PREFIX/lib/liblua.a" ]; then
    if [ ! -d "$WORK_DIR/src/lua-5.2.4" ]; then
        curl -fL --retry 3 "https://www.lua.org/ftp/lua-5.2.4.tar.gz" -o "$WORK_DIR/src/lua-5.2.4.tar.gz"
        tar -xf "$WORK_DIR/src/lua-5.2.4.tar.gz" -C "$WORK_DIR/src"
    fi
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

# 7. 编译单文件 mpv
echo "=== 编译单文件 mpv ==="
MPV_BUILD="$WORK_DIR/mpv-build-static"
rm -rf "$MPV_BUILD"

# 自动探测 meson.options 是否定义了独立 feature 开关 'joc'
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
export LDFLAGS="-mmacosx-version-min=13.0 -L$PREFIX/lib -lc++"

run_meson setup "$MPV_BUILD" "$MPV_SRC" \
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
    -Dmacos-media-player=enabled \
    -Dswift-build=enabled \
    -Dswift-flags="-target arm64-apple-macos13.0" \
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