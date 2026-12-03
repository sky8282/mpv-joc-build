#!/usr/bin/env bash
set -euo pipefail

MPV_SRC="$(cd "${1:-$PWD}" && pwd)"
MPV_SRC_WIN="$(cygpath -m "$MPV_SRC")"
OUT_DIR="${2:-$MPV_SRC/dist}"
OUT_BIN="$OUT_DIR/mpv.exe"

WORK_DIR="/c/mpv-static-build"
WORK_DIR_WIN="C:/mpv-static-build"
PREFIX="/c/mpv-static-prefix"
PREFIX_WIN="C:/mpv-static-prefix"
JOBS="$(nproc)"

CARGO_BIN="$(cygpath -u "$USERPROFILE")/.cargo/bin"
export PATH="/mingw64/bin:/usr/bin:$CARGO_BIN:$PATH"

export CC="gcc"
export CXX="g++"
export CFLAGS="-O2 -I$PREFIX_WIN/include"
export CXXFLAGS="-O2 -I$PREFIX_WIN/include"
export LDFLAGS="-L$PREFIX_WIN/lib"

unset PKG_CONFIG_PATH LIBRARY_PATH CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH CPPFLAGS
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig"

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

mkdir -p "$WORK_DIR/src" "$PREFIX/lib/pkgconfig" "$PREFIX/include" "$OUT_DIR"

fix_pc_paths() {
    for pc in "$PREFIX/lib/pkgconfig/"*.pc; do
        [ -f "$pc" ] || continue
        local tmp="$pc.tmp"
        while IFS= read -r line || [ -n "$line" ]; do
            printf '%s\n' "${line//$PREFIX/$PREFIX_WIN}"
        done < "$pc" > "$tmp"
        mv -f "$tmp" "$pc"
    done
}

# 0. 编译 Rust 静态库 joc-native (x86_64-pc-windows-gnu)
echo "=== 编译 Rust 静态库 libjoc_native.a ==="
(
    cd "$MPV_SRC/crates/joc-native"
    cargo build --release --target x86_64-pc-windows-gnu
)
JOC_LIB="$MPV_SRC/crates/joc-native/target/x86_64-pc-windows-gnu/release/libjoc_native.a"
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

# 1. zlib 1.3.1 (static)
if [ ! -f "$PREFIX/lib/libz.a" ]; then
    download_and_extract "zlib" \
        "https://github.com/madler/zlib/releases/download/v1.3.1/zlib-1.3.1.tar.xz" \
        "zlib-1.3.1"
    echo "=== 编译静态 zlib ==="
    cd "$WORK_DIR/src/zlib-1.3.1"
    make -f win32/Makefile.gcc clean
    make -f win32/Makefile.gcc libz.a -j"$JOBS"
    cp libz.a "$PREFIX/lib/libz.a"
    cp zlib.h zconf.h "$PREFIX/include/"
    cat > "$PREFIX/lib/pkgconfig/zlib.pc" <<EOF
prefix=$PREFIX_WIN
exec_prefix=\${prefix}
libdir=\${exec_prefix}/lib
includedir=\${prefix}/include

Name: zlib
Description: zlib compression library
Version: 1.3.1
Libs: -L\${libdir} -lz
Cflags: -I\${includedir}
EOF
fi

# 2. libiconv 1.18 (static)
if [ ! -f "$PREFIX/lib/libiconv.a" ]; then
    download_and_extract "libiconv" \
        "https://ftp.gnu.org/gnu/libiconv/libiconv-1.18.tar.gz" \
        "libiconv-1.18" "tar.gz" \
        "https://ftpmirror.gnu.org/gnu/libiconv/libiconv-1.18.tar.gz"
    echo "=== 编译静态 libiconv ==="
    cd "$WORK_DIR/src/libiconv-1.18"
    ./configure \
        --prefix="$PREFIX" \
        --enable-static --disable-shared \
        --disable-nls \
        CFLAGS="$CFLAGS -std=gnu17"
    make -j"$JOBS"
    make install
    fix_pc_paths
fi

# 3. FreeType 2.13.3 (static)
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
    fix_pc_paths
fi

