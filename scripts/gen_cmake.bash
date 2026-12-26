#!/usr/bin/env bash
# ANGLE CMake 构建生成器（bash 实现）
# 流程：gen_args.sh 合并属性 -> 读取 GN/gni 属性 -> fetch_deps -> gen_cmake/add_flags
set -euo pipefail
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

PLATFORM=android
ARCH=arm64
MODE=release
OUT="$REPO_ROOT/build/CMakeLists.txt"
ENABLE_CL=0
FRAME_CAPTURE=0
while [ $# -gt 0 ]; do
  case "$1" in
    --platform) PLATFORM="$2"; shift 2 ;;
    --arch) ARCH="$2"; shift 2 ;;
    --mode) MODE="$2"; shift 2 ;;
    --out) OUT="$2"; shift 2 ;;
    --enable-cl) ENABLE_CL=1; shift ;;
    --frame-capture) FRAME_CAPTURE=1; shift ;;
    -h|--help) echo "usage: $0 --platform android|linux|ios --arch ARCH --mode release|debug|fastdebug --out CMakeLists.txt"; exit 0 ;;
    *) echo "未知参数: $1" >&2; exit 1 ;;
  esac
done
case "$MODE" in release|debug|fastdebug) ;; *) echo "未知模式: $MODE" >&2; exit 1 ;; esac
case "$PLATFORM" in android|linux|ios) ;; *) echo "未知平台: $PLATFORM" >&2; exit 1 ;; esac
case "$ARCH" in arm64|arm64e|arm32|x86|x86_64) ;; *) echo "未知架构: $ARCH" >&2; exit 1 ;; esac

