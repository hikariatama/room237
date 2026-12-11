#!/bin/bash
# build_ffmpeg.sh TARGET SRC_DIR OUT_DIR [ZLIB_SRC]
# Builds minimal shared FFmpeg 7.1.5 + static dav1d 1.5.5 for Room237 (CLI + QtMultimedia shared libraries).
# TARGET: macos-arm64, macos-x86_64, linux-x86_64, windows-x86_64.
set -euo pipefail

TARGET=${1:?target (macos-arm64|macos-x86_64|linux-x86_64|windows-x86_64)}
SRC_DIR=$(cd "${2:?src dir with ffmpeg/ and dav1d/}" && pwd -P)
OUT_DIR=${3:?output prefix dir}
ZLIB_SRC=${4:-}

HERE=$(cd "$(dirname "$0")" && pwd -P)
mkdir -p "$OUT_DIR"
OUT_DIR=$(cd "$OUT_DIR" && pwd -P)

# Cache key: rebuild only if recipe, pins, or target changed.
STAMP_HASH=$(python3 -c '
import hashlib, sys
h = hashlib.sha256()
h.update(sys.argv[1].encode())
for p in sys.argv[2:]:
    with open(p, "rb") as f:
        h.update(f.read())
print(h.hexdigest()[:16])
' "$TARGET" "$0" "$HERE/deps.lock.json")

BIN_NAME=ffmpeg
[[ $TARGET == windows-* ]] && BIN_NAME=ffmpeg.exe
if [[ -f "$OUT_DIR/.built" && "$(cat "$OUT_DIR/.built")" == "$STAMP_HASH" && -f "$OUT_DIR/bin/$BIN_NAME" ]]; then
  echo "build_ffmpeg: using cached $TARGET ($STAMP_HASH) in $OUT_DIR"
  exit 0
fi

JOBS=${ROOM237_BUILD_JOBS:-}
if [[ -z $JOBS ]]; then
  if command -v nproc >/dev/null 2>&1; then
    JOBS=$(nproc)
  elif command -v sysctl >/dev/null 2>&1; then
    JOBS=$(sysctl -n hw.ncpu)
  else
    JOBS=4
  fi
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/r237-ffmpeg-XXXXXX")
trap 'rm -rf "$WORK"' EXIT

mkdir -p "$WORK/bin" "$WORK/ffbuild/_deps/include" "$WORK/ffbuild/_deps/lib/pkgconfig"

PREFIX_MAP="-ffile-prefix-map=$SRC_DIR=/room237-ffmpeg-src -ffile-prefix-map=$WORK=/room237-ffmpeg-build"
if [[ -n $ZLIB_SRC ]]; then
  ZLIB_SRC=$(cd "$ZLIB_SRC" && pwd -P)
  PREFIX_MAP="$PREFIX_MAP -ffile-prefix-map=$ZLIB_SRC=/room237-zlib-src"
fi

# 1. Configure compilers and wrappers (wrappers keep absolute prefix-map paths out of FFmpeg's FFMPEG_CONFIGURATION).
HAVE_NASM=false
command -v nasm >/dev/null 2>&1 && HAVE_NASM=true

DAV1D_MESON_EXTRA=()
FF_PLATFORM_FLAGS=()

case "$TARGET" in
  macos-arm64|macos-x86_64)
    ARCH=${TARGET#macos-}
    MINVER=13.0
    # Rewrite -lavcodec/-lavutil to -Wl,-reexport-* when linking macOS dylibs so QtMultimedia's
    # two-level namespace bindings to libavformat/libavcodec resolve cleanly.
    cat > "$WORK/bin/r237-cc" <<WRAP
#!/bin/bash
is_dylib=0
is_compile=0
for a in "\$@"; do
  case "\$a" in
    -dynamiclib) is_dylib=1 ;;
    -c) is_compile=1 ;;
  esac
done
args=(-arch $ARCH -mmacosx-version-min=$MINVER $PREFIX_MAP)
if (( is_dylib )); then
  for a in "\$@"; do
    case "\$a" in
      -lavcodec|-lavutil) args+=("-Wl,-reexport\$a") ;;
      *) args+=("\$a") ;;
    esac
  done
else
  args+=("\$@")