# 4. FriBidi 1.0.16 (static)
if [ ! -f "$PREFIX/lib/libfribidi.a" ]; then
    download_and_extract "fribidi" \
        "https://github.com/fribidi/fribidi/releases/download/v1.0.16/fribidi-1.0.16.tar.xz" \
        "fribidi-1.0.16"
    echo "=== 编译静态 FriBidi ==="
    cd "$WORK_DIR/src/fribidi-1.0.16"
    rm -rf build-static
    meson setup build-static \
        --prefix="$PREFIX_WIN" \
        --default-library=static \
        --buildtype=release \
        -Dprefer_static=true \
        -Ddocs=false \
        -Dtests=false
    ninja -C build-static -j"$JOBS" install
fi

# 5. HarfBuzz 10.1.0 (static, DirectWrite + GDI)
if [ ! -f "$PREFIX/lib/libharfbuzz.a" ]; then
    if [ ! -d "$WORK_DIR/src/harfbuzz" ]; then
        echo "=== 克隆 HarfBuzz 10.1.0 ==="
        git clone --depth=1 --branch 10.1.0 https://github.com/harfbuzz/harfbuzz.git "$WORK_DIR/src/harfbuzz"
    fi
    echo "=== 编译静态 HarfBuzz ==="
    cd "$WORK_DIR/src/harfbuzz"
    rm -rf build-static
    meson setup build-static \
        --prefix="$PREFIX_WIN" \
        --default-library=static \
        --buildtype=release \
        --auto-features=disabled \
        -Dprefer_static=true \
        -Dfreetype=enabled \
        -Ddirectwrite=enabled \
        -Dgdi=enabled \
        -Dtests=disabled \
        -Ddocs=disabled \
        -Dutilities=disabled
    ninja -C build-static -j"$JOBS" install
fi

# 6. libass 0.17.3 (static, DirectWrite)
if [ ! -f "$PREFIX/lib/libass.a" ]; then
    download_and_extract "libass" \
        "https://github.com/libass/libass/releases/download/0.17.3/libass-0.17.3.tar.xz" \
        "libass-0.17.3"
    echo "=== 编译静态 libass ==="
    cd "$WORK_DIR/src/libass-0.17.3"
    ./configure \
        --prefix="$PREFIX" \
        --enable-static --disable-shared \
        --enable-directwrite \
        --disable-fontconfig \
        --disable-libunibreak \
        --disable-asm \
        PKG_CONFIG="pkg-config --static"
    make -j"$JOBS"
    make install
    fix_pc_paths
fi

# 7. libplacebo (static)
if [ ! -f "$PREFIX/lib/libplacebo.a" ]; then
    if [ ! -d "$WORK_DIR/src/libplacebo" ]; then
        echo "=== 克隆 libplacebo ==="
        git clone --depth=1 --recursive https://github.com/haasn/libplacebo.git "$WORK_DIR/src/libplacebo"
    fi
    echo "=== 编译静态 libplacebo ==="
    cd "$WORK_DIR/src/libplacebo"
    rm -rf build-static
    meson setup build-static \
        --prefix="$PREFIX_WIN" \
        --default-library=static \
        --buildtype=release \
        --auto-features=disabled \
        -Dprefer_static=true \
        -Ddemos=false \
        -Dtests=false \
        -Dbench=false \
        -Dfuzz=false
    ninja -C build-static -j"$JOBS" install
fi

# 8. FFmpeg 7.1.1 (static)
if [ ! -f "$PREFIX/lib/libavcodec.a" ]; then
    if [ ! -d "$WORK_DIR/src/ffmpeg-7.1.1" ]; then
        echo "=== 克隆 FFmpeg 7.1.1 ==="
        git clone --depth=1 --branch n7.1.1 https://github.com/FFmpeg/FFmpeg.git "$WORK_DIR/src/ffmpeg-7.1.1"
    fi
    echo "=== 编译静态 FFmpeg 7.1.1 ==="
    cd "$WORK_DIR/src/ffmpeg-7.1.1"
    ./configure \
        --prefix="$PREFIX" \
        --arch=x86_64 \
        --target-os=mingw32 \
        --enable-static \
        --disable-shared \
        --disable-programs \
        --disable-doc \
        --disable-debug \
        --disable-autodetect \
        --enable-w32threads \
        --enable-zlib \
        --enable-iconv \
        --enable-schannel \
        --enable-d3d11va \
        --enable-dxva2 \
        --pkg-config-flags="--static" \
        --extra-cflags="-I$PREFIX_WIN/include" \
        --extra-ldflags="-L$PREFIX_WIN/lib"
    make -j"$JOBS"
    make install
    fix_pc_paths