# ---------- 属性表 ----------
declare -A PROPS=()
declare -a GN_FILES=()
read_gn_files() {
  # 列出 ANGLE 自身构建定义用到的 gn / gni 文件（跳过 third_party / out）
  mapfile -t GN_FILES < <(find . -maxdepth 4 \
    \( -path ./third_party -o -path ./out -o -path ./build -o -path ./.git \) -prune -o \
    -type f \( -name '*.gn' -o -name '*.gni' \) -print | sed 's#^\./##' | sort)
}
read_properties() {
  local prop_out="out/_cmake_props_${PLATFORM}_${ARCH}_${MODE}_$$"
  bash scripts/gen_args.sh "$PLATFORM" "$ARCH" "$MODE" "${prop_out#out/}" >/dev/null
  awk '
    function trim(s){ sub(/#.*/,"",s); gsub(/^[ \t]+|[ \t]+$/,"",s); return s }
    function emit(k,v){ gsub(/[\r\n]+/," ",v); print k "\t" v }
    function list_items(buf,   out,s,item){
      out=""; s=buf
      while (match(s, /"([^"\\]|\\.)*"/)) {
        item=substr(s,RSTART+1,RLENGTH-2)
        gsub(/\\"/,"\"",item); gsub(/\\\\/,"\\",item)
        out=(out==""?item:out "\034" item)
        s=substr(s,RSTART+RLENGTH)
      }
      return out
    }
    {
      line=$0
      if (inlist) {
        buf=buf "\n" line
        if (line ~ /\]/) { inlist=0; emit(curk,list_items(buf)); curk=""; buf="" }
        next
      }
      t=trim(line); if (t=="") next
      pos=index(t,"="); if (pos==0) next
      k=trim(substr(t,1,pos-1)); v=trim(substr(t,pos+1))
      if (v ~ /^\[/ && v !~ /\]/) { curk=k; inlist=1; buf=line; next }
      if (v ~ /^\[/) { emit(k,list_items(v)); next }
      if (v=="true" || v=="false") { emit(k,v); next }
      if (v ~ /^".*"$/) v=substr(v,2,length(v)-2)
      emit(k,v)
    }
  ' "$prop_out/args.gn" > "$prop_out/props.tsv"
  while IFS=$'\t' read -r k v; do PROPS["$k"]="$v"; done < "$prop_out/props.tsv"
  rm -rf "$prop_out"
  # 从 GN 文件补充默认属性（args.gn 未提供时生效）
  read_gn_files
  local ndk
  ndk=$(grep -rhoE 'android_ndk_api_level[[:space:]]*=[[:space:]]*[0-9]+' "${GN_FILES[@]}" 2>/dev/null | head -1 | grep -oE '[0-9]+$' || true)
  : "${PROPS[android_ndk_api_level]:=${ndk:-26}}"
  : "${PROPS[target_os]:=$PLATFORM}"
}
prop() { local k="$1" d="${2:-}"; if [ -n "${PROPS[$k]+x}" ]; then printf '%s' "${PROPS[$k]}"; else printf '%s' "$d"; fi; }
pbool() { [ "$(prop "$1" "${2:-false}")" = "true" ]; }
plist() { local v; v="$(prop "$1" "")"; [ -n "$v" ] && tr '\034' '\n' <<<"$v" || true; }

read_properties

# 后端开关（依据 args.gn 属性；D3D11 不支持；CL/WGPU 依赖未默认拉取，除非 --enable-cl）
EN_VULKAN=0; pbool angle_enable_vulkan true && EN_VULKAN=1
EN_METAL=0; pbool angle_enable_metal false && EN_METAL=1
EN_MSL=0; pbool angle_enable_msl false && EN_MSL=1
EN_GL=0; pbool angle_enable_gl true && EN_GL=1
[ "$PLATFORM" = ios ] && [ -z "${PROPS[angle_enable_gl]+x}" ] && EN_GL=0
EN_GLSL=0; pbool angle_enable_glsl true && EN_GLSL=1
EN_ESSL=0; pbool angle_enable_essl true && EN_ESSL=1
EN_CL=0
if [ "$ENABLE_CL" = 1 ]; then EN_CL=1; elif pbool angle_enable_cl false; then echo "[gen_cmake] [warn] angle_enable_cl=true 但 CMake 构建未拉取 OpenCL 依赖，已忽略（可加 --enable-cl）" >&2; fi
if pbool angle_enable_wgpu false; then echo "[gen_cmake] [warn] WebGPU 后端未接入 CMake 构建，已忽略" >&2; fi
if pbool angle_enable_d3d11 false; then echo "[gen_cmake] [warn] 不支持 D3D11 后端，已忽略" >&2; fi
[ "$PLATFORM" != ios ] && { EN_METAL=0; EN_MSL=0; }
[ "$PLATFORM" = ios ] && pbool angle_enable_metal false && EN_METAL=1
[ "$PLATFORM" = ios ] && pbool angle_enable_msl false && EN_MSL=1
boolv() { [ "$1" = 1 ] && echo 1 || echo 0; }

# ---------- 依赖 ----------
fetch_deps() {
  if [ "${SKIP_DEPS:-0}" = "1" ]; then
    echo ">>> 跳过依赖拉取 (SKIP_DEPS=1)"
    return 0
  fi
  echo ">>> 拉取依赖 (GitHub 镜像)..."
  if ! python3 tools/fetch_deps.py --platform "$PLATFORM" --arch "$ARCH" --mode "$MODE"; then
    echo "[gen_cmake] [warn] 部分依赖拉取失败，继续生成（缺失项会在编译/配置阶段报错）" >&2
  fi
}
fetch_deps

# ---------- 源文件收集 ----------
declare -a ANGLE_SOURCES=()
declare -A SEEN=()
add_source() {
  local f="$1"
  [ -f "$REPO_ROOT/$f" ] || return 0
  if [ -z "${SEEN[$f]+x}" ]; then SEEN["$f"]=1; ANGLE_SOURCES+=("$f"); fi
}
skip_by_platform() {
  local rel="$1" base="$2"
  [ "$base" = "vk_android_utils.cpp" ] && return 0
  # 目录级排除
  local -a ex=()
  case "$PLATFORM" in
    android) ex=(src/common/gl/cgl/ src/libANGLE/renderer/gl/glx/ src/libANGLE/renderer/gl/wgl/ src/libANGLE/renderer/gl/cgl/ src/libANGLE/renderer/vulkan/linux/ src/libANGLE/renderer/vulkan/mac/ src/libANGLE/renderer/vulkan/win32/ src/libANGLE/renderer/vulkan/fuchsia/ src/libANGLE/renderer/vulkan/null/ src/libANGLE/renderer/metal/ src/libANGLE/renderer/d3d/) ;;
    linux)   ex=(src/common/gl/cgl/ src/libANGLE/renderer/gl/cgl/ src/libANGLE/renderer/gl/wgl/ src/libANGLE/renderer/gl/android/ src/libANGLE/renderer/vulkan/android/ src/libANGLE/renderer/vulkan/mac/ src/libANGLE/renderer/vulkan/win32/ src/libANGLE/renderer/vulkan/fuchsia/ src/libANGLE/renderer/vulkan/null/ src/libANGLE/renderer/metal/ src/libANGLE/renderer/d3d/) ;;
    ios)     ex=(src/common/gl/cgl/ src/libANGLE/renderer/vulkan/linux/ src/libANGLE/renderer/vulkan/win32/ src/libANGLE/renderer/vulkan/fuchsia/ src/libANGLE/renderer/vulkan/null/ src/libANGLE/renderer/d3d/ src/libANGLE/renderer/null/ src/libANGLE/renderer/gl/) ;;
  esac
  local p
  for p in "${ex[@]}"; do
    [[ "$rel" == "$p"* ]] && return 1
  done
  # 后端/属性裁剪
  case "$rel" in
    src/libANGLE/renderer/vulkan/*) [ "$EN_VULKAN" = 1 ] || return 1 ;;
    src/libANGLE/renderer/metal/*)  { [ "$EN_METAL" = 1 ] || [ "$EN_MSL" = 1 ]; } || return 1 ;;
    src/libANGLE/renderer/gl/*)     [ "$EN_GL" = 1 ] || return 1 ;;
    src/compiler/translator/spirv/*) [ "$EN_VULKAN" = 1 ] || return 1 ;;
    src/compiler/translator/msl/*)   { [ "$EN_METAL" = 1 ] || [ "$EN_MSL" = 1 ]; } || return 1 ;;
    src/compiler/translator/glsl/*)  { [ "$EN_GLSL" = 1 ] || [ "$EN_MSL" = 1 ]; } || return 1 ;;
    src/compiler/translator/essl/*)  [ "$EN_ESSL" = 1 ] || return 1 ;;
    src/compiler/translator/glsl_apple/*) [ "$PLATFORM" = ios ] || return 1 ;;
  esac
  if [ "$EN_CL" = 0 ]; then
    case "$rel" in
      */renderer/cl/*|*clspv*|*capture_cl_autogen*|*PackedCLEnums*) return 1 ;;
    esac
    case "$base" in CL*.cpp|cl_*.cpp|vk_cl_*) return 1 ;; esac
  fi
  # 不支持的编译器后端 / 可选特性
  case "$rel" in
    src/compiler/fuzz/*|src/compiler/translator/hlsl/*|src/compiler/translator/tree_ops/hlsl/*) return 1 ;;
    src/compiler/translator/wgsl/*|src/compiler/translator/tree_ops/wgsl/*) return 1 ;;
    src/compiler/translator/tree_ops/msl/*) { [ "$EN_METAL" = 1 ] || [ "$EN_MSL" = 1 ]; } || return 1 ;;
    src/compiler/translator/tree_ops/glsl/apple/*) [ "$PLATFORM" = ios ] || return 1 ;;
    src/compiler/translator/ir/src/*.cpp)
      pbool angle_ir false || return 1 ;;
  esac
  if [ "$FRAME_CAPTURE" = 0 ]; then
    case "$rel" in
      *frame_capture_binary_data*|*frame_capture_utils*|*frame_capture_shared*) return 1 ;;
    esac
  fi
  # 平台文件名后缀标记
  case "$base" in
    *_ios*|*_mac*|*_apple*) [ "$PLATFORM" = ios ] || return 1 ;;
    *_win*|*_windows*|*_win32*|*_d3d*|*_dxgi*|*_fuchsia*|*_chromeos*|d3d*|dxgi_*) return 1 ;;
    *_android*) [ "$PLATFORM" = android ] || return 1 ;;
    *_linux*) [[ "$PLATFORM" == android || "$PLATFORM" == linux ]] || return 1 ;;
    *_x11*|*_wayland*|*_egl_x11*|*_egl_wayland*) [ "$PLATFORM" = linux ] || return 1 ;;
  esac
  return 0
}
add_dir_files() {
  local dir="$1"; shift
  local -a exts=("$@")
  [ -d "$REPO_ROOT/$dir" ] || return 0
  local -a fargs=()
  for e in "${exts[@]}"; do [ ${#fargs[@]} -gt 0 ] && fargs+=(-o); fargs+=(-name "*.$e"); done
  while IFS= read -r f; do
    local rel="${f#$REPO_ROOT/}"
    local base="${f##*/}"
    local stem="${base%.*}"
    case "$stem" in *_test|*_unittest) continue ;; esac
    case "$rel" in
      */tests/*|*/unittests/*|*/test/*|*/testing/*) continue ;;
    esac
    if [[ "$rel" == src/common/* ]]; then
      case "$rel" in
        */third_party/*|*/apple/*|*/eglcontext_test/*) continue ;;
      esac
      if [ "$PLATFORM" = ios ]; then
        case "$rel" in */android/*|*/linux/*|*/win/*|*/vulkan/*|*/gl/*|*/wgpu/*) continue ;; esac
      fi
    fi
    skip_by_platform "$rel" "$base" || continue
    add_source "$rel"
  done < <(find "$REPO_ROOT/$dir" -type f \( "${fargs[@]}" \) -print | sort)
}

# common / libANGLE 主体 / 编译器 / 工具
COMMON_EXTS=(cpp); [ "$PLATFORM" = ios ] && COMMON_EXTS+=(mm)
add_dir_files src/common "${COMMON_EXTS[@]}"
# libANGLE 顶层（排除 capture/renderer/tests）
while IFS= read -r f; do
  rel="${f#$REPO_ROOT/}"
  base="${f##*/}"
  stem="${base%.*}"
  case "$stem" in *_test|*_unittest) continue ;; esac
  skip_by_platform "$rel" "$base" || continue
  add_source "$rel"
