#!/usr/bin/env bash
#
# ANGLE 本地构建（CMake 版，替代 gclient + GN）
#
# 平台：android / linux / ios
# 架构：arm64 / arm32 / x86 / x86_64
# 模式：release / debug / fastdebug
# 可选：设置 PERF_TRACK=true 或附带 --perf-track 启用性能追踪库 (perfetto + renderdoc)
#
# 与旧版 local_build.bash 的区别：
#   * 不再使用 gclient / depot_tools / GN；
#   * 依赖由 scripts/gen_cmake.py 内置的 fetch_deps 从 GitHub 镜像按需拉取
#     （googlesource 不可达时仍可构建）；
#   * 构建文件由 scripts/gen_cmake.py 从 ANGLE 的 GN 定义和 args.gn 属性自动生成；
#   * 产物输出到 <repo>/../build/<platform>-<arch>[-<mode>]。
#
# 用法：
#   ./local_build.bash                       # 交互式
#   ./local_build.bash android arm64 release # 参数式
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

# ---------- 可配置项 ----------
NDK_ROOT="${NDK_ROOT:-/home/aaaapai/项目/OpenJDK-Builder/android-ndk}"
OUTPUT_ROOT="${OUTPUT_ROOT:-$(cd "$SCRIPT_DIR/.." && pwd)/build}"
_NPROC="$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
JOBS="${JOBS:-$(( _NPROC + 2 ))}"
SKIP_DEPS="${SKIP_DEPS:-0}"
# libcxx unstable（bundled libc++）需要 sparse 拉取 llvm-project 源码，本地较慢，
# 默认关闭使用工具链自带 libc++；需要时 ANGLE_LIBCXX_UNSTABLE=true 开启。
# GitHub Actions 由 workflow 输入 libcxx_unstable 控制（默认开启）。
ANGLE_LIBCXX_UNSTABLE="${ANGLE_LIBCXX_UNSTABLE:-false}"
export ANGLE_LIBCXX_UNSTABLE

# ---------- 参数 ----------
if [ $# -ge 1 ]; then
  PLATFORM="$1"; shift
else
  echo "======================================"
  echo "     ANGLE 本地构建脚本 (CMake)"
  echo "======================================"
  echo ""
  echo "选择平台:"
  echo "  1) android"
  echo "  2) linux"
  echo "  3) ios"
  read -rp "输入编号 [1]: " _n
  PLATFORM="${_n:-1}"
  case "$PLATFORM" in
    1) PLATFORM=android ;;
    2) PLATFORM=linux ;;
    3) PLATFORM=ios ;;
    *) echo "无效选项"; exit 1 ;;
  esac
fi

if [ $# -ge 1 ]; then
  ARCH="$1"; shift
else
  echo ""
  case "$PLATFORM" in
    android)
      echo "选择 Android 架构:"
      echo "  1) arm64   2) arm32   3) x86   4) x86_64"
      read -rp "输入编号 [1]: " _n
      ARCH="${_n:-1}"
      case "$ARCH" in
        1) ARCH=arm64 ;; 2) ARCH=arm32 ;; 3) ARCH=x86 ;; 4) ARCH=x86_64 ;;
        *) echo "无效选项"; exit 1 ;;
      esac
      ;;
    linux) ARCH=x86_64; echo "Linux 架构固定为 x86_64" ;;
    ios)
      echo "选择 iOS 架构:"
      echo "  1) arm64   2) arm64e   3) x86_64"
      read -rp "输入编号 [1]: " _n
      ARCH="${_n:-1}"
      case "$ARCH" in
        1) ARCH=arm64 ;; 2) ARCH=arm64e ;; 3) ARCH=x86_64 ;;
        *) echo "无效选项"; exit 1 ;;
      esac
      ;;
    *) echo "无效平台"; exit 1 ;;
  esac
fi

if [ $# -ge 1 ]; then
  MODE="$1"; shift
else
  echo ""
  echo "选择构建模式:"
  echo "  1) release   2) debug   3) fastdebug"
  read -rp "输入编号 [1]: " _n
  MODE="${_n:-1}"
  case "$MODE" in
    1) MODE=release ;; 2) MODE=debug ;; 3) MODE=fastdebug ;;
    release|debug|fastdebug) ;;
    *) echo "无效选项"; exit 1 ;;
  esac
fi

PERF_TRACK_FLAG=()
while [ $# -ge 1 ]; do
  case "$1" in
    --perf-track) PERF_TRACK_FLAG=(--perf-track); shift ;;
    *) echo "未知参数: $1"; exit 1 ;;
  esac
done
if [ "${PERF_TRACK:-}" = "true" ] || [ "${PERF_TRACK:-}" = "1" ]; then
  PERF_TRACK_FLAG=(--perf-track)
fi

OUT_DIR="${OUTPUT_ROOT}/${PLATFORM}-${ARCH}"
[ "$MODE" != "release" ] && OUT_DIR="${OUT_DIR}-${MODE}"

echo ""
echo "构建配置:"
echo "  平台:   $PLATFORM"
echo "  架构:   $ARCH"
echo "  模式:   $MODE"
echo "  输出:   $OUT_DIR"
echo ""