fi
(( is_compile )) && args+=(-Oz)
exec clang "\${args[@]}"
WRAP
    cat > "$WORK/bin/r237-cxx" <<WRAP
#!/bin/sh
exec clang++ -arch $ARCH -mmacosx-version-min=$MINVER $PREFIX_MAP "\$@"
WRAP
    chmod +x "$WORK/bin/r237-cc" "$WORK/bin/r237-cxx"
    export PATH="$WORK/bin:$PATH"

    if [[ $ARCH == arm64 ]]; then
      DAV1D_ASM=true
    elif [[ $HAVE_NASM == true ]]; then
      DAV1D_ASM=true
    else
      DAV1D_ASM=false
      FF_PLATFORM_FLAGS+=(--disable-x86asm)
    fi

    cat > "$WORK/dav1d-cross.ini" <<INI
[binaries]
c = 'r237-cc'
ar = 'ar'
strip = 'strip'

[built-in options]
c_args = ['-Oz']
c_link_args = ['-arch', '$ARCH', '-mmacosx-version-min=$MINVER']

[host_machine]
system = 'darwin'
cpu_family = '$([[ $ARCH == arm64 ]] && echo aarch64 || echo x86_64)'
cpu = '$ARCH'
endian = 'little'
INI
    DAV1D_MESON_EXTRA=(--cross-file "$WORK/dav1d-cross.ini" "-Denable_asm=$DAV1D_ASM")

    FF_PLATFORM_FLAGS+=(
      --enable-cross-compile --arch="$ARCH" --target-os=darwin
      --cc=r237-cc --cxx=r237-cxx --ar=ar --ranlib=ranlib --strip=strip
      --enable-zlib --enable-videotoolbox --enable-audiotoolbox
      --enable-hwaccel=h264_videotoolbox,hevc_videotoolbox,vp9_videotoolbox,av1_videotoolbox,mpeg4_videotoolbox,prores_videotoolbox
      "--extra-cflags=-Oz -ffunction-sections -fdata-sections"
      "--extra-ldflags=-Wl,-dead_strip"
    )
    ;;

  linux-x86_64)
    cat > "$WORK/bin/r237-cc" <<WRAP
#!/bin/sh
exec gcc $PREFIX_MAP "\$@"
WRAP
    cat > "$WORK/bin/r237-cxx" <<WRAP
#!/bin/sh
exec g++ $PREFIX_MAP "\$@"
WRAP
    chmod +x "$WORK/bin/r237-cc" "$WORK/bin/r237-cxx"
    export PATH="$WORK/bin:$PATH"

    if [[ $HAVE_NASM == true ]]; then
      DAV1D_ASM=true
    else
      DAV1D_ASM=false
      FF_PLATFORM_FLAGS+=(--disable-x86asm)
    fi

    DAV1D_MESON_EXTRA=("-Denable_asm=$DAV1D_ASM")
    export CC=r237-cc CXX=r237-cxx

    FF_PLATFORM_FLAGS+=(
      --arch=x86_64 --target-os=linux
      --cc=r237-cc --cxx=r237-cxx
      --enable-zlib
      "--extra-cflags=-Os -ffunction-sections -fdata-sections"
      "--extra-ldflags=-Wl,--gc-sections -Wl,--as-needed"
    )
    ;;

  windows-x86_64)
    if [[ -n ${LLVM_MINGW:-} ]]; then
      export PATH="$LLVM_MINGW/bin:$PATH"
    fi
    cat > "$WORK/bin/r237-cc" <<WRAP
#!/bin/sh
exec x86_64-w64-mingw32-clang $PREFIX_MAP "\$@"
WRAP
    cat > "$WORK/bin/r237-cxx" <<WRAP
#!/bin/sh
exec x86_64-w64-mingw32-clang++ $PREFIX_MAP "\$@"
WRAP
    chmod +x "$WORK/bin/r237-cc" "$WORK/bin/r237-cxx"
    export PATH="$WORK/bin:$PATH"

    if [[ $HAVE_NASM == true ]]; then
      DAV1D_ASM=true
    else
      DAV1D_ASM=false
      FF_PLATFORM_FLAGS+=(--disable-x86asm)
    fi

    cat > "$WORK/dav1d-cross.ini" <<INI