done < <(find "$REPO_ROOT/src/libANGLE" -maxdepth 1 -type f \( -name '*.cpp' -o -name '*.mm' \) -print | sort)

# renderer 顶层公共实现
while IFS= read -r f; do
  rel="${f#$REPO_ROOT/}"
  base="${f##*/}"
  stem="${base%.*}"
  case "$stem" in *_test|*_unittest) continue ;; esac
  skip_by_platform "$rel" "$base" || continue
  add_source "$rel"
done < <(find "$REPO_ROOT/src/libANGLE/renderer" -maxdepth 1 -type f \( -name '*.cpp' -o -name '*.cc' \) -print | sort)

# renderer 后端
if [ "$EN_VULKAN" = 1 ] && [ -d "$REPO_ROOT/src/libANGLE/renderer/vulkan" ]; then
  while IFS= read -r f; do
    rel="${f#$REPO_ROOT/}"
  base="${f##*/}"
  stem="${base%.*}"
    case "$stem" in *_test|*_unittest) continue ;; esac
    skip_by_platform "$rel" "$base" || continue
    add_source "$rel"
  done < <(find "$REPO_ROOT/src/libANGLE/renderer/vulkan" -maxdepth 1 -type f \( -name '*.cpp' -o -name '*.mm' \) -print | sort)
  VULKAN_SUB=""
  case "$PLATFORM" in
    android) VULKAN_SUB=android ;;
    linux) VULKAN_SUB=linux ;;
    ios) VULKAN_SUB=mac ;;
  esac
  [ -n "$VULKAN_SUB" ] && add_dir_files "src/libANGLE/renderer/vulkan/$VULKAN_SUB" cpp mm