# ---------- 工具检查 ----------
command -v cmake >/dev/null || { echo "缺少 cmake"; exit 1; }
command -v ninja >/dev/null || { echo "缺少 ninja"; exit 1; }
command -v python3 >/dev/null || { echo "缺少 python3"; exit 1; }
if [ "$PLATFORM" = "android" ] && [ ! -f "$NDK_ROOT/build/cmake/android.toolchain.cmake" ]; then
  echo "找不到 NDK: $NDK_ROOT"
  echo "可用 NDK_ROOT=<path> 指定"
  exit 1
fi
if [ "$PLATFORM" = "ios" ] && [ "$(uname -s)" != "Darwin" ]; then
  echo "iOS 构建需要 macOS + Xcode"
  exit 1
fi

# ---------- 生成 CMakeLists（内部按需拉取依赖） ----------
echo ">>> 生成 CMakeLists.txt..."
mkdir -p "$OUT_DIR"
SKIP_DEPS="$SKIP_DEPS" NDK_ROOT="$NDK_ROOT" ANGLE_LIBCXX_UNSTABLE="$ANGLE_LIBCXX_UNSTABLE" \
  python3 scripts/gen_cmake.py \
  --platform "$PLATFORM" --arch "$ARCH" --mode "$MODE" \
  --libcxx-unstable "$ANGLE_LIBCXX_UNSTABLE" \
  "${PERF_TRACK_FLAG[@]}" \
  --out "$OUT_DIR/CMakeLists.txt"

# ---------- 配置 ----------
echo ">>> CMake 配置..."
OBJ_DIR="$OUT_DIR/obj"
mkdir -p "$OBJ_DIR"
cd "$OBJ_DIR"

CMAKE_BUILD_TYPE=Release
if [ "$MODE" = "debug" ] || [ "$MODE" = "fastdebug" ]; then
  CMAKE_BUILD_TYPE=Debug
fi

if [ "$PLATFORM" = "android" ]; then
  ANDROID_STL="c++_static"
  if grep -q '^# ANGLE_USE_CUSTOM_LIBCXX=1$' "$OUT_DIR/CMakeLists.txt"; then
    ANDROID_STL="none"
  fi
  case "$ARCH" in
    arm64)  ABI=arm64-v8a ;;
    arm32)  ABI=armeabi-v7a ;;
    x86)    ABI=x86 ;;
    x86_64) ABI=x86_64 ;;
  esac
  cmake \
    -DCMAKE_TOOLCHAIN_FILE="$NDK_ROOT/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI="$ABI" \
    -DANDROID_PLATFORM=android-26 \
    -DANDROID_STL="$ANDROID_STL" \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DANGLE_SRC_DIR="$SCRIPT_DIR" \
    -DPERF_TRACK="$([ ${#PERF_TRACK_FLAG[@]} -gt 0 ] && echo ON || echo OFF)" \
    -G Ninja ..
elif [ "$PLATFORM" = "ios" ]; then
  if [ "$ARCH" = "x86_64" ]; then
    SDK_NAME=iphonesimulator
  else
    SDK_NAME=iphoneos
  fi
  SYSROOT="$(xcrun --sdk "$SDK_NAME" --show-sdk-path)"
  cmake \
    -DCMAKE_SYSTEM_NAME=iOS \
    -DCMAKE_OSX_SYSROOT="$SYSROOT" \
    -DCMAKE_OSX_DEPLOYMENT_TARGET=12.0 \
    -DCMAKE_OSX_ARCHITECTURES="$ARCH" \
    -DCMAKE_XCODE_ATTRIBUTE_ONLY_ACTIVE_ARCH=NO \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DANGLE_SRC_DIR="$SCRIPT_DIR" \
    -DPERF_TRACK="$([ ${#PERF_TRACK_FLAG[@]} -gt 0 ] && echo ON || echo OFF)" \
    -G Ninja ..
else
  if [ "$PLATFORM" = "linux" ]; then
    CLANG_BIN="${ANGLE_CLANG:-clang}"
    CLANGXX_BIN="${ANGLE_CLANGXX:-clang++}"
    if ! command -v "$CLANG_BIN" >/dev/null || ! command -v "$CLANGXX_BIN" >/dev/null; then
      echo "Linux 构建仅支持 Clang/LLVM + llvm libc++，未找到 $CLANG_BIN / $CLANGXX_BIN"
      exit 1
    fi
    COMPILER_ARGS=(-DCMAKE_C_COMPILER="$CLANG_BIN" -DCMAKE_CXX_COMPILER="$CLANGXX_BIN")
  else
    COMPILER_ARGS=()
  fi
  cmake \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    "${COMPILER_ARGS[@]}" \
    -DANGLE_SRC_DIR="$SCRIPT_DIR" \
    -DPERF_TRACK="$([ ${#PERF_TRACK_FLAG[@]} -gt 0 ] && echo ON || echo OFF)" \
    -G Ninja ..
fi

# ---------- 编译 ----------
echo ">>> 编译 (-j$JOBS)..."
t0=$SECONDS
cmake --build . -j "$JOBS"
echo ">>> 编译耗时: $((SECONDS-t0))s"

# ---------- 产物 ----------
echo ""
echo "======================================"
echo "  构建完成: $OUT_DIR"
echo "======================================"
find "$OUT_DIR" -maxdepth 3 \( -name "*.so" -o -name "*.a" \) 2>/dev/null | while read -r f; do
  printf "  %-70s %s\n" "$f" "$(du -h "$f" | cut -f1)"
done