[binaries]
c = 'r237-cc'
ar = 'x86_64-w64-mingw32-ar'
strip = 'x86_64-w64-mingw32-strip'
windres = 'x86_64-w64-mingw32-windres'

[built-in options]
c_args = ['-Oz']

[host_machine]
system = 'windows'
cpu_family = 'x86_64'
cpu = 'x86_64'
endian = 'little'
INI
    DAV1D_MESON_EXTRA=(--cross-file "$WORK/dav1d-cross.ini" "-Denable_asm=$DAV1D_ASM")

    # Build static zlib for Windows (llvm-mingw has no system zlib).
    [[ -n $ZLIB_SRC && -d $ZLIB_SRC ]] || { echo "windows-x86_64 requires ZLIB_SRC" >&2; exit 2; }
    mkdir -p "$WORK/zlib-build"
    for f in adler32 compress crc32 deflate gzclose gzlib gzread gzwrite infback inffast inflate inftrees trees uncompr zutil; do
      r237-cc -Os -ffunction-sections -fdata-sections -c "$ZLIB_SRC/$f.c" -o "$WORK/zlib-build/$f.o"
    done
    x86_64-w64-mingw32-ar rcs "$WORK/ffbuild/_deps/lib/libz.a" "$WORK/zlib-build"/*.o
    cp "$ZLIB_SRC/zlib.h" "$ZLIB_SRC/zconf.h" "$WORK/ffbuild/_deps/include/"

    FF_PLATFORM_FLAGS+=(
      --enable-cross-compile --arch=x86_64 --target-os=mingw32
      --cross-prefix=x86_64-w64-mingw32-
      --cc=r237-cc --cxx=r237-cxx
      --ar=x86_64-w64-mingw32-ar --ranlib=x86_64-w64-mingw32-ranlib --strip=x86_64-w64-mingw32-strip
      --windres=x86_64-w64-mingw32-windres
      --enable-w32threads --disable-pthreads
      --enable-zlib --enable-d3d11va --enable-dxva2
      --enable-hwaccel=h264_d3d11va,h264_d3d11va2,hevc_d3d11va,hevc_d3d11va2,vp9_d3d11va,vp9_d3d11va2,av1_d3d11va,av1_d3d11va2,h264_dxva2,hevc_dxva2,vp9_dxva2,av1_dxva2
      "--extra-cflags=-Oz -ffunction-sections -fdata-sections -I_deps/include"
      "--extra-ldflags=-Wl,--gc-sections -L_deps/lib"
    )
    ;;

  *)
    echo "Unknown target: $TARGET" >&2
    exit 2
    ;;
esac

# 2. Build static libdav1d (BSD-2-Clause) for AV1 video & AVIF image decoding.
meson setup "$WORK/dav1d-build" "$SRC_DIR/dav1d" \
  --buildtype=minsize \
  --default-library=static \
  --prefix=/opt/room237-dav1d \
  --libdir=lib \
  -Denable_tools=false \
  -Denable_tests=false \
  -Denable_examples=false \
  -Denable_docs=false \
  -Dfuzzing_engine=none \
  -Dlogging=false \
  -Dtestdata_tests=false \
  "${DAV1D_MESON_EXTRA[@]}"

ninja -C "$WORK/dav1d-build" -j "$JOBS"
DESTDIR="$WORK/dav1d-stage" ninja -C "$WORK/dav1d-build" install
cp -R "$WORK/dav1d-stage/opt/room237-dav1d/include/"* "$WORK/ffbuild/_deps/include/"
cp "$WORK/dav1d-stage/opt/room237-dav1d/lib/libdav1d.a" "$WORK/ffbuild/_deps/lib/"
DAV1D_VER=$(sed -n 's/^Version: *//p' "$WORK/dav1d-stage/opt/room237-dav1d/lib/pkgconfig/dav1d.pc" | head -1)
cat > "$WORK/ffbuild/_deps/lib/pkgconfig/dav1d.pc" <<PC
prefix=\${pcfiledir}/../..
libdir=\${prefix}/lib
includedir=\${prefix}/include

Name: libdav1d
Description: AV1 decoding library
Version: ${DAV1D_VER:-1.5.5}
Libs: -L\${libdir} -ldav1d
Libs.private: $([[ $TARGET == windows-* ]] && echo "" || echo "-lpthread")
Cflags: -I\${includedir}
PC