fi
if [ "$EN_METAL" = 1 ] || [ "$EN_MSL" = 1 ]; then add_dir_files src/libANGLE/renderer/metal cpp mm; fi
if [ "$EN_GL" = 1 ]; then add_dir_files src/libANGLE/renderer/gl cpp; fi
add_dir_files src/compiler cpp
for f in \
  src/gpu_info_util/SystemInfo.cpp \
  src/image_util/copyimage.cpp \
  src/image_util/imageformats.cpp \
  src/image_util/loadimage.cpp \
  src/image_util/loadimage_astc.cpp \
  src/image_util/loadimage_etc.cpp \
  src/image_util/loadimage_paletted.cpp \
  src/image_util/storeimage_paletted.cpp; do
  add_source "$f"
done

# capture / 必需补充文件
if [ "$FRAME_CAPTURE" = 1 ]; then
  add_dir_files src/libANGLE/capture cpp
else
  add_source src/libANGLE/capture/FrameCapture_mock.cpp
  add_source src/libANGLE/capture/serialize_mock.cpp
fi
for f in \
  src/common/third_party/xxhash/src/xxhash.c \
  src/image_util/AstcDecompressorNoOp.cpp \
  src/gpu_info_util/SystemInfo_vulkan.cpp \
  src/common/vulkan/libvulkan_loader.cpp \
  src/common/vulkan/vulkan_icd.cpp \
  src/common/base/anglebase/sha1.cc; do
  add_source "$f"
done

# EGL / GLESv2 目标源文件
EGL_SOURCES=(src/libEGL/libEGL_autogen.cpp)
GLESV2_SOURCES=(
  src/libGLESv2/libGLESv2_autogen.cpp
  src/libGLESv2/egl_ext_stubs.cpp
  src/libGLESv2/egl_stubs.cpp
  src/libGLESv2/egl_stubs_getprocaddress_autogen.cpp
  src/libGLESv2/entry_points_egl_autogen.cpp
  src/libGLESv2/entry_points_egl_ext_autogen.cpp
  src/libGLESv2/entry_points_desktopgl.cpp
  src/libGLESv2/entry_points_gles_1_0_autogen.cpp
  src/libGLESv2/entry_points_gles_2_0_autogen.cpp
  src/libGLESv2/entry_points_gles_3_0_autogen.cpp
  src/libGLESv2/entry_points_gles_3_1_autogen.cpp
  src/libGLESv2/entry_points_gles_3_2_autogen.cpp
  src/libGLESv2/entry_points_gles_ext_autogen.cpp
  src/libGLESv2/global_state.cpp
)

# ---------- include / defines / flags ----------
INCLUDE_DIRS=()
for d in include src src/common src/libANGLE src/libANGLE/renderer \
  src/libANGLE/renderer/vulkan src/libANGLE/renderer/gl src/libANGLE/renderer/storage \
  src/compiler src/compiler/translator src/compiler/translator/ir \
  src/compiler/translator/essl src/compiler/translator/glsl src/compiler/translator/spirv \
  src/libEGL src/libGLESv2 src/gpu_info_util src/image_util \
  src/common/base src/common/bit src/common/math src/common/system \
  src/common/third_party/xxhash/src src/third_party/ffx_spd src/third_party/libxnvctrl \
  src/third_party/volk src/third_party/etc_decoder \
  third_party/rapidjson/src/include third_party/re2/src \
  third_party/vulkan_memory_allocator/include; do
  [ -d "$REPO_ROOT/$d" ] && INCLUDE_DIRS+=("$d")
done

add_flags() {
  CFLAGS=(); CXXFLAGS=(); LDFLAGS=(); COMPILE_OPTS=()
  mapfile -t CFLAGS < <(plist angle_extra_cflags)
  mapfile -t CXXFLAGS < <(plist angle_extra_cflags_cc)
  mapfile -t LDFLAGS < <(plist angle_extra_ldflags)
  COMPILE_OPTS=("${CFLAGS[@]}" "${CXXFLAGS[@]}")
  local -a filtered=()
  local o
  for o in "${LDFLAGS[@]}"; do
    if [ "$PLATFORM" = ios ]; then
      case "$o" in -fuse-ld=*|-Wl,--*) continue ;; esac
    elif [ "$PLATFORM" = linux ] && ! command -v ld.lld >/dev/null 2>&1; then
      case "$o" in -fuse-ld=lld|-flto=thin|-Wl,--lto*) continue ;; esac
    fi
    filtered+=("$o")
  done
  LDFLAGS=("${filtered[@]}")
}
add_flags

