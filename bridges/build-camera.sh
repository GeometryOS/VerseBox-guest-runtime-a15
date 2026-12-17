#!/bin/sh
# A15 AIDL camera provider. It replaces the image's virtual_camera service so
# camera frames come from the instance host socket and never require guest GL.
#
# Output: bridges/bin/camera-provider
#   - AIDL camera provider/device/session generated from vendor/camera/aidl
#   - guest CPU conversion of NV21 into YUV_420_888, RGBA and JPEG blobs
#   - host camera control/events through HostDeviceTransport.cpp
set -eu
: "${MODULE:=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)}"
. "$(dirname -- "$0")/compile.sh"

case "$(uname -s 2>/dev/null || echo Linux)" in
    MINGW*|MSYS*|CYGWIN*) AIDL_EXE=.exe ;;
    *) AIDL_EXE= ;;
esac
SDK_PATH=${ANDROID_HOME:-${ANDROID_SDK_ROOT:-C:/Users/22437/AppData/Local/Android/Sdk}}
if [ -z "${AIDL:-}" ]; then AIDL=$(command -v aidl 2>/dev/null || true); fi
for candidate in "$AIDL" "$SDK_PATH/build-tools/35.0.0/aidl$AIDL_EXE" \
                 "$SDK_PATH/build-tools/36.0.0/aidl$AIDL_EXE" \
                 "$SDK_PATH/build-tools/37.0.0/aidl$AIDL_EXE"; do
    if [ -n "$candidate" ] && [ -x "$candidate" ]; then AIDL=$candidate; break; fi
done
: "${AIDL:=}"
AIDL_SRC="$MODULE/vendor/camera/aidl"
AIDL_OUT="$OUT/generated/camera-aidl"
NDK_HDR="$MODULE/vendor/hidl/ndk"
FMQ="$MODULE/vendor/fmq/include"
CAMERA_INC="$MODULE/vendor/camera/include"
IMG="$MODULE/rootfs/system/lib64"
OBJ="$OUT/obj/camera"

mkdir -p "$OBJ/aidl" "$OUT/bin" "$AIDL_OUT"
test -f "$RT/build/lib/libc.so" || { echo "run build-libc.sh first" >&2; exit 1; }

# Recompile the generated AIDL objects only when a declaration changes. The
# compiler still regenerates headers every run; a declaration hash guards the
# object cache so an incremental bridge build does not spend minutes in clang.
AIDL_HASH=$(cd "$AIDL_SRC" && find android -name '*.aidl' | LC_ALL=C sort | \
    while IFS= read -r path; do sha256sum "$path"; done | sha256sum | cut -d' ' -f1)
AIDL_STAMP="$OBJ/aidl/.sources.sha256"
rebuild_aidl=0
if [ ! -f "$AIDL_STAMP" ] || [ "$(cat "$AIDL_STAMP" 2>/dev/null || true)" != "$AIDL_HASH" ]; then
    rebuild_aidl=1
    rm -rf "$OBJ/aidl"
    mkdir -p "$OBJ/aidl"
fi
test -x "$AIDL" || { echo "aidl compiler not found: $AIDL (set AIDL=...)" >&2; exit 1; }
test -f "$IMG/libnativewindow.so" || { echo "missing A15 libnativewindow.so" >&2; exit 1; }
test -f "$IMG/libcamera_metadata.so" || { echo "missing A15 libcamera_metadata.so" >&2; exit 1; }

case "$(uname -s 2>/dev/null || echo Linux)" in
    MINGW*|MSYS*|CYGWIN*) SEP='\'; win() { if command -v cygpath >/dev/null 2>&1; then cygpath -w "$1"; else printf '%s' "$1"; fi; } ;;
    *) SEP='/'; win() { printf '%s' "$1"; } ;;
esac
SRC_W=$(win "$AIDL_SRC")
OUT_W=$(win "$AIDL_OUT")
aidl_inputs=
for src in "$AIDL_SRC"/android/*/*/*/*.aidl "$AIDL_SRC"/android/*/*/*/*/*.aidl \
           "$AIDL_SRC"/android/*/*.aidl "$AIDL_SRC"/android/*/*/*.aidl; do
    [ -f "$src" ] || continue
    aidl_inputs="$aidl_inputs $(win "$src")"
done
MSYS2_ARG_CONV_EXCL='*' "$AIDL" --lang=ndk --structured --stability=vintf -v 3 --min_sdk_version=35 \
    -I"$SRC_W" -h"$OUT_W" -o"$OUT_W" $aidl_inputs

aidl_objects=
for source in $(find "$AIDL_OUT/android" -name '*.cpp' | sort); do
    rel=${source#"$AIDL_OUT"/}
    object="$OBJ/aidl/${rel%.cpp}.o"
    if [ "$rebuild_aidl" = 0 ] && [ -f "$object" ]; then
        aidl_objects="$aidl_objects $object"
        continue
    fi
    mkdir -p "$(dirname "$object")"
    platform_compile "$source" "$object" -I"$AIDL_OUT" -I"$NDK_HDR/include_ndk" \
        -I"$NDK_HDR/include_cpp" -I"$NDK_HDR/include_platform" -I"$FMQ"
    aidl_objects="$aidl_objects $object"
done
if [ "$rebuild_aidl" = 1 ]; then printf '%s\n' "$AIDL_HASH" > "$AIDL_STAMP"; fi

platform_compile "$MODULE/vendor/native/HostDeviceTransport.cpp" "$OBJ/host-device-transport.o" \
    -I"$MODULE/vendor/native"
platform_compile "$MODULE/vendor/native/CameraAidlProvider.cpp" "$OBJ/camera-provider.o" \
    -I"$MODULE/vendor/native" -I"$AIDL_OUT" -I"$NDK_HDR/include_ndk" \
    -I"$NDK_HDR/include_cpp" -I"$NDK_HDR/include_platform" -I"$FMQ" -I"$CAMERA_INC"

crt_pie
builtins=$(clang --target=$TARGET --print-libgcc-file-name)
ld.lld -pie -e _start -dynamic-linker /system/bin/linker64 \
    -z now -z relro -z max-page-size=4096 --no-undefined --exclude-libs ALL \
    "$OUT/obj/crt/crtbegin.o" "$OBJ/camera-provider.o" "$OBJ/host-device-transport.o" \
    $aidl_objects "$IMG/libbinder_ndk.so" "$IMG/libnativewindow.so" \
    "$IMG/libcamera_metadata.so" "$IMG/libfmq.so" "$IMG/liblog.so" \
    "$IMG/libcutils.so" "$IMG/libutils.so" \
    "$LIBCXX" "$LIBC" "$LIBM" "$LIBDL" "$LINKER" "$builtins" \
    "$OUT/obj/crt/crtend.o" -o "$OUT/bin/camera-provider"
llvm-readelf -hlWd "$OUT/bin/camera-provider" > "$OUT/bin/camera-provider.elf.txt"
llvm-nm -u "$OUT/bin/camera-provider" > "$OUT/bin/camera-provider.undefined.txt"
echo "camera: $OUT/bin/camera-provider"