# 3. Build minimal shared FFmpeg 7.1.5 (LGPL-2.1-or-later) + tiny ffmpeg CLI linked to those shared libs.
PKG_CONFIG_BIN=$(command -v pkg-config || command -v pkgconf)

DECODERS=(
  h264 hevc libdav1d av1 vp8 vp9
  mpeg4 mpeg2video mpeg1video msmpeg4v1 msmpeg4v2 msmpeg4v3
  wmv1 wmv2 wmv3 vc1 flv h263 h263i h263p
  mjpeg mjpegb prores theora qtrle rawvideo
  png webp gif bmp tiff apng
  aac aac_latm mp3 mp3float mp2 mp2float mp1 mp1float
  opus vorbis flac alac ac3 eac3 wmav1 wmav2 amrnb amrwb
  pcm_s16le pcm_s16be pcm_s24le pcm_s24be pcm_s32le pcm_s32be pcm_u8 pcm_f32le pcm_f32be pcm_alaw pcm_mulaw
  adpcm_ms adpcm_ima_qt adpcm_ima_wav adpcm_swf
  subrip ass movtext
)
DEMUXERS=(
  mov matroska avi flv ogg asf mpegps mpegts mpegvideo
  image2 image2pipe gif image_webp_pipe image_png_pipe image_jpeg_pipe image_bmp_pipe image_tiff_pipe image_gif_pipe
  mp3 aac wav flac m4v h264 hevc
)
PARSERS=(
  h264 hevc av1 vp8 vp9 mpeg4video mpegvideo mjpeg
  png webp gif bmp aac aac_latm mpegaudio opus vorbis flac ac3 vc1
)
BSFS=(
  h264_mp4toannexb hevc_mp4toannexb aac_adtstoasc extract_extradata
  av1_frame_split av1_frame_merge av1_metadata vp9_superframe_split null
)
ENCODERS=(pam png rawvideo wrapped_avframe pcm_s16le)
MUXERS=(null image2pipe rawvideo)
PROTOCOLS=(file pipe)
FILTERS=(scale format aformat null anull aresample transpose hflip vflip copy setpts fps buffer abuffer buffersink abuffersink)

join_csv() { local IFS=,; echo "$*"; }

cd "$WORK/ffbuild"
PKG_CONFIG_LIBDIR="$WORK/ffbuild/_deps/lib/pkgconfig" \
PKG_CONFIG_PATH="" \
"$SRC_DIR/ffmpeg/configure" \
  --prefix=/opt/room237-ffmpeg \
  --pkg-config="$PKG_CONFIG_BIN" \
  --pkg-config-flags="--static" \
  --disable-everything \
  --disable-doc \
  --disable-debug \
  --disable-avdevice \
  --disable-postproc \
  --disable-network \
  --disable-autodetect \
  --disable-iconv \
  --disable-bzlib \
  --disable-lzma \
  --disable-ffplay \
  --disable-ffprobe \
  --enable-ffmpeg \
  --enable-shared \
  --disable-static \
  --enable-small \
  --enable-pic \
  --enable-libdav1d \
  "--enable-decoder=$(join_csv "${DECODERS[@]}")" \
  "--enable-demuxer=$(join_csv "${DEMUXERS[@]}")" \
  "--enable-parser=$(join_csv "${PARSERS[@]}")" \
  "--enable-bsf=$(join_csv "${BSFS[@]}")" \
  "--enable-encoder=$(join_csv "${ENCODERS[@]}")" \
  "--enable-muxer=$(join_csv "${MUXERS[@]}")" \
  "--enable-protocol=$(join_csv "${PROTOCOLS[@]}")" \
  "--enable-filter=$(join_csv "${FILTERS[@]}")" \
  "${FF_PLATFORM_FLAGS[@]}"

make -j "$JOBS"
make install DESTDIR="$WORK/ffstage"

# 4. Stage clean SONAME files and rewrite macOS install names / rpaths.
rm -rf "$OUT_DIR/bin" "$OUT_DIR/lib"
mkdir -p "$OUT_DIR/bin" "$OUT_DIR/lib"
STAGE_ROOT="$WORK/ffstage/opt/room237-ffmpeg"