DEFINES=(
  "ANGLE_ENABLE_ASSERTS=$(pbool angle_assert_always_on false && echo 1 || { [ "$MODE" = release ] && echo 0 || echo 1; })"
  "ANGLE_STATIC=0" "ANGLE_EXPORT=" "ANGLE_UTIL_EXPORT=" "EGLAPI=" "GL_APICALL=" "GL_API="
  'ANGLE_EGL_LIBRARY_NAME="libEGL"'
  'ANGLE_GLESV2_LIBRARY_NAME="libGLESv2"'
  'ANGLE_VULKAN_SECONDARIES_EGL_LIBRARY_NAME="libEGL_vulkan_secondaries"'
  'ANGLE_VULKAN_SECONDARIES_GLESV2_LIBRARY_NAME="libGLESv2_vulkan_secondaries"'
  "USE_ANGLE=1"
  "ANGLE_VULKAN_ENABLED=$(boolv $EN_VULKAN)"
  "ANGLE_ENABLE_VULKAN=$(boolv $EN_VULKAN)"
  "ANGLE_ENABLE_GL=$(boolv $EN_GL)"
  "ANGLE_ENABLE_GLSL=$(boolv $EN_GLSL)"
  "ANGLE_ENABLE_ESSL=$(boolv $EN_ESSL)"
  "ANGLE_ENABLE_METAL=$(boolv $EN_METAL)"
  "ANGLE_ENABLE_MSL=$(boolv $EN_MSL)"
  "ANGLE_ENABLE_TRACE=$(pbool angle_enable_trace false && echo 1 || echo 0)"
  "ANGLE_ENABLE_PERF_COUNTER_OUTPUT=$(pbool angle_enable_perf_counter_output false && echo 1 || echo 0)"
  "ANGLE_HAS_FRAME_CAPTURE=$(boolv $FRAME_CAPTURE)"
  "ANGLE_CAPTURE_ENABLED=$(boolv $FRAME_CAPTURE)"
  "TYPEDEF_OGL_EGLIMAGE_H_" "ANGLE_SOUND=0" "ANGLE_EVENT_TRACKING=0"
  "ANGLE_FEATURE_WEBGL=0" "ANGLE_FEATURE_WEBGL2=0" "ANGLE_FEATURE_WEBGL_COMPATIBILITY=0"
  "ANGLE_FEATURE_WEBGPU=0" "ANGLE_FEATURE_CL=$(boolv $EN_CL)" "ANGLE_FEATURE_OPENCL=$(boolv $EN_CL)"
  "ANGLE_FEATURE_PROGRAM_CACHE=0" "ANGLE_FEATURE_GL_ANGLE_robustness=0"
  "GL_ANGLE_no_alias_multitexture=1"
)
pbool dcheck_always_on false && DEFINES+=("DCHECK_ALWAYS_ON=1")
pbool angle_enable_vulkan_validation_layers false && DEFINES+=("ANGLE_ENABLE_VULKAN_VALIDATION_LAYERS=1")
pbool angle_enable_vulkan_api_dump_layer false && DEFINES+=("ANGLE_ENABLE_VULKAN_API_DUMP_LAYER=1")
pbool angle_always_log_info false && DEFINES+=("ANGLE_ALWAYS_LOG_INFO=1")
pbool angle_use_android_tls_slot false && DEFINES+=("ANGLE_USE_ANDROID_TLS_SLOT=1")
case "$PLATFORM" in
  android)
    DEFINES+=(PLATFORM_ANDROID=1 __ANDROID__=1 ANDROID=1 ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1 ANGLE_ENABLE_COMPRESSED_TEXTURE_STREAMING=1 _LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE VK_USE_PLATFORM_ANDROID_KHR=1)
    case "$ARCH" in
      arm64|arm64e) DEFINES+=(__aarch64__=1) ;;
      arm32) DEFINES+=(__arm__=1 ARM_NEON=1) ;;
      x86) DEFINES+=(__i386__=1) ;;
      x86_64) DEFINES+=(__x86_64__=1) ;;
    esac ;;
  linux)
    DEFINES+=(PLATFORM_LINUX=1 LINUX=1 ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1) ;;
  ios)
    DEFINES+=(PLATFORM_IOS=1 TARGET_OS_IPHONE=1 IOS=1 ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1 VK_USE_PLATFORM_METAL_EXT=1) ;;
esac
if pbool is_debug false; then DEFINES+=(NDEBUG=0); else DEFINES+=(NDEBUG=1); fi
if pbool angle_assert_always_on false && [ "$MODE" = release ]; then
  for d in "${DEFINES[@]}"; do [ "$d" = "ANGLE_ENABLE_ASSERTS=1" ] && continue 2; done
  DEFINES+=(ANGLE_ENABLE_ASSERTS=1)
