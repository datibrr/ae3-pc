#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 2 || ${VSCMD_ARG_TGT_ARCH:-} != x64 ]]; then
    echo "Usage in an x64 Visual Studio Developer Shell: bash $0 ffmpeg-8.1.tar.xz NEW_OUTPUT_DIR" >&2
    exit 2
fi

archive=$(realpath -- "$1")
output=$(realpath -m -- "$2")
recipe=$(realpath -- "${BASH_SOURCE[0]}")
expected=b072aed6871998cce9b36e7774033105ca29e33632be5b6347f3206898e0756a
read -r digest _ < <(sha256sum -- "$archive")
if [[ $digest != "$expected" ]]; then
    echo "Unexpected FFmpeg 8.1 source archive SHA-256." >&2
    exit 2
fi
read -r recipe_digest _ < <(sha256sum -- "$recipe")

compiler=$(command -v cl.exe)
make_program=$(command -v make)
compiler_dir=$(dirname -- "$compiler")
make_dir=$(dirname -- "$make_program")
export PATH="$compiler_dir:$make_dir:/usr/bin:$PATH"
export LC_ALL=C VSLANG=1033

mkdir -p -- "$(dirname -- "$output")"
mkdir -- "$output"
tar -xJf "$archive" -C "$output"
cd -- "$output/ffmpeg-8.1"

# Keep the local path out of FFmpeg's recorded configure arguments and __FILE__.
source_root=$(cygpath -am -- "$PWD")
export MSYS2_ENV_CONV_EXCL="${MSYS2_ENV_CONV_EXCL:+$MSYS2_ENV_CONV_EXCL;}_CL_"
export _CL_="${_CL_:+$_CL_ }\"/d1trimfile:$source_root\""

# Build within the source directory so paths with spaces work with FFmpeg's makefiles.
/usr/bin/bash ./configure \
    --toolchain=msvc --target-os=win64 --arch=x86_64 \
    --prefix=../installed --enable-shared --disable-static \
    --disable-programs --disable-doc --disable-debug --disable-stripping \
    --disable-network --disable-autodetect --disable-everything \
    --disable-avdevice --disable-avformat --disable-avfilter --disable-swresample \
    --disable-x86asm --enable-decoder=mpeg2video --enable-parser=mpegvideo \
    > ../configure.log 2>&1
make -j2 > ../make.log 2>&1
make -j1 install > ../install.log 2>&1

# Bind the local source and recipe to the six files consumed by the linker and packager.
read -r installed_source_digest _ < <(sha256sum -- "$archive")
read -r installed_recipe_digest _ < <(sha256sum -- "$recipe")
if [[ $installed_source_digest != "$expected" || $installed_recipe_digest != "$recipe_digest" ]]; then
    echo "FFmpeg source archive or build recipe changed during the build." >&2
    exit 2
fi

file_fields() {
    local file=$1 digest bytes
    if [[ ! -s "$file" ]]; then
        printf 'Missing or empty FFmpeg build input or output: %s\n' "$file" >&2
        return 2
    fi
    read -r digest _ < <(sha256sum -- "$file")
    bytes=$(stat -c '%s' -- "$file")
    printf '"sha256": "%s", "bytes": %s' "$digest" "$bytes"
}

files=(avcodec-62.dll avcodec.lib avutil-60.dll avutil.lib swscale-9.dll swscale.lib)
{
    printf '{\n  "schema": 1,\n  "ffmpeg_version": "8.1",\n'
    printf '  "source_archive": {"name": "ffmpeg-8.1.tar.xz", '
    file_fields "$archive"
    printf '},\n  "recipe": {"name": "build_mpeg2_msvc.sh", '
    file_fields "$recipe"
    printf '},\n  "files": {'
    separator=''
    for name in "${files[@]}"; do
        printf '%s\n    "bin/%s": {' "$separator" "$name"
        file_fields "$output/installed/bin/$name"
        printf '}'
        separator=','
    done
    printf '\n  }\n}\n'
} > "$output/build_receipt.json.tmp"
mv -- "$output/build_receipt.json.tmp" "$output/build_receipt.json"
printf 'FFmpeg MPEG-2 libraries and headers are in %s/installed\n' "$output"