case "$TARGET" in
  macos-*)
    cp "$STAGE_ROOT/bin/ffmpeg" "$OUT_DIR/bin/ffmpeg"
    chmod 755 "$OUT_DIR/bin/ffmpeg"
    for lib in "$STAGE_ROOT"/lib/lib*.[0-9]*.dylib; do
      [[ -L $lib ]] && continue
      base=$(basename "$lib")
      # Extract libfoo.MAJOR.dylib
      soname=$(echo "$base" | sed -E 's/^(lib[^.]+\.[0-9]+)\..*\.dylib$/\1.dylib/')
      cp "$lib" "$OUT_DIR/lib/$soname"
      chmod 755 "$OUT_DIR/lib/$soname"
    done
    for lib in "$OUT_DIR"/lib/*.dylib; do
      soname=$(basename "$lib")
      install_name_tool -id "@rpath/$soname" "$lib"
      while read -r dep; do
        [[ -z $dep ]] && continue
        dep_base=$(basename "$dep")
        dep_so=$(echo "$dep_base" | sed -E 's/^(lib[^.]+\.[0-9]+)(\.[0-9]+)*\.dylib$/\1.dylib/')
        install_name_tool -change "$dep" "@loader_path/$dep_so" "$lib"
      done < <(otool -L "$lib" | awk '/\/opt\/room237-ffmpeg\/lib\//{print $1}')
      strip -x "$lib"
    done
    while read -r dep; do
      [[ -z $dep ]] && continue
      dep_base=$(basename "$dep")
      dep_so=$(echo "$dep_base" | sed -E 's/^(lib[^.]+\.[0-9]+)(\.[0-9]+)*\.dylib$/\1.dylib/')
      install_name_tool -change "$dep" "@rpath/$dep_so" "$OUT_DIR/bin/ffmpeg"
    done < <(otool -L "$OUT_DIR/bin/ffmpeg" | awk '/\/opt\/room237-ffmpeg\/lib\//{print $1}')
    install_name_tool -delete_rpath /opt/room237-ffmpeg/lib "$OUT_DIR/bin/ffmpeg" 2>/dev/null || true
    install_name_tool -add_rpath "@executable_path/../Frameworks" "$OUT_DIR/bin/ffmpeg"
    strip -x "$OUT_DIR/bin/ffmpeg"
    ln -sfn lib "$OUT_DIR/Frameworks"
    ;;

  linux-x86_64)
    cp "$STAGE_ROOT/bin/ffmpeg" "$OUT_DIR/bin/ffmpeg"
    chmod 755 "$OUT_DIR/bin/ffmpeg"
    for lib in "$STAGE_ROOT"/lib/lib*.so.[0-9]*; do
      [[ -L $lib ]] && continue
      soname=$(readelf -d "$lib" | sed -n 's/.*(SONAME).*\[\(.*\)\]/\1/p')
      [[ -n $soname ]] || soname=$(basename "$lib")
      cp "$lib" "$OUT_DIR/lib/$soname"
      chmod 755 "$OUT_DIR/lib/$soname"
      patchelf --set-rpath '$ORIGIN' "$OUT_DIR/lib/$soname"
      strip --strip-unneeded "$OUT_DIR/lib/$soname"
    done
    patchelf --set-rpath '$ORIGIN/../lib' "$OUT_DIR/bin/ffmpeg"
    strip --strip-all -R .comment -R .note "$OUT_DIR/bin/ffmpeg"
    ;;

  windows-x86_64)
    cp "$STAGE_ROOT/bin/ffmpeg.exe" "$OUT_DIR/bin/ffmpeg.exe"
    cp "$STAGE_ROOT"/bin/av*-[0-9]*.dll "$STAGE_ROOT"/bin/sw*-[0-9]*.dll "$OUT_DIR/bin/"
    x86_64-w64-mingw32-strip --strip-all "$OUT_DIR/bin/ffmpeg.exe"
    x86_64-w64-mingw32-strip --strip-unneeded "$OUT_DIR"/bin/*.dll
    ;;
esac

printf '%s\n' "$STAMP_HASH" > "$OUT_DIR/.built"
ls -lh "$OUT_DIR/bin" "$OUT_DIR/lib" 2>/dev/null || true