fi

LIBS=()
case "$PLATFORM" in
  android) LIBS=(log android z EGL GLESv2) ;;
  ios)
    { [ "$EN_METAL" = 1 ] || [ "$EN_MSL" = 1 ]; } && LIBS+=(Metal MetalKit QuartzCore)
    LIBS+=(CoreGraphics IOSurface Foundation CoreFoundation) ;;
  linux) LIBS=(z pthread dl) ;;
esac

cmake_quote() { local s="${1//\\/\\\\}"; s="${s//\"/\\\"}"; printf '"%s"' "$s"; }
emit_sources() { local indent="$1"; shift; local x; for x in "$@"; do printf '%s${ANGLE_ROOT}/%s\n' "$indent" "$x"; done; }
emit_include_dirs() { local indent="$1"; shift; local x; for x in "$@"; do printf '%s${ANGLE_ROOT}/%s\n' "$indent" "$x"; done; }
emit_list_lines() { local indent="$1"; shift; local x; for x in "$@"; do printf '%s%s\n' "$indent" "$x"; done; }
emit_options() { local line=""; local x; for x in "${COMPILE_OPTS[@]}"; do line+="$(cmake_quote "$x") "; done; [ -n "$line" ] && printf '  %s\n' "${line% }"; }

# ---------- 生成 CMakeLists.txt ----------
gen_cmake() {
  mkdir -p "$(dirname "$OUT")"
  local cxxstd=20; pbool use_cxx23 false && cxxstd=23
  local build_type=Debug; [ "$MODE" = release ] && build_type=Release
  {
    cat <<'EOF'
# 自动生成，请勿手工修改。
# 生成器: scripts/gen_cmake.bash
EOF
    echo "# 配置: platform=$PLATFORM arch=$ARCH mode=$MODE"
    cat <<'EOF'

cmake_minimum_required(VERSION 3.16)
project(angle LANGUAGES C CXX)

if(APPLE)
  enable_language(OBJC)
  enable_language(OBJCXX)
endif()

find_package(Python3 COMPONENTS Interpreter REQUIRED)
set(PYTHON_EXE ${Python3_EXECUTABLE})
set(CMAKE_C_STANDARD 17)
EOF
    echo "set(CMAKE_CXX_STANDARD $cxxstd)"
    cat <<'EOF'
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
if(NOT CMAKE_BUILD_TYPE)
EOF
    echo "  set(CMAKE_BUILD_TYPE $build_type)"
    cat <<'EOF'
endif()

if(DEFINED ANGLE_SRC_DIR AND EXISTS "${ANGLE_SRC_DIR}/src/common")
  set(ANGLE_ROOT "${ANGLE_SRC_DIR}")
else()
  set(_angle_root "")
  foreach(_cand
      "${CMAKE_CURRENT_LIST_DIR}/../angle"
      "${CMAKE_CURRENT_LIST_DIR}/../../angle"
      "${CMAKE_CURRENT_LIST_DIR}/../../../angle"
      "${CMAKE_CURRENT_LIST_DIR}/angle")
    if(EXISTS "${_cand}/src/common")
      set(_angle_root "${_cand}")
      break()
    endif()
  endforeach()
  if(NOT _angle_root)
EOF
    echo "    set(_angle_root \"$REPO_ROOT\")"
    cat <<'EOF'
  endif()
  set(ANGLE_ROOT "${_angle_root}")
endif()
if(NOT EXISTS "${ANGLE_ROOT}/src/common")
  message(FATAL_ERROR "找不到 ANGLE 源码目录（尝试过 ${ANGLE_ROOT}），请用 -DANGLE_SRC_DIR=<path> 指定")
endif()

set(ANGLE_GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/gen")
file(MAKE_DIRECTORY "${ANGLE_GEN_DIR}")

set(ANGLE_VERSION_HEADER "${ANGLE_GEN_DIR}/ANGLEShaderProgramVersion.h")
set(ANGLE_COMMIT_HEADER "${ANGLE_GEN_DIR}/angle_commit.h")
set(ANGLE_PROGRAM_VERSION_RESP "${ANGLE_GEN_DIR}/program_version.rsp")
file(WRITE "${ANGLE_PROGRAM_VERSION_RESP}" "")
add_custom_command(
  OUTPUT "${ANGLE_VERSION_HEADER}"
  COMMAND ${PYTHON_EXE} "${ANGLE_ROOT}/src/program_serialize_data_version.py"
          "${ANGLE_VERSION_HEADER}" "${ANGLE_PROGRAM_VERSION_RESP}"
  DEPENDS "${ANGLE_ROOT}/src/program_serialize_data_version.py"
  COMMENT "Generating ANGLEShaderProgramVersion.h")
add_custom_command(
  OUTPUT "${ANGLE_COMMIT_HEADER}"
  COMMAND ${PYTHON_EXE} "${ANGLE_ROOT}/src/commit_id.py" gen "${ANGLE_COMMIT_HEADER}"
  WORKING_DIRECTORY "${ANGLE_ROOT}"
  COMMENT "Generating angle_commit.h")
add_custom_target(angle_generated_headers DEPENDS
  "${ANGLE_VERSION_HEADER}" "${ANGLE_COMMIT_HEADER}")

add_library(angle_compression STATIC
  ${ANGLE_ROOT}/third_party/zlib/google/compression_utils_portable.cc)
target_include_directories(angle_compression PRIVATE
  ${ANGLE_ROOT}/third_party/zlib/google
  ${ANGLE_ROOT}/third_party/zlib
  ${ANGLE_ROOT}/third_party/rapidjson/src/include
  ${ANGLE_ROOT}/third_party/re2/src)
target_compile_definitions(angle_compression PRIVATE
  _LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE)
target_compile_options(angle_compression PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics -Wno-everything)

add_library(angle_zlib STATIC
  ${ANGLE_ROOT}/third_party/zlib/adler32.c
  ${ANGLE_ROOT}/third_party/zlib/compress.c
  ${ANGLE_ROOT}/third_party/zlib/cpu_features.c
  ${ANGLE_ROOT}/third_party/zlib/crc32.c
  ${ANGLE_ROOT}/third_party/zlib/deflate.c
  ${ANGLE_ROOT}/third_party/zlib/gzclose.c
  ${ANGLE_ROOT}/third_party/zlib/gzlib.c
  ${ANGLE_ROOT}/third_party/zlib/gzread.c
  ${ANGLE_ROOT}/third_party/zlib/gzwrite.c
  ${ANGLE_ROOT}/third_party/zlib/infback.c
  ${ANGLE_ROOT}/third_party/zlib/inffast.c
  ${ANGLE_ROOT}/third_party/zlib/inflate.c
  ${ANGLE_ROOT}/third_party/zlib/inftrees.c
  ${ANGLE_ROOT}/third_party/zlib/trees.c
  ${ANGLE_ROOT}/third_party/zlib/uncompr.c
  ${ANGLE_ROOT}/third_party/zlib/zutil.c)
target_include_directories(angle_zlib PRIVATE ${ANGLE_ROOT}/third_party/zlib)
target_compile_definitions(angle_zlib PRIVATE ZLIB_IMPLEMENTATION CPU_NO_SIMD)

add_library(angle_volk STATIC
  ${ANGLE_ROOT}/src/third_party/volk/src/volk.c)
target_include_directories(angle_volk PRIVATE
  ${ANGLE_ROOT}/src/third_party/volk/src
  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include)
EOF
    if [ "$PLATFORM" = ios ]; then
      echo "target_compile_definitions(angle_volk PRIVATE VK_USE_PLATFORM_METAL_EXT=1)"
    fi
    cat <<'EOF'

add_library(angle_vma STATIC
  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/src/VmaUsage.cpp)
target_include_directories(angle_vma PRIVATE
  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/include
  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/src
  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include)

set(SPIRV_SKIP_TESTS ON CACHE BOOL "" FORCE)
set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL "" FORCE)
set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL "" FORCE)
set(SPIRV_WERROR OFF CACHE BOOL "" FORCE)
set(SPIRV_ALLOW_TIMERS OFF CACHE BOOL "" FORCE)
set(SKIP_SPIRV_TOOLS_INSTALL ON CACHE BOOL "" FORCE)
set(ENABLE_SPIRV_TOOLS_TESTS OFF CACHE BOOL "" FORCE)
set(TARGET_CPU "$(TARGET_CPU)" CACHE STRING "" FORCE)
if(NOT EXISTS ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers)
  file(CREATE_LINK ${ANGLE_ROOT}/third_party/spirv-headers/src
               ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers
               SYMBOLIC)
endif()
if(NOT EXISTS ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers/include/spirv/unified1)
  message(FATAL_ERROR "spirv-headers 缺失，请先运行 tools/fetch_deps.py")
endif()
add_subdirectory(${ANGLE_ROOT}/third_party/spirv-tools/src
  ${CMAKE_BINARY_DIR}/spirv-tools EXCLUDE_FROM_ALL)

set(GLSLANG_TESTS OFF CACHE BOOL "" FORCE)
set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL "" FORCE)
set(ENABLE_HLSL OFF CACHE BOOL "" FORCE)
set(BUILD_EXTERNAL OFF CACHE BOOL "" FORCE)
set(ALLOW_EXTERNAL_SPIRV_TOOLS OFF CACHE BOOL "" FORCE)
add_subdirectory(${ANGLE_ROOT}/third_party/glslang/src
  ${CMAKE_BINARY_DIR}/glslang EXCLUDE_FROM_ALL)