fi

# 9. Lua 5.2.4 (static)
if [ ! -f "$PREFIX/lib/liblua.a" ]; then
    download_and_extract "lua-5.2.4" \
        "https://www.lua.org/ftp/lua-5.2.4.tar.gz" \
        "lua-5.2.4" "tar.gz"
    echo "=== 编译静态 Lua 5.2.4 ==="
    cd "$WORK_DIR/src/lua-5.2.4"
    make -C src clean
    make -C src liblua.a CC="gcc" MYCFLAGS="$CFLAGS -std=gnu17" -j"$JOBS"
    mkdir -p "$PREFIX/include/lua52"
    cp src/lua.h src/luaconf.h src/lualib.h src/lauxlib.h "$PREFIX/include/lua52/"
    cp src/liblua.a "$PREFIX/lib/liblua.a"
    cat > "$PREFIX/lib/pkgconfig/lua52.pc" <<EOF
prefix=$PREFIX_WIN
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

find "$PREFIX/lib" \( -name "*.dll" -o -name "*.dll.a" \) -delete

# 10. 编译单文件 mpv.exe
echo "=== 编译单文件 mpv.exe ==="
MPV_BUILD="$WORK_DIR/mpv-build-static"
MPV_BUILD_WIN="$WORK_DIR_WIN/mpv-build-static"
rm -rf "$MPV_BUILD"

JOC_EXTRA_ARGS=()
OPT_FILE="$MPV_SRC/meson.options"
[ ! -f "$OPT_FILE" ] && OPT_FILE="$MPV_SRC/meson_options.txt"
if [ -f "$OPT_FILE" ] && grep -Eq "option\('joc'" "$OPT_FILE"; then
    JOC_EXTRA_ARGS+=("-Djoc=enabled")
fi

export LDFLAGS="-L$PREFIX_WIN/lib -static -static-libgcc -static-libstdc++"

meson setup "$MPV_BUILD_WIN" "$MPV_SRC_WIN" \
    --buildtype=release \
    --auto-features=disabled \
    -Dprefer_static=true \
    -Dstrip=true \
    -Dcplayer=true \
    -Dlibmpv=false \
    -Dwin32-threads=enabled \
    -Dwasapi=enabled \
    -Dgl=enabled \
    -Dgl-win32=enabled \
    -Ddirect3d=enabled \
    -Dlua=lua52 \
    -Diconv=enabled \
    -Dzlib=enabled \
    -Djoc-core-dir="$PREFIX_WIN/lib" \
    ${JOC_EXTRA_ARGS[@]+"${JOC_EXTRA_ARGS[@]}"}

ninja -C "$MPV_BUILD_WIN" -j"$JOBS"

cp "$MPV_BUILD/mpv.exe" "$OUT_BIN"

echo ""
echo "========================================"
echo "单文件 mpv.exe 已生成: $OUT_BIN"
ls -lh "$OUT_BIN"

echo "=== DLL 依赖列表 ==="
DLL_LIST=$(objdump -p "$OUT_BIN" | grep "DLL Name:" | awk '{print $3}')
echo "$DLL_LIST"

echo "=== 外部非系统 DLL 检查 ==="
SYS_REGEX='^(kernel32|user32|gdi32|advapi32|shell32|ole32|oleaut32|msvcrt|ws2_32|winmm|imm32|opengl32|d3d9|dwrite|bcrypt|userenv|ntdll|crypt32|secur32|shlwapi|shcore|usp10|dwmapi|avrt|version|comctl32|comdlg32|setupapi|cfgmgr32|rpcrt4|uxtheme|ucrtbase|powrprof|netapi32|iphlpapi|dxva2|d3d11|dxgi|ksuser|api-ms-win-.*)\.dll$'
BAD_DEPS=$(echo "$DLL_LIST" | grep -viE "$SYS_REGEX" || true)
if [ -z "$BAD_DEPS" ]; then
    echo "通过：零第三方 DLL 依赖，真正的单文件 mpv.exe！"
else
    echo "警告：检测到以下非系统 DLL 依赖："
    echo "$BAD_DEPS"
    exit 1
fi

echo "=== 验证 ad-joc 选项 ==="
"$OUT_BIN" --list-options | grep ad-joc