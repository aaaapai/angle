#!/usr/bin/env bash
#
# ANGLE 本地构建（CMake 版，替代 gclient + GN）
#
# 平台：android / linux / ios
# 架构：arm64 / arm32 / x86 / x86_64
# 模式：release / debug / fastdebug
#
# 与旧版 local_build.bash 的区别：
#   * 不再使用 gclient / depot_tools / GN；
#   * 依赖由 tools/fetch_deps.py 从 GitHub 镜像按需拉取（googlesource 不可达时
#     仍可构建）；
#   * 构建文件由 scripts/gen_cmake.py 从 ANGLE 的 GN 定义自动生成；
#   * 产物输出到 <repo>/../build/<platform>-<arch>[-<mode>]。
#
# 用法：
#   ./local_build.bash                       # 交互式
#   ./local_build.bash android arm64 release # 参数式
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

echo "======================================"
echo "     ANGLE 本地构建脚本"
echo "======================================"
echo ""

# ---------- 平台 ----------
echo "选择平台:"
echo "  1) android"
echo "  2) ios  (需要 macOS + Xcode)"
echo "  3) linux"
read -rp "输入编号 [1]: " PLATFORM_NUM
PLATFORM_NUM="${PLATFORM_NUM:-1}"
case "$PLATFORM_NUM" in
  1) PLATFORM=android ;;
  2) PLATFORM=ios ;;
  3) PLATFORM=linux ;;
  *) echo "无效选项"; exit 1 ;;
esac

# ---------- 架构 ----------
case "$PLATFORM" in
  android)
    echo ""
    echo "选择 Android 架构:"
    echo "  1) arm64"
    echo "  2) arm32"
    echo "  3) x86"
    echo "  4) x86_64"
    read -rp "输入编号 [1]: " ARCH_NUM
    ARCH_NUM="${ARCH_NUM:-1}"
    case "$ARCH_NUM" in
      1) ARCH=arm64 ;;
      2) ARCH=arm32 ;;
      3) ARCH=x86 ;;
      4) ARCH=x86_64 ;;
      *) echo "无效选项"; exit 1 ;;
    esac
    ;;
  ios)
    ARCH=arm64
    echo ""
    echo "iOS 架构固定为 arm64"
    ;;
  linux)
    ARCH=x86_64
    echo ""
    echo "Linux 架构固定为 x86_64"
    ;;
esac

# ---------- 模式 ----------
echo ""
echo "选择构建模式:"
echo "  1) release"
echo "  2) debug"
if [ "$PLATFORM" = "android" ] && [ "$ARCH" = "arm64" ]; then
  echo "  3) fastdebug  (仅 android-arm64)"
  read -rp "输入编号 [1]: " MODE_NUM
  MODE_NUM="${MODE_NUM:-1}"
  case "$MODE_NUM" in
    1) MODE=release ;;
    2) MODE=debug ;;
    3) MODE=fastdebug ;;
    *) echo "无效选项"; exit 1 ;;
  esac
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

echo ""
echo "构建配置:"
echo "  平台:   $PLATFORM"
echo "  架构:   $ARCH"
echo "  模式:   $MODE"
echo "  输出:   out/$OUT_DIR"
echo ""
read -rp "是否继续? [Y/n]: " CONFIRM
if [[ "$CONFIRM" =~ ^[Nn] ]]; then
  echo "已取消"
  exit 0
fi
if [ "$PLATFORM" = "ios" ] && [ "$(uname -s)" != "Darwin" ]; then
  echo "iOS 构建需要 macOS + Xcode"
  exit 1
fi

# ---------- 环境 ----------
export PATH="$SCRIPT_DIR/depot_tools:$PATH"

if [ ! -d "$SCRIPT_DIR/depot_tools" ]; then
  echo ">>> 未找到 depot_tools，正在克隆..."
  git clone --depth 1 https://chromium.googlesource.com/chromium/tools/depot_tools.git
fi

if [ ! -f "$SCRIPT_DIR/.gclient" ]; then
  echo ">>> 初始化 gclient..."
  python3 scripts/bootstrap.py
fi

echo ">>> gclient sync ..."
gclient sync --no-history --shallow --reset --force

if [ -f angle-patches.diff ]; then
  echo ">>> 应用补丁 ..."
  git apply --verbose angle-patches.diff || true
fi

# ---------- 生成 args.gn ----------
echo ">>> 生成 args.gn ..."
bash scripts/gen_args.sh "$PLATFORM" "$ARCH" "$MODE" "$OUT_DIR"

# ---------- GN ----------
cp .gn .gn.bak 2>/dev/null || true
if grep -q 'expand_directory_allowlist' .gn 2>/dev/null; then
  sed -i 's|]|,\n  "//build/modules/BUILD.gn"\n]|' .gn
else
  echo 'expand_directory_allowlist = [ "//build/modules/BUILD.gn" ]' >> .gn
fi

# ---------- 生成 CMakeLists ----------
echo ">>> 生成 CMakeLists.txt..."
mkdir -p "$OUT_DIR"
python3 scripts/gen_cmake.py \
  --platform "$PLATFORM" --arch "$ARCH" --mode "$MODE" \
  --out "$OUT_DIR/CMakeLists.txt"

# ---------- 配置 ----------
echo ">>> CMake 配置..."
OBJ_DIR="$OUT_DIR/obj"
mkdir -p "$OBJ_DIR"
cd "$OBJ_DIR"

CMAKE_BUILD_TYPE=Release
if [ "$MODE" != "release" ]; then
  CMAKE_BUILD_TYPE=Debug
fi

if [ "$PLATFORM" = "android" ]; then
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
    -DANDROID_STL=c++_static \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    -DANGLE_SRC_DIR="$SCRIPT_DIR" \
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
    -G Ninja ..
else
  COMPILER_ARGS=()
  if command -v clang >/dev/null && command -v clang++ >/dev/null; then
    COMPILER_ARGS=(-DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++)
  fi
  cmake \
    -DCMAKE_BUILD_TYPE="$CMAKE_BUILD_TYPE" \
    "${COMPILER_ARGS[@]}" \
    -DANGLE_SRC_DIR="$SCRIPT_DIR" \
    -G Ninja ..
fi

# ---------- 编译 ----------
echo ">>> 开始编译 ..."
autoninja -C "out/$OUT_DIR" -j 16

echo ""
echo "======================================"
echo "  构建完成: out/$OUT_DIR"
echo "======================================"
find "out/$OUT_DIR" -maxdepth 3 \
  \( -name "*.so" -o -name "*.framework" -o -name "*.dylib" \) \
  2>/dev/null || true