add_library(angle STATIC
EOF
    emit_sources "  " "${ANGLE_SOURCES[@]}"
    echo ")"
    echo ""
    echo "add_library(angle_egl STATIC"
    emit_sources "  " "${EGL_SOURCES[@]}"
    echo ")"
    echo ""
    echo "add_library(angle_glesv2 STATIC"
    emit_sources "  " "${GLESV2_SOURCES[@]}"
    echo ")"
    cat <<'EOF'

foreach(lib angle angle_egl angle_glesv2)
  target_include_directories(${lib} PRIVATE
EOF
    emit_include_dirs "    " "${INCLUDE_DIRS[@]}"
    cat <<'EOF'
  )
  target_compile_definitions(${lib} PRIVATE
EOF
    emit_list_lines "    " "${DEFINES[@]}"
    cat <<'EOF'
  )
  target_compile_options(${lib} PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics
    -ffunction-sections -fdata-sections -Wno-everything -Wno-unused-function
EOF
    emit_options
    cat <<'EOF'
  )
endforeach()
add_dependencies(angle angle_generated_headers)
target_include_directories(angle PRIVATE "${ANGLE_GEN_DIR}")

target_include_directories(angle PRIVATE
  ${ANGLE_ROOT}/third_party/spirv-headers/src/include
  ${ANGLE_ROOT}/third_party/spirv-tools/src/include
  ${ANGLE_ROOT}/third_party/spirv-tools/src/source
  ${ANGLE_ROOT}/third_party/glslang/src
  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include
  ${ANGLE_ROOT}/third_party/zlib/google
  ${ANGLE_ROOT}/third_party/zlib
  ${ANGLE_ROOT}/third_party/rapidjson/src/include
  ${ANGLE_ROOT}/third_party/re2/src)
target_compile_definitions(angle PRIVATE
  ANGLE_VK_MOCK_ICD_JSON="/var/mobile/Media/VFL/gpu/VkICD_mock_icd.json"
  ANGLE_VK_LAYERS_DIR="/var/mobile/Media/VFL/gpu")
target_link_libraries(angle PUBLIC SPIRV-Tools SPIRV-Tools-static glslang)
target_link_libraries(angle PRIVATE angle_compression)

add_library(angle_egl_shared SHARED
  ${ANGLE_ROOT}/src/libEGL/libEGL_autogen.cpp)
add_library(angle_glesv2_shared SHARED
  ${ANGLE_ROOT}/src/libGLESv2/libGLESv2_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/entry_points_egl_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/entry_points_egl_ext_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/entry_points_gles_1_0_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/entry_points_gles_2_0_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/entry_points_gles_3_0_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/entry_points_gles_3_1_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/entry_points_gles_3_2_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/entry_points_gles_ext_autogen.cpp
  ${ANGLE_ROOT}/src/libGLESv2/global_state.cpp
  ${ANGLE_ROOT}/src/libGLESv2/egl_stubs.cpp
  ${ANGLE_ROOT}/src/libGLESv2/egl_ext_stubs.cpp)
target_link_libraries(angle_egl_shared PRIVATE angle angle_egl angle_glesv2)
target_link_libraries(angle_glesv2_shared PRIVATE angle angle_glesv2)
foreach(lib angle_egl_shared angle_glesv2_shared)
  target_include_directories(${lib} PRIVATE
EOF
    emit_include_dirs "    " "${INCLUDE_DIRS[@]}"
    cat <<'EOF'
  )
  target_compile_definitions(${lib} PRIVATE
EOF
    emit_list_lines "    " "${DEFINES[@]}"
    cat <<'EOF'
  )
  target_compile_options(${lib} PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics -Wno-everything
EOF
    emit_options
    echo "  )"
    if [ "$PLATFORM" = ios ]; then
      printf '  target_link_options(${lib} PRIVATE "-Wl,-dead_strip"'
    else
      printf '  target_link_options(${lib} PRIVATE "-Wl,--gc-sections" "-Wl,--exclude-libs,ALL"'
    fi
    local o
    for o in "${LDFLAGS[@]}"; do printf ' %s' "$(cmake_quote "$o")"; done
    echo ")"
    echo "endforeach()"
    local l
    for l in "${LIBS[@]}"; do
      if [ "$PLATFORM" = ios ]; then
        echo "target_link_libraries(angle_egl_shared PRIVATE \"-framework $l\")"
        echo "target_link_libraries(angle_glesv2_shared PRIVATE \"-framework $l\")"
      else
        echo "target_link_libraries(angle_egl_shared PRIVATE $l)"
        echo "target_link_libraries(angle_glesv2_shared PRIVATE $l)"
      fi
    done
    cat <<'EOF'
foreach(lib angle_egl_shared angle_glesv2_shared)
  target_link_libraries(${lib} PRIVATE angle_zlib angle_volk angle_vma)
endforeach()
set_target_properties(angle_egl_shared PROPERTIES OUTPUT_NAME EGL)
set_target_properties(angle_glesv2_shared PROPERTIES OUTPUT_NAME GLESv2)
EOF
  } > "$OUT"
}

gen_cmake
echo "[gen_cmake] 已生成: $OUT"
echo "  platform=$PLATFORM arch=$ARCH mode=$MODE"
echo "  sources: ${#ANGLE_SOURCES[@]}  includes: ${#INCLUDE_DIRS[@]}  defines: ${#DEFINES[@]}"
echo "  compile opts: ${#COMPILE_OPTS[@]}  link opts: ${#LDFLAGS[@]}"
