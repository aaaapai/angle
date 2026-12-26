#!/usr/bin/env bash
# ANGLE CMake 构建生成器（纯 bash 实现）
#
# 流程（全部由 gen_cmake 统一调度）：
#   gen_cmake
#     ├─ parse_args           解析命令行
#     ├─ read_dir_structure   读取仓库目录结构（GN 文件清单、include 目录）
#     ├─ read_properties      调用 gen_args.sh 生成并读取 args.gn 属性
#     ├─ init_backends        根据 args.gn 属性决定后端/功能开关
#     ├─ fetch_deps           纯 bash 拉取依赖（GitHub 镜像 + NDK 版本检查）
#     ├─ read_gni_lists       用内嵌 awk 子集解释器读取 .gni 源文件清单
#     ├─ collect_sources      组合 GN 源文件清单、平台文件和 CMake 目标
#     ├─ add_flags            读取编译/链接参数
#     └─ 生成 CMakeLists.txt
#
# 顶层只做函数定义，最后仅调用一次 gen_cmake；其余函数调用都在 gen_cmake 内部。
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$REPO_ROOT"

# ---------- 全局状态（由 gen_cmake 内的各阶段函数填充） ----------
PLATFORM=android
ARCH=arm64
MODE=release
OUT="$REPO_ROOT/build/CMakeLists.txt"
ENABLE_CL=0
FRAME_CAPTURE_CLI=0
FRAME_CAPTURE=0

# Bash 3.2 兼容（macOS 自带 /bin/bash 不支持 declare -A / mapfile）。
# 关联表用成对的索引数组 <MAP>_KEYS / <MAP>_VALS 表示。
declare -a PROPS_KEYS=()
declare -a PROPS_VALS=()
declare -a GN_FILES=()
declare -a INCLUDE_DIRS=()

assoc_set() {
  local _map="$1" _key="$2" _val="${3-}"
  local _i=0 _n _k
  eval "_n=\${#${_map}_KEYS[@]}"
  while [ "$_i" -lt "$_n" ]; do
    eval "_k=\${${_map}_KEYS[$_i]}"
    if [ "$_k" = "$_key" ]; then
      eval "${_map}_VALS[$_i]=\$_val"
      return 0
    fi
    _i=$((_i + 1))
  done
  eval "${_map}_KEYS[$_n]=\$_key"
  eval "${_map}_VALS[$_n]=\$_val"
}

assoc_get() {
  local _map="$1" _key="$2"
  local _i=0 _n _k
  ASSOC_VALUE=""
  eval "_n=\${#${_map}_KEYS[@]}"
  while [ "$_i" -lt "$_n" ]; do
    eval "_k=\${${_map}_KEYS[$_i]}"
    if [ "$_k" = "$_key" ]; then
      eval "ASSOC_VALUE=\${${_map}_VALS[$_i]}"
      return 0
    fi
    _i=$((_i + 1))
  done
  return 1
}

assoc_has() {
  local _map="$1" _key="$2"
  local _i=0 _n _k
  eval "_n=\${#${_map}_KEYS[@]}"
  while [ "$_i" -lt "$_n" ]; do
    eval "_k=\${${_map}_KEYS[$_i]}"
    if [ "$_k" = "$_key" ]; then
      return 0
    fi
    _i=$((_i + 1))
  done
  return 1
}

EN_VULKAN=0
EN_METAL=0
EN_MSL=0
EN_GL=0
EN_GLSL=0
EN_ESSL=0
EN_CL=0
EN_EXPLICIT_CONTEXT=0
EN_UNWIND_BACKTRACE=0
EN_USE_X11=0
EN_USE_WAYLAND=0
EN_USE_GBM=0
EN_IR=0
EN_LIBCXX_UNSTABLE=0
NEED_VULKAN_DEPS=0
ANGLE_LIBS_SUFFIX=""

declare -a GN_LISTS_KEYS=()
declare -a GN_LISTS_VALS=()
declare -a ANGLE_SOURCES=()
declare -a EGL_SOURCES=()
declare -a GLESV2_SOURCES=()

declare -a CFLAGS=()
declare -a CXXFLAGS=()
declare -a LDFLAGS=()
declare -a COMPILE_OPTS=()
declare -a DEFINES=()
declare -a LIBS=()

# ============================================================
# 1. 参数与属性
# ============================================================

parse_args() {
  PLATFORM=android
  ARCH=arm64
  MODE=release
  OUT="$REPO_ROOT/build/CMakeLists.txt"
  ENABLE_CL=0
  FRAME_CAPTURE_CLI=0
  FRAME_CAPTURE=0

  while [ $# -gt 0 ]; do
    case "$1" in
      --platform) PLATFORM="$2"; shift 2 ;;
      --arch) ARCH="$2"; shift 2 ;;
      --mode) MODE="$2"; shift 2 ;;
      --out) OUT="$2"; shift 2 ;;
      --enable-cl) ENABLE_CL=1; shift ;;
      --frame-capture) FRAME_CAPTURE_CLI=1; shift ;;
      -h|--help)
        echo "usage: $0 --platform android|linux|ios --arch ARCH --mode release|debug|fastdebug --out CMakeLists.txt"
        exit 0 ;;
      *) echo "未知参数: $1" >&2; exit 1 ;;
    esac
  done

  case "$MODE" in release|debug|fastdebug) ;; *) echo "未知模式: $MODE" >&2; exit 1 ;; esac
  case "$PLATFORM" in android|linux|ios) ;; *) echo "未知平台: $PLATFORM" >&2; exit 1 ;; esac
  case "$ARCH" in arm64|arm64e|arm32|x86|x86_64) ;; *) echo "未知架构: $ARCH" >&2; exit 1 ;; esac
}

prop() {
  local k="$1" d="${2:-}"
  if assoc_get PROPS "$k"; then printf '%s' "$ASSOC_VALUE"; else printf '%s' "$d"; fi
}
pbool() { [ "$(prop "$1" "${2:-false}")" = "true" ]; }
plist() { local v; v="$(prop "$1" "")"; [ -n "$v" ] && tr '\034' '\n' <<<"$v" || true; }
boolv() { [ "$1" = 1 ] && echo 1 || echo 0; }
bool_file() { if [ "$1" = 1 ]; then echo true; else echo false; fi; }

read_libcxx_revision() {
  local rev=""
  if [ -f buildtools/deps_revisions.gni ]; then
    rev=$(sed -n 's/.*libcxx_revision[[:space:]]*=[[:space:]]*"\([^"]*\)".*/\1/p' buildtools/deps_revisions.gni | head -1)
  fi
  if [ -z "$rev" ]; then
    rev=$(git ls-tree HEAD -- third_party/libc++/src 2>/dev/null | awk '$1 == "160000" { print $3; exit }' || true)
  fi
  printf '%s' "$rev"
}

read_clang_revision() {
  local rev=""
  local rev_file="third_party/llvm-build/Release+Asserts/cr_build_revision"
  if [ -f "$rev_file" ]; then
    rev=$(tr -d '[:space:]' < "$rev_file")
  fi
  if [ -z "$rev" ] && [ -f DEPS ]; then
    rev=$(sed -n "s/.*object_name': 'Linux_x64\/clang-\(llvmorg-[^']*\)\.tar\.xz'.*/\1/p" DEPS | head -1)
  fi
  printf '%s' "$rev"
}

detect_xcode_build() {
  local v=""
  if assoc_has PROPS xcode_build; then
    v="$(prop xcode_build)"
  fi
  if [ -z "$v" ]; then
    v="${CR_XCODE_BUILD:-${XCODE_BUILD:-}}"
  fi
  if [ -z "$v" ] && command -v xcodebuild >/dev/null 2>&1; then
    v=$(xcodebuild -version 2>/dev/null | awk '/Build version/ { print $3; exit }' || true)
  fi
  printf '%s' "$v"
}

read_android_ndk_version_roll() {
  local v=""
  if [ -f DEPS ]; then
    v=$(sed -n "s/.*'android_ndk_version':[[:space:]]*Str('\([^']*\)').*/\1/p" DEPS | head -1)
  fi
  [ -n "$v" ] && printf '%s_1' "$v"
}

read_properties() {
  # args.gn 从模板生成，读取为 PROPS 表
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
  local k v
  while IFS=$'\t' read -r k v; do assoc_set PROPS "$k" "$v"; done < "$prop_out/props.tsv"
  rm -rf "$prop_out"

  # 从 GN 文件补充默认属性（args.gn 未提供时生效）
  local ndk=""
  if [ "${#GN_FILES[@]}" -gt 0 ]; then
    ndk=$(grep -rhoE 'android_ndk_api_level[[:space:]]*=[[:space:]]*[0-9]+' "${GN_FILES[@]}" 2>/dev/null | head -1 | grep -oE '[0-9]+$' || true)
  fi
  if ! assoc_get PROPS android_ndk_api_level || [ -z "$ASSOC_VALUE" ]; then
    assoc_set PROPS android_ndk_api_level "${ndk:-26}"
  fi
  if ! assoc_get PROPS target_os || [ -z "$ASSOC_VALUE" ]; then
    assoc_set PROPS target_os "$PLATFORM"
  fi
}

# ============================================================
# 2. 目录结构
# ============================================================

read_dir_structure() {
  # 列出 ANGLE 自身构建定义用到的 gn / gni 文件（跳过 third_party / out / build）
  GN_FILES=()
  local _gn_file
  while IFS= read -r _gn_file; do
    if [ -n "$_gn_file" ]; then GN_FILES+=("$_gn_file"); fi
  done < <(find . -maxdepth 4 \
    \( -path ./third_party -o -path ./out -o -path ./build -o -path ./.git \) -prune -o \
    -type f \( -name '*.gn' -o -name '*.gni' \) -print | sed 's#^\./##' | sort)

  # 读取源码目录存在性，生成 include 目录列表
  INCLUDE_DIRS=()
  local d
  for d in include src src/common src/libANGLE src/libANGLE/renderer \
    src/libANGLE/renderer/vulkan src/libANGLE/renderer/gl src/libANGLE/renderer/storage \
    src/compiler src/compiler/translator src/compiler/translator/ir \
    src/compiler/translator/essl src/compiler/translator/glsl src/compiler/translator/spirv \
    src/libEGL src/libGLESv2 src/gpu_info_util src/image_util \
    src/common/base src/common/bit src/common/math src/common/system \
    src/common/third_party/xxhash/src src/third_party/ffx_spd src/third_party/libxnvctrl \
    src/third_party/volk src/third_party/etc_decoder; do
    if [ -d "$REPO_ROOT/$d" ]; then INCLUDE_DIRS+=("$d"); fi
  done
  return 0
}

# ============================================================
# 3. 后端/功能开关
# ============================================================

init_backends() {
  EN_VULKAN=0; pbool angle_enable_vulkan true && EN_VULKAN=1
  EN_GLSL=0; pbool angle_enable_glsl true && EN_GLSL=1
  EN_ESSL=0; pbool angle_enable_essl true && EN_ESSL=1

  # GL 默认开启，但 iOS 未显式配置时关闭（gni/angle.gni 平台默认）
  EN_GL=0
  if [ "$PLATFORM" = ios ] && ! assoc_has PROPS angle_enable_gl; then
    EN_GL=0
  elif pbool angle_enable_gl true; then
    EN_GL=1
  fi

  # Metal / MSL 仅在 iOS 构建
  EN_METAL=0
  EN_MSL=0
  if [ "$PLATFORM" = ios ]; then
    pbool angle_enable_metal false && EN_METAL=1
    pbool angle_enable_msl false && EN_MSL=1
  fi

  EN_CL=0
  if [ "$ENABLE_CL" = 1 ]; then
    EN_CL=1
  elif pbool angle_enable_cl false; then
    echo "[gen_cmake] [warn] angle_enable_cl=true 但 CMake 构建未拉取 OpenCL 依赖，已忽略（可加 --enable-cl）" >&2
  fi
  if pbool angle_enable_wgpu false; then
    echo "[gen_cmake] [warn] WebGPU 后端未接入 CMake 构建，已忽略" >&2
  fi
  if pbool angle_enable_d3d11 false; then
    echo "[gen_cmake] [warn] 不支持 D3D11 后端，已忽略" >&2
  fi

  # SPIR-V / Vulkan 相关外部依赖仅在 Vulkan 或 OpenCL 启用时使用
  NEED_VULKAN_DEPS=0
  if [ "$EN_VULKAN" = 1 ] || [ "$EN_CL" = 1 ]; then
    NEED_VULKAN_DEPS=1
  fi
  if [ "$NEED_VULKAN_DEPS" = 1 ]; then
    INCLUDE_DIRS+=("third_party/vulkan_memory_allocator/include")
  fi

  # 对齐 gni/angle.gni 的 angle_libs_suffix 默认值：
  # Android 默认带 "_angle" 后缀，其它平台为空；args.gn 可显式覆盖。
  ANGLE_LIBS_SUFFIX="$(prop angle_libs_suffix "__unset__")"
  if [ "$ANGLE_LIBS_SUFFIX" = "__unset__" ]; then
    if [ "$PLATFORM" = android ]; then
      ANGLE_LIBS_SUFFIX="_angle"
    else
      ANGLE_LIBS_SUFFIX=""
    fi
  fi

  FRAME_CAPTURE=0
  if [ "$FRAME_CAPTURE_CLI" = 1 ] || pbool angle_has_frame_capture false; then
    FRAME_CAPTURE=1
  fi
  if [ "$FRAME_CAPTURE" = 1 ]; then
    INCLUDE_DIRS+=("third_party/rapidjson/src/include")
  fi

  EN_EXPLICIT_CONTEXT=0
  pbool angle_enable_explicit_context false && EN_EXPLICIT_CONTEXT=1
  EN_UNWIND_BACKTRACE=0
  pbool angle_enable_unwind_backtrace_support false && EN_UNWIND_BACKTRACE=1
  EN_IR=0
  pbool angle_ir false && EN_IR=1

  EN_USE_X11=0; pbool angle_use_x11 false && EN_USE_X11=1
  EN_USE_WAYLAND=0; pbool angle_use_wayland false && EN_USE_WAYLAND=1
  EN_USE_GBM=0; pbool angle_use_gbm false && EN_USE_GBM=1

  # Chromium 自带 libc++（libcxx unstable）：use_custom_libcxx 且未显式关闭
  # libcxx_unstable / libcxx_abi_unstable 时启用，用于选择对应的 libc++ 编译
  # 参数与 polly 插件路径（开启用 Chromium LLVM，关闭用 NDK）。
  EN_LIBCXX_UNSTABLE=0
  if pbool use_custom_libcxx true; then
    local _unstable=""
    if assoc_has PROPS libcxx_unstable; then
      _unstable="$(prop libcxx_unstable false)"
    elif assoc_has PROPS libcxx_abi_unstable; then
      _unstable="$(prop libcxx_abi_unstable false)"
    else
      _unstable=true
    fi
    [ "$_unstable" = "true" ] && EN_LIBCXX_UNSTABLE=1
  fi
  return 0
}

finalize_libcxx() {
  # 依赖拉取之后再确认 bundled libc++ 是否就绪，避免先回退导致永不拉取。
  local ok=1
  [ -f "$REPO_ROOT/third_party/libc++/src/include/new" ] || ok=0
  [ -f "$REPO_ROOT/third_party/libc++abi/src/include/__cxxabi_config.h" ] || ok=0
  if [ "$PLATFORM" = android ] && \
     [ ! -f "$REPO_ROOT/third_party/libunwind/src/src/libunwind.cpp" ]; then
    ok=0
  fi
  if [ "$EN_LIBCXX_UNSTABLE" = 1 ] && [ "$ok" != 1 ]; then
    echo "[gen_cmake] [error] 已请求 libcxx unstable，但 bundled libc++ 源码缺失；请允许拉取依赖后重试" >&2
    exit 1
  fi
}

# ============================================================
# 4. 读取 .gni 源文件清单（内嵌 awk GN 子集解释器）
# ============================================================

read_gni_lists() {
  local gni_files=(
    src/libGLESv2.gni
    src/compiler.gni
    src/libANGLE/renderer/gl/gl_backend.gni
    src/libANGLE/renderer/vulkan/vulkan_backend.gni
    src/libANGLE/renderer/metal/metal_backend.gni
  )

  local want="libangle_common_sources libangle_common_shader_state_sources"
  want+=" libangle_common_cl_sources xxhash_sources"
  want+=" libangle_image_util_sources"
  want+=" libangle_gpu_info_util_sources libangle_gpu_info_util_vulkan_sources"
  want+=" libangle_gpu_info_util_android_sources libangle_gpu_info_util_linux_sources"
  want+=" libangle_gpu_info_util_ios_sources"
  want+=" libangle_sources libangle_cl_sources libangle_mac_sources"
  want+=" libangle_capture_sources"
  want+=" libglesv2_entry_point_sources libglesv2_sources libglesv2_cl_sources"
  want+=" libegl_sources"
  want+=" gl_backend_sources vulkan_backend_sources metal_backend_sources"
  want+=" angle_translator_sources angle_translator_essl_symbol_table_sources"
  want+=" angle_translator_essl_sources angle_translator_glsl_sources"
  want+=" angle_translator_glsl_apple_sources angle_translator_glsl_base_sources"
  want+=" angle_translator_glsl_and_vulkan_base_sources"
  want+=" angle_translator_lib_spirv_sources angle_translator_lib_msl_sources"
  want+=" angle_translator_lib_ir_sources angle_preprocessor_sources"

  # 构造 GN 变量环境（与 out/args.gn + CMake 实际启用的后端保持一致）
  local gn_vars=""
  gn_vars+="is_android=$( [ "$PLATFORM" = android ] && echo true || echo false )"$'\n'
  gn_vars+="is_linux=$( [ "$PLATFORM" = linux ] && echo true || echo false )"$'\n'
  gn_vars+="is_ios=$( [ "$PLATFORM" = ios ] && echo true || echo false )"$'\n'
  gn_vars+="is_apple=$( [ "$PLATFORM" = ios ] && echo true || echo false )"$'\n'
  gn_vars+="is_mac=false"$'\n'
  gn_vars+="is_win=false"$'\n'
  gn_vars+="is_chromeos=false"$'\n'
  gn_vars+="is_fuchsia=false"$'\n'
  gn_vars+="angle_has_build=true"$'\n'
  gn_vars+="angle_standalone=$(prop angle_standalone false)"$'\n'
  gn_vars+="angle_has_astc_encoder=$(pbool angle_has_astc_encoder false && echo true || echo false)"$'\n'
  gn_vars+="angle_enable_unwind_backtrace_support=$(bool_file "$EN_UNWIND_BACKTRACE")"$'\n'
  gn_vars+="angle_is_winuwp=false"$'\n'
  gn_vars+="angle_use_x11=$(bool_file "$EN_USE_X11")"$'\n'
  gn_vars+="angle_use_wayland=$(bool_file "$EN_USE_WAYLAND")"$'\n'
  gn_vars+="angle_use_gbm=$(bool_file "$EN_USE_GBM")"$'\n'
  gn_vars+="angle_use_vulkan_null_display=false"$'\n'
  gn_vars+="angle_enable_cgl=false"$'\n'
  gn_vars+="angle_enable_explicit_context=$(bool_file "$EN_EXPLICIT_CONTEXT")"$'\n'
  gn_vars+="angle_enable_cl=$(bool_file "$EN_CL")"$'\n'
  gn_vars+="angle_enable_vulkan=$(bool_file "$EN_VULKAN")"$'\n'
  gn_vars+="angle_enable_gl=$(bool_file "$EN_GL")"$'\n'
  gn_vars+="angle_enable_glsl=$(bool_file "$EN_GLSL")"$'\n'
  gn_vars+="angle_enable_essl=$(bool_file "$EN_ESSL")"$'\n'
  gn_vars+="angle_enable_metal=$(bool_file "$EN_METAL")"$'\n'
  gn_vars+="angle_enable_msl=$(bool_file "$EN_MSL")"$'\n'
  gn_vars+="angle_enable_hlsl=false"$'\n'
  gn_vars+="angle_enable_wgpu=false"$'\n'
  gn_vars+="angle_enable_null=false"$'\n'
  gn_vars+="angle_enable_d3d11=false"$'\n'
  gn_vars+="angle_ir=$(bool_file "$EN_IR")"$'\n'
  gn_vars+="angle_has_frame_capture=$(bool_file "$FRAME_CAPTURE")"$'\n'
  gn_vars+="angle_build_vulkan_system_info=true"$'\n'
  gn_vars+="angle_metal_toolchain_dir="$'\n'
  gn_vars+="target_os=${PLATFORM}"$'\n'
  gn_vars+="host_os=$( [ "$PLATFORM" = ios ] && echo mac || echo linux )"$'\n'
  gn_vars+="build_with_chromium=false"$'\n'
  gn_vars+="use_fuzzing_engine=false"$'\n'

  local awk_prog
  awk_prog=$(cat <<'AWK'
BEGIN {
  SEP = "\034"
  n = split(ENVIRON["GN_VARS"], lines, "\n")
  for (i = 1; i <= n; i++) {
    if (lines[i] == "") continue
    p = index(lines[i], "=")
    if (p > 0) vars[substr(lines[i], 1, p - 1)] = substr(lines[i], p + 1)
  }
  want_n = split(ENVIRON["GN_WANT"], wants, " ")
  ACTIVE = 1; nstack = 0; buf = ""; bdepth = 0
}
function strip_comment(s,    i, c, ins, out) {
  ins = 0; out = ""
  for (i = 1; i <= length(s); i++) {
    c = substr(s, i, 1)
    if (c == "\"") { ins = !ins; out = out c }
    else if (c == "#" && !ins) break
    else out = out c
  }
  return out
}
function bracket_delta(s,    i, c, ins, d) {
  ins = 0; d = 0
  for (i = 1; i <= length(s); i++) {
    c = substr(s, i, 1)
    if (c == "\"") { ins = !ins; continue }
    if (ins) continue
    if (c == "[" || c == "(") d++
    else if (c == "]" || c == ")") d--
  }
  return d
}
function trim(s) { gsub(/^[ \t\r\n]+|[ \t\r\n]+$/, "", s); return s }
function btokenize(s,    i, c, n, j, str, rest) {
  bn = 0; i = 1; n = length(s)
  while (i <= n) {
    c = substr(s, i, 1)
    if (c == " " || c == "\t" || c == "\r") { i++; continue }
    rest = substr(s, i)
    if (rest ~ /^&&/ || rest ~ /^\|\|/ || rest ~ /^==/ || rest ~ /^!=/) {
      bn++; btok[bn] = substr(s, i, 2); btype[bn] = "op"; i += 2; continue
    }
    if (c == "(" || c == ")" || c == "!") {
      bn++; btok[bn] = c; btype[bn] = "op"; i++; continue
    }
    if (c == "\"") {
      j = i + 1; str = ""
      while (j <= n && substr(s, j, 1) != "\"") { str = str substr(s, j, 1); j++ }
      bn++; btok[bn] = str; btype[bn] = "str"; i = j + 1; continue
    }
    if (c ~ /[A-Za-z_]/) {
      j = i
      while (j <= n && substr(s, j, 1) ~ /[A-Za-z0-9_]/) j++
      bn++; btok[bn] = substr(s, i, j - i); btype[bn] = "id"; i = j; continue
    }
    if (c ~ /[0-9]/) {
      j = i
      while (j <= n && substr(s, j, 1) ~ /[0-9]/) j++
      bn++; btok[bn] = substr(s, i, j - i); btype[bn] = "num"; i = j; continue
    }
    i++
  }
}
function b_prim(    t, ty, v) {
  if (bpos > bn) { b_cur = ""; return 0 }
  t = btok[bpos]; ty = btype[bpos]; bpos++
  if (t == "(") { v = b_or(); if (bpos <= bn && btok[bpos] == ")") bpos++; b_cur = v ? "true" : "false"; return v }
  if (t == "!") { v = !b_cmp(); b_cur = v ? "true" : "false"; return v }
  if (ty == "str") { b_cur = t; return length(t) > 0 }
  if (ty == "id") {
    if (t == "true") { b_cur = "true"; return 1 }
    if (t == "false") { b_cur = "false"; return 0 }
    if (t in vars) {
      b_cur = vars[t]
      if (b_cur == "true") return 1
      if (b_cur == "false" || b_cur == "") return 0
      if (b_cur ~ /^[0-9]+$/) return (b_cur + 0) != 0
      return length(b_cur) > 0
    }
    b_cur = t
    return 0
  }
  b_cur = t
  return (t != "" && t != "0")
}
function b_not() {
  if (bpos <= bn && btok[bpos] == "!") { bpos++; return !b_not() }
  return b_cmp()
}
function b_cmp(    left, cond, op, right) {
  cond = b_prim(); left = b_cur
  if (bpos <= bn && (btok[bpos] == "==" || btok[bpos] == "!=")) {
    op = btok[bpos]; bpos++
    b_prim(); right = b_cur
    if (op == "==") { b_cur = (left == right) ? "true" : "false"; return (left == right) }
    b_cur = (left != right) ? "true" : "false"; return (left != right)
  }
  return cond
}
function b_and(    v, r) {
  v = b_not()
  while (bpos <= bn && btok[bpos] == "&&") { bpos++; r = b_not(); v = (v && r) ? 1 : 0 }
  b_cur = v ? "true" : "false"
  return v
}
function b_or(    v, r) {
  v = b_and()
  while (bpos <= bn && btok[bpos] == "||") { bpos++; r = b_and(); v = (v || r) ? 1 : 0 }
  b_cur = v ? "true" : "false"
  return v
}
function bool_eval(s) {
  btokenize(s); bpos = 1
  if (bn == 0) return 0
  return b_or() ? 1 : 0
}
function cond_in_if(s,    i, c, d, ins, start) {
  i = index(s, "(")
  if (i == 0) return ""
  start = i + 1; d = 1; ins = 0
  for (i = start; i <= length(s); i++) {
    c = substr(s, i, 1)
    if (c == "\"") { ins = !ins; continue }
    if (ins) continue
    if (c == "(") d++
    else if (c == ")") { d--; if (d == 0) return substr(s, start, i - start) }
  }
  return substr(s, start)
}
function list_append(list, item) {
  if (item == "") return list
  return (list == "") ? item : list SEP item
}
function eval_list_expr(rhs,    i, c, n, j, str, id, val, out) {
  out = ""; i = 1; n = length(rhs)
  while (i <= n) {
    c = substr(rhs, i, 1)
    if (c == "\"") {
      j = i + 1; str = ""
      while (j <= n) {
        c = substr(rhs, j, 1)
        if (c == "\\" && j < n) { str = str substr(rhs, j + 1, 1); j += 2; continue }
        if (c == "\"") break
        str = str c; j++
      }
      out = list_append(out, str); i = j + 1; continue
    }
    if (c ~ /[A-Za-z_]/) {
      j = i
      while (j <= n && substr(rhs, j, 1) ~ /[A-Za-z0-9_]/) j++
      id = substr(rhs, i, j - i)
      if (id != "true" && id != "false" && (id in vars)) {
        val = vars[id]
        if (val != "" && val != "true" && val != "false") out = list_append(out, val)
      }
      i = j; continue
    }
    i++
  }
  return out
}
function handle(stmt,    s, cond, res, par, tk, p, lhs, op, rhs, rhs_t, val) {
  gsub(/\r/, "", stmt)
  s = trim(stmt)
  if (s == "") return
  if (s ~ /^import\(/) return
  if (s ~ /^\} *else *if *\(/) {
    cond = cond_in_if(s)
    par = st_parent[nstack]
    res = (par && !st_taken[nstack] && bool_eval(cond)) ? 1 : 0
    st_taken[nstack] = st_taken[nstack] || res
    ACTIVE = res
    return
  }
  if (s ~ /^\} *else/) {
    par = st_parent[nstack]
    res = (par && !st_taken[nstack]) ? 1 : 0
    st_taken[nstack] = 1
    ACTIVE = res
    return
  }
  if (s ~ /^if *\(/) {
    cond = cond_in_if(s)
    res = (ACTIVE && bool_eval(cond)) ? 1 : 0
    nstack++; st_parent[nstack] = ACTIVE; st_taken[nstack] = res
    ACTIVE = res
    return
  }
  if (s ~ /^\}/) {
    if (nstack > 0) { ACTIVE = st_parent[nstack]; nstack-- }
    return
  }
  if (s ~ /\{[ \t]*$/) {
    nstack++; st_parent[nstack] = ACTIVE; st_taken[nstack] = 1
    return
  }
  if (match(s, /^[A-Za-z_][A-Za-z0-9_]*[ \t]*(\+=|=)/)) {
    if (!ACTIVE) return
    tk = substr(s, 1, RLENGTH)
    if ((p = index(tk, "+=")) > 0) { lhs = substr(tk, 1, p - 1); op = "+=" }
    else { p = index(tk, "="); lhs = substr(tk, 1, p - 1); op = "=" }
    gsub(/[ \t]+$/, "", lhs)
    rhs = substr(s, RLENGTH + 1)
    rhs_t = trim(rhs)
    if (rhs_t ~ /^".*"$/ || rhs_t ~ /^(true|false)$/) {
      if (rhs_t ~ /^"/) val = substr(rhs_t, 2, length(rhs_t) - 2)
      else val = rhs_t
    } else if (rhs_t ~ /^[A-Za-z_][A-Za-z0-9_]*$/ && !(rhs_t in vars)) {
      val = "false"
    } else if (index(rhs_t, "[") > 0 || index(rhs_t, "+") > 0 ||
               (rhs_t ~ /^[A-Za-z_][A-Za-z0-9_]*$/ && (rhs_t in vars) && index(vars[rhs_t], SEP) > 0)) {
      val = eval_list_expr(rhs_t)
    } else {
      val = bool_eval(rhs_t) ? "true" : "false"
    }
    if (op == "=") vars[lhs] = val
    else if (op == "+=") {
      if (vars[lhs] == "") vars[lhs] = val
      else if (val != "") vars[lhs] = vars[lhs] SEP val
    }
  }
}
FNR == 1 { ACTIVE = 1; nstack = 0; buf = ""; bdepth = 0 }
{
  line = strip_comment($0)
  if (buf == "") { buf = line; bdepth = 0 }
  else { buf = buf " " line }
  bdepth += bracket_delta(line)
  t = trim(buf)
  if (bdepth > 0) next
  if (t ~ /(=|\+=|\+|\|\||&&|,)$/) next
  handle(buf)
  buf = ""; bdepth = 0
}
END {
  if (trim(buf) != "") handle(buf)
  for (i = 1; i <= want_n; i++) {
    w = wants[i]
    if (w != "") print w "\t" vars[w]
  }
}
AWK
)

  GN_LISTS_KEYS=()
  GN_LISTS_VALS=()
  local name value
  while IFS=$'\t' read -r name value; do
    [ -n "$name" ] || continue
    assoc_set GN_LISTS "$name" "$value"
  done < <(GN_VARS="$gn_vars" GN_WANT="$want" awk "$awk_prog" "${gni_files[@]}")
}

# ============================================================
# 5. 源文件收集
# ============================================================

collect_sources() {
  ANGLE_SOURCES=()
  EGL_SOURCES=()
  GLESV2_SOURCES=()
  local -a TARGET_SEEN_KEYS=()
  local -a TARGET_SEEN_VALS=()

  # 追加单个源文件（过滤头文件/不存在的文件，重复项稍后统一去重）
  add_source() {
    local f="$1"
    case "$f" in
      *.cpp|*.cc|*.c|*.mm) ;;
      *) return 0 ;;
    esac
    if [ ! -f "$REPO_ROOT/$f" ]; then
      echo "[gen_cmake] [warn] 源文件不存在: $f" >&2
      return 0
    fi
    ANGLE_SOURCES+=("$f")
  }

  # 从 GN_LISTS 中取一个列表并追加到 angle 目标
  add_gn_list() {
    local name="$1" prefix="${2:-}"
    local value=""
    if assoc_get GN_LISTS "$name"; then value="$ASSOC_VALUE"; fi
    [ -n "$value" ] || return 0
    local IFS=$'\034'
    local -a items=()
    read -r -a items <<< "$value"
    local item
    if [ "${#items[@]}" -gt 0 ]; then
      for item in "${items[@]}"; do
        [ -n "$item" ] || continue
        add_source "${prefix}${item}"
      done
    fi
  }

  # 把 GN 列表中的实现文件存入某个目标源文件数组
  add_target_list() {
    local out_array="$1" name="$2" prefix="${3:-}"
    local value=""
    if assoc_get GN_LISTS "$name"; then value="$ASSOC_VALUE"; fi
    [ -n "$value" ] || return 0
    local IFS=$'\034'
    local -a items=()
    read -r -a items <<< "$value"
    local item path
    if [ "${#items[@]}" -gt 0 ]; then
      for item in "${items[@]}"; do
        [ -n "$item" ] || continue
        path="${prefix}${item}"
        case "$path" in
          *.cpp|*.cc|*.c|*.mm) ;;
          *) continue ;;
        esac
        [ -f "$REPO_ROOT/$path" ] || continue
        if ! assoc_has TARGET_SEEN "$path"; then
          assoc_set TARGET_SEEN "$path" 1
          if [ "$out_array" = EGL_SOURCES ]; then
            EGL_SOURCES+=("$path")
          else
            GLESV2_SOURCES+=("$path")
          fi
          # libGLESv2 / libEGL 实现文件在共享库中也会用到，避免重复编译时保持独立目标
        fi
      done
    fi
  }

  # ---- common / image_util / gpu_info_util ----
  add_gn_list libangle_common_sources
  add_gn_list libangle_common_shader_state_sources
  [ "$EN_CL" = 1 ] && add_gn_list libangle_common_cl_sources
  add_gn_list xxhash_sources

  # 独立 BUILD.gn target 的补充文件（不在 libGLESv2.gni 列表中）
  add_source src/common/angle_version_info.cpp
  add_source src/common/gl_enum_utils.cpp
  add_source src/common/gl_enum_utils_autogen.cpp
  if [ "$PLATFORM" = linux ] || [ "$PLATFORM" = android ]; then
    add_source src/common/linux/dma_buf_utils.cpp
  fi

  # angle_image_util
  add_gn_list libangle_image_util_sources

  # angle_gpu_info_util
  add_gn_list libangle_gpu_info_util_sources
  add_gn_list libangle_gpu_info_util_vulkan_sources
  case "$PLATFORM" in
    android) add_gn_list libangle_gpu_info_util_android_sources ;;
    linux)   add_gn_list libangle_gpu_info_util_linux_sources ;;
    ios)     add_gn_list libangle_gpu_info_util_ios_sources ;;
  esac

  # libANGLE 主体
  add_gn_list libangle_sources
  [ "$EN_CL" = 1 ] && add_gn_list libangle_cl_sources
  [ "$PLATFORM" = ios ] && add_gn_list libangle_mac_sources
  [ "$PLATFORM" = ios ] && add_source src/libANGLE/renderer/driver_utils_ios.mm

  # frame capture
  if [ "$FRAME_CAPTURE" = 1 ]; then
    add_gn_list libangle_capture_sources
    add_source src/common/frame_capture_shared.cpp
    add_source src/common/frame_capture_binary_data.cpp
    add_source src/common/frame_capture_utils.cpp
    add_source src/common/frame_capture_utils_autogen.cpp
    add_source src/libANGLE/capture/validation_expression.cpp
    add_source src/libANGLE/capture/serialize.cpp
    add_source src/common/serializer/JsonSerializer.cpp
  else
    add_source src/libANGLE/capture/FrameCapture_mock.cpp
    add_source src/libANGLE/capture/serialize_mock.cpp
  fi

  # translator / preprocessor
  add_gn_list angle_translator_sources
  add_gn_list angle_translator_essl_symbol_table_sources
  local needs_glsl_base=0
  local needs_glsl_and_vulkan_base=0
  if [ "$EN_ESSL" = 1 ]; then
    needs_glsl_base=1
    add_gn_list angle_translator_essl_sources
  fi
  if [ "$EN_GLSL" = 1 ]; then
    needs_glsl_base=1
    needs_glsl_and_vulkan_base=1
    add_gn_list angle_translator_glsl_sources
    [ "$PLATFORM" = ios ] && add_gn_list angle_translator_glsl_apple_sources
  fi
  if [ "$EN_VULKAN" = 1 ]; then
    needs_glsl_base=1
    needs_glsl_and_vulkan_base=1
    add_gn_list angle_translator_lib_spirv_sources
  fi
  if [ "$EN_MSL" = 1 ]; then
    add_gn_list angle_translator_lib_msl_sources
  fi
  if [ "$EN_IR" = 1 ]; then
    add_gn_list angle_translator_lib_ir_sources
  fi
  [ "$needs_glsl_base" = 1 ] && add_gn_list angle_translator_glsl_base_sources
  [ "$needs_glsl_and_vulkan_base" = 1 ] && add_gn_list angle_translator_glsl_and_vulkan_base_sources
  add_gn_list angle_preprocessor_sources

  # 后端
  if [ "$EN_VULKAN" = 1 ]; then
    add_gn_list vulkan_backend_sources src/libANGLE/renderer/vulkan/
    add_source src/libANGLE/renderer/vulkan/vk_mem_alloc_wrapper.cpp
  fi
  if [ "$EN_GL" = 1 ]; then
    add_gn_list gl_backend_sources src/libANGLE/renderer/gl/
  fi
  if [ "$EN_METAL" = 1 ] || [ "$EN_MSL" = 1 ]; then
    add_gn_list metal_backend_sources src/libANGLE/renderer/metal/
  fi

  # Vulkan loader / ICD / SPIR-V 工具（独立 BUILD.gn target）
  add_source src/common/vulkan/libvulkan_loader.cpp
  add_source src/common/vulkan/vulkan_icd.cpp
  if [ "$PLATFORM" = android ]; then
    add_source src/common/driver_helper.cpp
  fi
  if [ "$EN_VULKAN" = 1 ] || [ "$EN_CL" = 1 ]; then
    add_source src/common/spirv/angle_spirv_utils.cpp
    add_source src/common/spirv/spirv_instruction_builder_autogen.cpp
    add_source src/common/spirv/spirv_instruction_parser_autogen.cpp
  fi

  # libEGL / libGLESv2 目标源文件
  add_target_list EGL_SOURCES libegl_sources
  add_target_list GLESV2_SOURCES libglesv2_entry_point_sources
  add_target_list GLESV2_SOURCES libglesv2_sources
  if [ "$EN_CL" = 1 ]; then
    add_target_list GLESV2_SOURCES libglesv2_cl_sources
  fi

  # ANGLE_SOURCES 去重并保持首次出现顺序
  if [ "${#ANGLE_SOURCES[@]}" -gt 0 ]; then
    local -a _deduped=()
    local _line
    while IFS= read -r _line; do
      [ -n "$_line" ] && _deduped+=("$_line")
    done < <(printf '%s\n' "${ANGLE_SOURCES[@]}" | awk '!seen[$0]++')
    ANGLE_SOURCES=("${_deduped[@]}")
  fi
  return 0
}

# ============================================================
# 6. 依赖拉取（纯 bash）与 Android NDK
# ============================================================

fetch_deps() {
  if [ "${SKIP_DEPS:-0}" = "1" ]; then
    echo ">>> 跳过依赖拉取 (SKIP_DEPS=1)"
    return 0
  fi

  echo ">>> 拉取依赖 (GitHub 镜像, bash)..."

  export GIT_TERMINAL_PROMPT=0

  # ---- .gitmodules 解析 ----
  local -a MOD_URL_KEYS=() MOD_URL_VALS=()
  local -a MOD_COND_KEYS=() MOD_COND_VALS=()
  local path url cond
  while IFS=$'\034' read -r path cond url; do
    [ -n "$path" ] || continue
    assoc_set MOD_URL "$path" "$url"
    assoc_set MOD_COND "$path" "$cond"
  done < <(awk '
    /^[[:space:]]*\[submodule[[:space:]]+"/ {
      if (path != "") print path "\034" cond "\034" url
      path = ""; url = ""; cond = ""
      next
    }
    /^[[:space:]]*path[[:space:]]*=/ {
      line = $0; sub(/^[^=]*=[[:space:]]*/, "", line); sub(/[[:space:]]*$/, "", line)
      path = line; next
    }
    /^[[:space:]]*url[[:space:]]*=/ {
      line = $0; sub(/^[^=]*=[[:space:]]*/, "", line); sub(/[[:space:]]*$/, "", line)
      url = line; next
    }
    /^[[:space:]]*gclient-condition[[:space:]]*=/ {
      line = $0; sub(/^[^=]*=[[:space:]]*/, "", line); sub(/[[:space:]]*$/, "", line)
      cond = line; next
    }
    END { if (path != "") print path "\034" cond "\034" url }
  ' .gitmodules)

  # ---- 默认排除列表（与默认后端集合保持同步） ----
  local -a EXCLUDES_KEYS=() EXCLUDES_VALS=()
  local ex
  for ex in \
    third_party/dawn third_party/perfetto \
    third_party/OpenCL-CTS/src third_party/OpenCL-Docs/src \
    third_party/OpenCL-ICD-Loader/src third_party/clspv/src \
    third_party/SwiftShader \
    third_party/mesa/src third_party/meson third_party/libdrm/src third_party/llvm/src \
    tools/clang tools/mb tools/md_browser tools/memory tools/perf \
    tools/protoc_wrapper tools/valgrind tools/win tools/python tools/rust tools/android \
    testing third_party/android_build_tools third_party/android_deps \
    third_party/android_platform third_party/android_sdk third_party/ijar \
    third_party/flatbuffers/src third_party/requests/src third_party/cpu_features/src \
    third_party/libpng/src third_party/colorama/src \
    third_party/rust third_party/partition_alloc \
    third_party/clang-format/script third_party/VK-GL-CTS/src third_party/gles1_conform \
    third_party/googletest/src third_party/vulkan-tools/src \
    third_party/vulkan-validation-layers/src third_party/lunarg-vulkantools/src \
    third_party/OpenGL-Registry/src \
    third_party/wayland/src third_party/wayland-protocols/src \
    third_party/cherry third_party/Python-Markdown third_party/jinja2 \
    third_party/markupsafe third_party/jsoncpp third_party/catapult \
    third_party/gles1_conform third_party/depot_tools third_party/vulkan-deps \
    third_party/glslang/src third_party/re2/src third_party/zstd/src \
    third_party/protobuf third_party/expat/src third_party/EGL-Registry/src \
    third_party/spirv-cross/src third_party/vulkan-loader/src \
    third_party/vulkan-utility-libraries/src third_party/six build; do
    assoc_set EXCLUDES "$ex" 1
  done

  # 按选项跳过用不到的依赖
  if ! pbool angle_enable_abseil false; then
    assoc_set EXCLUDES "third_party/abseil-cpp" 1
  fi
  if ! pbool angle_has_astc_encoder false; then
    assoc_set EXCLUDES "third_party/astc-encoder/src" 1
  fi
  if [ "$FRAME_CAPTURE" != 1 ]; then
    assoc_set EXCLUDES "third_party/rapidjson/src" 1
  fi
  if [ "$NEED_VULKAN_DEPS" != 1 ]; then
    assoc_set EXCLUDES "third_party/spirv-headers/src" 1
    assoc_set EXCLUDES "third_party/spirv-tools/src" 1
    assoc_set EXCLUDES "third_party/vulkan_memory_allocator" 1
  fi
  if [ "$EN_LIBCXX_UNSTABLE" != 1 ]; then
    assoc_set EXCLUDES "buildtools" 1
    assoc_set EXCLUDES "third_party/libc++/src" 1
    assoc_set EXCLUDES "third_party/libc++abi/src" 1
    assoc_set EXCLUDES "third_party/libunwind/src" 1
    assoc_set EXCLUDES "third_party/llvm-libc/src" 1
  fi

  local -a EXTRA_INCLUDE_KEYS=() EXTRA_INCLUDE_VALS=()
  if [ -n "${DEPS_INCLUDE:-}" ]; then
    local IFS=,
    for ex in ${DEPS_INCLUDE}; do
      [ -n "$ex" ] && assoc_set EXTRA_INCLUDE "$ex" 1
    done
  fi
  local FORCE_DEPS="${DEPS_FORCE:-0}"

  local HOST_OS
  case "$(uname -s)" in
    Darwin*) HOST_OS=mac ;;
    MINGW*|MSYS*|CYGWIN*) HOST_OS=win ;;
    *) HOST_OS=linux ;;
  esac

  # ---- gclient-condition 求值 ----
  local -a _COND_TOKENS=()
  local _COND_POS=0
  _cond_peek() { printf '%s' "${_COND_TOKENS[$_COND_POS]:-}"; }
  _cond_consume() { _COND_POS=$((_COND_POS + 1)); }
  _cond_parse_atom() {
    local tok; tok="$(_cond_peek)"; _cond_consume
    if [ "$tok" = "(" ]; then
      _cond_parse_or; local r=$?
      [ "$(_cond_peek)" = ")" ] && _cond_consume
      return $r
    fi
    if [ "$(_cond_peek)" = "==" ]; then
      _cond_consume
      local right; right="$(_cond_peek)"; _cond_consume
      local lval="$tok"
      case "$tok" in
        host_os) lval="$HOST_OS" ;;
      esac
      [ "$lval" = "$right" ]; return $?
    fi
    case "$tok" in
      build_with_chromium) return 1 ;;
      checkout_android) [ "$PLATFORM" = android ]; return $? ;;
      checkout_linux) [ "$PLATFORM" = linux ]; return $? ;;
      checkout_mac) [ "$PLATFORM" = mac ]; return $? ;;
      checkout_win) [ "$PLATFORM" = win ]; return $? ;;
      checkout_ios) [ "$PLATFORM" = ios ]; return $? ;;
      checkout_angle_dawn_deps) return 1 ;;
      checkout_angle_cl_deps) return 1 ;;
      checkout_angle_mesa) return 1 ;;
      checkout_angle_partition_alloc) return 1 ;;
      true) return 0 ;;
      false) return 1 ;;
      *) return 0 ;; # 未知条件：保守视为真，宁可多拉
    esac
  }
  _cond_parse_not() {
    if [ "$(_cond_peek)" = "not" ]; then
      _cond_consume
      if _cond_parse_not; then return 1; else return 0; fi
    fi
    _cond_parse_atom
  }
  _cond_parse_and() {
    local l r
    if _cond_parse_not; then l=0; else l=1; fi
    while [ "$(_cond_peek)" = "and" ]; do
      _cond_consume
      if _cond_parse_not; then r=0; else r=1; fi
      if [ "$l" = 0 ] && [ "$r" = 0 ]; then l=0; else l=1; fi
    done
    return $l
  }
  _cond_parse_or() {
    local l r
    if _cond_parse_and; then l=0; else l=1; fi
    while [ "$(_cond_peek)" = "or" ]; do
      _cond_consume
      if _cond_parse_and; then r=0; else r=1; fi
      if [ "$l" = 0 ] || [ "$r" = 0 ]; then l=0; else l=1; fi
    done
    return $l
  }
  evaluate_condition() {
    local condition="$1"
    local normalized
    normalized=$(printf '%s' "$condition" | sed -E 's/\(/ ( /g; s/\)/ ) /g; s/==/ == /g; s/"/ /g')
    _COND_TOKENS=()
    if [ -n "${normalized// /}" ]; then
      read -r -a _COND_TOKENS <<< "$normalized"
    fi
    _COND_POS=0
    [ "${#_COND_TOKENS[@]}" -eq 0 ] && return 0
    _cond_parse_or
  }

  # ---- URL 映射 ----
  local MAPPED_URL="" MAPPED_IS_GH=0 MAPPED_SPARSE_SUBDIR=""
  map_url_to_github() {
    local u="$1"
    MAPPED_IS_GH=0
    MAPPED_SPARSE_SUBDIR=""
    if [[ "$u" == https://github.com/* ]]; then
      MAPPED_URL="$u"
      MAPPED_IS_GH=1
      return 0
    fi
    if [[ "$u" =~ ^https://chromium\.googlesource\.com/external/github\.com/(.+)$ ]]; then
      local p="${BASH_REMATCH[1]}"
      p="${p%.git}"
      # Chromium 的 llvm-project/<subproject> 指向 llvm-project 单体仓库的
      # 对应子目录；走 GitHub partial clone + sparse-checkout，只拉该子目录。
      if [[ "$p" == llvm/llvm-project/* ]]; then
        MAPPED_URL="https://github.com/llvm/llvm-project.git"
        MAPPED_SPARSE_SUBDIR="${p#llvm/llvm-project/}"
        MAPPED_IS_GH=0
      else
        MAPPED_URL="https://github.com/${p}.git"
        MAPPED_IS_GH=1
      fi
      return 0
    fi
    if [[ "$u" == https://chromium.googlesource.com/chromium/src/* ]]; then
      local p="${u#https://chromium.googlesource.com/chromium/src/}"
      p="${p%.git}"
      MAPPED_URL="https://github.com/chromium-full-mirror/chromium_src_${p//\//_}.git"
      MAPPED_IS_GH=1
      return 0
    fi
    if [[ "$u" == https://chromium.googlesource.com/chromium/tools/* ]]; then
      local p="${u#https://chromium.googlesource.com/chromium/tools/}"
      p="${p%.git}"
      MAPPED_URL="https://github.com/chromium-full-mirror/chromium_tools_${p//\//_}.git"
      MAPPED_IS_GH=1
      return 0
    fi
    case "$u" in
      https://swiftshader.googlesource.com/SwiftShader*) MAPPED_URL="https://github.com/google/swiftshader.git"; MAPPED_IS_GH=1; return 0 ;;
      https://dawn.googlesource.com/dawn*) MAPPED_URL="https://github.com/google/dawn.git"; MAPPED_IS_GH=1; return 0 ;;
      https://chromium.googlesource.com/vulkan-deps*) MAPPED_URL="https://github.com/google/vulkan-deps.git"; MAPPED_IS_GH=1; return 0 ;;
      https://chromium.googlesource.com/catapult*) MAPPED_URL="https://github.com/google/catapult.git"; MAPPED_IS_GH=1; return 0 ;;
    esac
    MAPPED_URL="$u"
    MAPPED_IS_GH=0
  }

  pinned_sha() {
    local p="$1" line
    line=$(git ls-tree HEAD -- "$p" 2>/dev/null | head -1 || true)
    if [[ "$line" == 160000\ commit\ *$'\t'* ]]; then
      printf '%s' "$line" | awk '{print $3}'
      return 0
    fi
    return 1
  }

  # GitHub 仓库：直接浅克隆默认分支，不经过 chromium.googlesource.com
  clone_github_default() {
    local p="$1" u="$2"
    local full="$REPO_ROOT/$p"

    if [ -e "$full" ] && [ ! -e "$full/.git" ]; then
      echo "[clean] $p: 目录不是有效 git 仓库，重置"
      rm -rf "$full"
    fi
    if [ -e "$full" ] && [ "$FORCE_DEPS" = 1 ]; then
      echo "[reset] $p"
      rm -rf "$full"
    fi

    git config "submodule.$p.url" "$u" >/dev/null 2>&1 || true

    if [ -e "$full/.git" ]; then
      echo "[update] $p <- $u (默认分支)"
      if git -C "$full" remote set-url origin "$u" >/dev/null 2>&1 || \
         git -C "$full" remote add origin "$u" >/dev/null 2>&1; then
        if git -C "$full" fetch --depth 1 origin HEAD >/dev/null 2>&1 && \
           git -C "$full" reset --hard -q FETCH_HEAD >/dev/null 2>&1; then
          echo "[ok] $p @ $(git -C "$full" rev-parse --short HEAD) (默认分支)"
          return 0
        fi
      fi
      echo "[warn] $p: 更新默认分支失败，沿用现有版本" >&2
      return 0
    fi

    mkdir -p "$(dirname "$full")"
    echo "[clone] $p <- $u (默认分支, depth 1)"
    if ! git clone --depth 1 "$u" "$full" >/dev/null 2>&1; then
      rm -rf "$full"
      echo "[fail] $p: git clone 失败" >&2
      return 1
    fi
    echo "[ok] $p @ $(git -C "$full" rev-parse --short HEAD) (默认分支)"
    return 0
  }

  already_ok() {
    local p="$1" sha="$2"
    [ -e "$REPO_ROOT/$p/.git" ] || return 1
    local cur
    cur=$(git -C "$REPO_ROOT/$p" rev-parse HEAD 2>/dev/null || true)
    [ "$cur" = "$sha" ]
  }

  clone_submodule() {
    local p="$1" u="$2" sha="$3"
    local full="$REPO_ROOT/$p"
    if already_ok "$p" "$sha"; then
      echo "[skip] $p 已是 ${sha:0:10}"
      return 0
    fi

    if [ -e "$full" ]; then
      if [ ! -e "$full/.git" ]; then
        echo "[clean] $p: 目录不是有效 submodule，重置"
        rm -rf "$full"
      elif [ "$FORCE_DEPS" = 1 ]; then
        echo "[reset] $p"
        rm -rf "$full"
      fi
    fi

    # 不修改受跟踪的 .gitmodules，只更新本地配置
    git config "submodule.$p.url" "$u" >/dev/null 2>&1 || true

    echo "[fetch] $p <- $u @ ${sha:0:10}"
    local mod_dir="$REPO_ROOT/.git/modules/$p"
    if [ ! -d "$mod_dir" ]; then
      mkdir -p "$mod_dir"
      git init -q --bare "$mod_dir" >/dev/null 2>&1 || true
    fi
    git -C "$mod_dir" remote set-url origin "$u" >/dev/null 2>&1 || \
      git -C "$mod_dir" remote add origin "$u" >/dev/null 2>&1 || true

    rm -f "$mod_dir/shallow.lock" "$mod_dir/index.lock" "$mod_dir/HEAD.lock"

    if ! git -C "$mod_dir" fetch --depth 1 origin "$sha" >/dev/null 2>&1; then
      if ! git -C "$mod_dir" fetch --depth 50 origin >/dev/null 2>&1; then
        echo "[fail] $p: fetch 失败" >&2
        return 1
      fi
    fi

    if [ -d "$full/.git" ]; then
      rm -rf "$full/.git"
    fi
    mkdir -p "$full"
    local depth rel_mod rel_work ups
    depth=$(awk -F/ '{print NF}' <<< "$p")
    ups=$(printf '../%.0s' $(seq 1 "$depth"))
    rel_mod="${ups}.git/modules/$p"
    printf 'gitdir: %s\n' "$rel_mod" > "$full/.git"

    ups=$(printf '../%.0s' $(seq 1 $((2 + depth))))
    rel_work="${ups}${p}"
    git -C "$mod_dir" config core.bare false >/dev/null 2>&1 || true
    git -C "$mod_dir" config core.worktree "$rel_work" >/dev/null 2>&1 || true

    if ! git -C "$full" checkout -q -f "$sha" >/dev/null 2>&1; then
      echo "[fail] $p: checkout 失败" >&2
      return 1
    fi
    if ! already_ok "$p" "$sha"; then
      echo "[fail] $p: SHA 不匹配 (期望 ${sha:0:10})" >&2
      return 1
    fi
    echo "[ok] $p @ ${sha:0:10}"
    return 0
  }

  # LLVM 单体仓库 partial clone：只检出指定子目录，避免完整克隆 llvm-project。
  clone_llvm_sparse() {
    local p="$1" u="$2" sha="$3" subdir="$4"
    local full="$REPO_ROOT/$p"
    if [ -e "$full/.git" ] && [ -n "$(ls -A "$full" 2>/dev/null)" ] && \
       [ "$(git -C "$full" rev-parse HEAD 2>/dev/null || true)" = "$sha" ]; then
      echo "[skip] $p 已是 ${sha:0:10} (sparse:$subdir)"
      git config "submodule.$p.ignore" all >/dev/null 2>&1 || true
      return 0
    fi

    rm -rf "$full"
    mkdir -p "$full"
    echo "[sparse] $p <- $u @ ${sha:0:10} ($subdir)"
    git -C "$full" init -q
    git -C "$full" remote add origin "$u"
    git -C "$full" config remote.origin.promisor true
    git -C "$full" config remote.origin.partialclonefilter blob:none
    git -C "$full" config core.sparseCheckout true
    # 显式关闭 cone 模式，避免 `/libcxx/` 模式在 cone 模式下不生效。
    git -C "$full" config core.sparseCheckoutCone false
    mkdir -p "$full/.git/info"
    printf '/%s/\n' "$subdir" > "$full/.git/info/sparse-checkout"

    if ! git -C "$full" fetch --depth 1 --filter=blob:none origin "$sha" >/dev/null 2>&1; then
      if ! git -C "$full" fetch --filter=blob:none origin "$sha" >/dev/null 2>&1; then
        echo "[fail] $p: sparse fetch 失败" >&2
        return 1
      fi
    fi
    if ! git -C "$full" checkout -q -f "$sha" >/dev/null 2>&1; then
      echo "[fail] $p: sparse checkout 失败" >&2
      return 1
    fi
    git config "submodule.$p.ignore" all >/dev/null 2>&1 || true
    echo "[ok] $p @ ${sha:0:10} ($subdir, sparse)"
    return 0
  }

  # ---- 计算待拉取列表 ----
  local LLVM_PROJECT_URL="https://github.com/llvm/llvm-project.git"
  local LLVM_PROJECT_SHA
  LLVM_PROJECT_SHA=$(pinned_sha "third_party/llvm/src" 2>/dev/null || true)
  if [ -z "$LLVM_PROJECT_SHA" ] && [ -f DEPS ]; then
    LLVM_PROJECT_SHA=$(sed -n 's#.*external/github.com/llvm/llvm-project@\([0-9a-f]*\)'"'"'.*#\1#p' DEPS | head -1)
  fi
  local -a SEL_PATH=() SEL_URL=() SEL_SHA=() SEL_GH=() SEL_SPARSE=()
  local -a all_paths=()
  local _mod_key
  while IFS= read -r _mod_key; do
    if [ -n "$_mod_key" ]; then all_paths+=("$_mod_key"); fi
  done < <(if [ "${#MOD_URL_KEYS[@]}" -gt 0 ]; then printf '%s\n' "${MOD_URL_KEYS[@]}"; fi | sort)
  local idx=0
  if [ "${#all_paths[@]}" -gt 0 ]; then
    for path in "${all_paths[@]}"; do
      if assoc_has EXCLUDES "$path" && ! assoc_has EXTRA_INCLUDE "$path"; then
        continue
      fi
      cond=""
      if assoc_get MOD_COND "$path"; then cond="$ASSOC_VALUE"; fi
      if ! evaluate_condition "$cond"; then
        continue
      fi
      local _mod_url=""
      if assoc_get MOD_URL "$path"; then _mod_url="$ASSOC_VALUE"; fi
      map_url_to_github "$_mod_url"
      if [ -n "$MAPPED_SPARSE_SUBDIR" ]; then
        if [ -z "$LLVM_PROJECT_SHA" ]; then
          echo "[skip] $path: DEPS 中无 llvm-project pinned SHA"
          continue
        fi
        sha="$LLVM_PROJECT_SHA"
      elif [ "$MAPPED_IS_GH" = 1 ]; then
        sha="default"
      else
        if ! sha=$(pinned_sha "$path"); then
          echo "[skip] $path: 索引中无 pinned SHA"
          continue
        fi
      fi
      SEL_PATH[$idx]="$path"
      SEL_URL[$idx]="$MAPPED_URL"
      SEL_SHA[$idx]="$sha"
      SEL_GH[$idx]="$MAPPED_IS_GH"
      SEL_SPARSE[$idx]="$MAPPED_SPARSE_SUBDIR"
      idx=$((idx + 1))
    done
  fi

  echo "=== 计划拉取 ${idx} 个 submodule (platform=${PLATFORM} arch=${ARCH} mode=${MODE}) ==="
  local i tag
  for ((i = 0; i < idx; i++)); do
    if [ -n "${SEL_SPARSE[$i]}" ]; then
      tag="sparse"
      printf '  [%s] %-44s %-8s %s (%s)\n' "$tag" "${SEL_PATH[$i]}" "${SEL_SHA[$i]:0:10}" "${SEL_URL[$i]}" "${SEL_SPARSE[$i]}"
    elif [ "${SEL_GH[$i]}" = 1 ]; then
      tag="github"
      printf '  [%s] %-44s %-8s %s\n' "$tag" "${SEL_PATH[$i]}" "main" "${SEL_URL[$i]}"
    else
      tag="gs    "
      printf '  [%s] %-44s %s  %s\n' "$tag" "${SEL_PATH[$i]}" "${SEL_SHA[$i]:0:10}" "${SEL_URL[$i]}"
    fi
  done

  if [ "${DEPS_LIST:-0}" = "1" ]; then
    return 0
  fi

  local ok=0 failed=0
  for ((i = 0; i < idx; i++)); do
    path="${SEL_PATH[$i]}"; url="${SEL_URL[$i]}"; sha="${SEL_SHA[$i]}"
    if [ -n "${SEL_SPARSE[$i]}" ]; then
      if clone_llvm_sparse "$path" "$url" "$sha" "${SEL_SPARSE[$i]}"; then
        ok=$((ok + 1))
      else
        failed=$((failed + 1))
      fi
    elif [ "${SEL_GH[$i]}" = 1 ]; then
      if clone_github_default "$path" "$url"; then
        ok=$((ok + 1))
      else
        failed=$((failed + 1))
      fi
    else
      if clone_submodule "$path" "$url" "$sha"; then
        ok=$((ok + 1))
      else
        failed=$((failed + 1))
      fi
    fi
  done
  echo ""
  echo "=== 依赖拉取完成: 成功 ${ok}, 失败 ${failed} ==="
  if [ "$failed" -ne 0 ]; then
    echo "[gen_cmake] [warn] 部分依赖拉取失败，继续生成（缺失项会在编译/配置阶段报错）" >&2
  fi
}

ensure_android_ndk() {
  # 仅在 GitHub Actions Ubuntu 上检查/拉取 DEPS 指定的 Android NDK
  [ "${GITHUB_ACTIONS:-}" = "true" ] || return 0
  [ "$(uname -s)" = "Linux" ] || return 0
  [ "$PLATFORM" = android ] || return 0

  local pinned
  pinned=$(sed -n "s/.*'android_ndk_version':[[:space:]]*Str('[^']*@\([^']*\)').*/\1/p" DEPS | head -1)
  if [ -z "$pinned" ]; then
    pinned=$(sed -n "s/.*'android_ndk_version':[[:space:]]*Str('\([^']*\)').*/\1/p" DEPS | head -1)
  fi
  if [ -z "$pinned" ]; then
    echo "[gen_cmake] [warn] 无法从 DEPS 解析 android_ndk_version" >&2
    return 0
  fi

  _ndk_version() {
    local d="$1"
    [ -f "$d/source.properties" ] || return 0
    awk -F= '/^Pkg.Revision[[:space:]]*=/ {
      v=$2; gsub(/^[ \t]+|[ \t\r]+$/, "", v); print v; exit
    }' "$d/source.properties"
  }

  local -a candidates=()
  local v d ndk_root_val
  for v in ANDROID_NDK_ROOT ANDROID_NDK_HOME ANDROID_NDK ANDROID_NDK_LATEST_HOME; do
    case "$v" in
      ANDROID_NDK_ROOT)        ndk_root_val="${ANDROID_NDK_ROOT:-}" ;;
      ANDROID_NDK_HOME)        ndk_root_val="${ANDROID_NDK_HOME:-}" ;;
      ANDROID_NDK)             ndk_root_val="${ANDROID_NDK:-}" ;;
      ANDROID_NDK_LATEST_HOME) ndk_root_val="${ANDROID_NDK_LATEST_HOME:-}" ;;
      *) ndk_root_val="" ;;
    esac
    if [ -n "$ndk_root_val" ] && [ -f "$ndk_root_val/source.properties" ]; then
      candidates+=("$ndk_root_val")
    fi
  done
  local sdk_root="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
  if [ -z "$sdk_root" ]; then
    for d in /usr/local/lib/android/sdk "$HOME/Android/Sdk" "$HOME/Library/Android/sdk"; do
      if [ -d "$d/ndk" ]; then sdk_root="$d"; break; fi
    done
  fi
  if [ -n "$sdk_root" ] && [ -d "$sdk_root/ndk" ]; then
    for d in "$sdk_root"/ndk/*; do
      [ -f "$d/source.properties" ] && candidates+=("$d")
    done
  fi

  local best_root="" best_ver=""
  if [ "${#candidates[@]}" -gt 0 ]; then
    for d in "${candidates[@]}"; do
      v=$(_ndk_version "$d")
      [ -n "$v" ] || continue
      if [ -z "$best_ver" ]; then
        best_root="$d"
        best_ver="$v"
        continue
      fi
      local newer
      newer=$(printf '%s\n%s\n' "$best_ver" "$v" | sort -V | tail -1)
      if [ "$newer" = "$v" ] && [ "$v" != "$best_ver" ]; then
        best_root="$d"
        best_ver="$v"
      fi
    done
  fi

  # 版本是否已满足 pinned（>=）
  local need_fetch=1
  if [ -n "$best_ver" ]; then
    if [ "$(printf '%s\n%s\n' "$pinned" "$best_ver" | sort -V | head -1)" = "$pinned" ]; then
      need_fetch=0
    fi
  fi

  if [ "$need_fetch" = 1 ]; then
    echo ">>> [ndk] 当前 NDK (${best_ver:-未找到}) 低于 DEPS 固定版本 ${pinned}，开始拉取..."
    # 推断 SDK 根目录
    if [ -z "$sdk_root" ] && [ -n "$best_root" ]; then
      case "$best_root" in
        */ndk/*) sdk_root="${best_root%/ndk/*}" ;;
      esac
    fi
    sdk_root="${sdk_root:-/usr/local/lib/android/sdk}"

    local sdkmanager=""
    for v in "$sdk_root/cmdline-tools/latest/bin/sdkmanager" \
             "$sdk_root/tools/bin/sdkmanager" \
             "$(command -v sdkmanager 2>/dev/null || true)"; do
      if [ -n "$v" ] && [ -x "$v" ]; then sdkmanager="$v"; break; fi
    done

    local installed_root=""
    if [ -n "$sdkmanager" ]; then
      echo "[ndk] 使用 sdkmanager 安装 ndk;${pinned}"
      (set +o pipefail; yes | "$sdkmanager" --sdk_root="$sdk_root" --channel=1 --install "ndk;${pinned}" >/dev/null 2>&1) || true
      if [ -f "$sdk_root/ndk/$pinned/source.properties" ]; then
        installed_root="$sdk_root/ndk/$pinned"
      fi
    fi

    if [ -z "$installed_root" ]; then
      # 直接下载 Google 官方 NDK 归档作为回退（可用 ANGLE_NDK_DOWNLOAD_URL 覆盖）
      local major="${pinned%%.*}"
      local dl_dir="${HOME}/.cache/angle-ndk"
      mkdir -p "$dl_dir"
      local -a dl_urls=()
      if [ -n "${ANGLE_NDK_DOWNLOAD_URL:-}" ]; then
        dl_urls+=("$ANGLE_NDK_DOWNLOAD_URL")
      else
        local repo_base="https://dl.google.com/android/repository"
        local mirror_base="https://googledownloads.cn/android/repository"
        local manifest=""
        local archive_name=""
        local base
        for base in "$repo_base" "$mirror_base"; do
          if command -v curl >/dev/null 2>&1; then
            manifest=$(curl -fsSL --connect-timeout 15 --retry 1 --max-time 30 "$base/repository2-3.xml" 2>/dev/null || true)
          elif command -v wget >/dev/null 2>&1; then
            manifest=$(wget -qO- --timeout=30 "$base/repository2-3.xml" 2>/dev/null || true)
          fi
          [ -n "$manifest" ] && break
        done
        if [ -n "$manifest" ]; then
          # 从 SDK 仓库清单解析该版本在当前平台的实际归档名，
          # 例如 31.0.16996043 对应 android-ndk-r31-beta1-linux-x86_64.zip。
          local host_arch="x64"
          [ "$(uname -m)" = "aarch64" ] && host_arch="aarch64"
          archive_name=$(printf '%s\n' "$manifest" | awk -v pkg="ndk;${pinned}" -v arch="$host_arch" '
            BEGIN { in_pkg=0; in_arch=0; url=""; os=""; harch=""; found=""; any_linux="" }
            index($0, "<remotePackage path=\"" pkg "\">") > 0 { in_pkg=1; next }
            !in_pkg { next }
            /<\/remotePackage>/ { in_pkg=0; in_arch=0; next }
            /<archive>/ { in_arch=1; url=""; os=""; harch=""; next }
            /<\/archive>/ {
              if (in_arch && os == "linux" && url != "") {
                if (harch == arch) { found=url; exit }
                if (any_linux == "") any_linux=url
              }
              in_arch=0; next
            }
            in_arch && /<url>/ { line=$0; sub(/.*<url>/, "", line); sub(/<\/url>.*/, "", line); url=line }
            in_arch && /<host-os>/ { line=$0; sub(/.*<host-os>/, "", line); sub(/<\/host-os>.*/, "", line); os=line }
            in_arch && /<host-arch>/ { line=$0; sub(/.*<host-arch>/, "", line); sub(/<\/host-arch>.*/, "", line); harch=line }
            END { if (found != "") print found; else if (any_linux != "") print any_linux }
          ') || archive_name=""
        fi
        if [ -n "$archive_name" ]; then
          dl_urls+=("$repo_base/$archive_name")
          dl_urls+=("$mirror_base/$archive_name")
        fi
        # 兼容旧版 NDK 归档命名（android-ndk-rXX-linux.zip）
        dl_urls+=("$repo_base/android-ndk-r${major}-linux.zip")
        dl_urls+=("$mirror_base/android-ndk-r${major}-linux.zip")
      fi
      local dl_url=""
      local zip_file=""
      local dl_ok=0
      if [ "${#dl_urls[@]}" -gt 0 ]; then
        for dl_url in "${dl_urls[@]}"; do
          zip_file="$dl_dir/$(basename "$dl_url")"
          echo "[ndk] 回退下载: $dl_url"
          rm -f "$zip_file"
          if command -v curl >/dev/null 2>&1; then
            if curl -fL --retry 3 --connect-timeout 30 -o "$zip_file" "$dl_url"; then dl_ok=1; break; fi
          elif command -v wget >/dev/null 2>&1; then
            if wget -q -O "$zip_file" "$dl_url"; then dl_ok=1; break; fi
          fi
        done
      fi
      if [ "$dl_ok" = 1 ] && [ -n "$zip_file" ] && [ -f "$zip_file" ] && command -v unzip >/dev/null 2>&1; then
        rm -rf "$dl_dir/extract"
        mkdir -p "$dl_dir/extract"
        unzip -q -o "$zip_file" -d "$dl_dir/extract" || true
        local extracted
        extracted=$(find "$dl_dir/extract" -maxdepth 1 -mindepth 1 -type d | head -1 || true)
        if [ -n "$extracted" ] && [ -f "$extracted/source.properties" ]; then
          installed_root="$dl_dir/$pinned"
          rm -rf "$installed_root"
          mv "$extracted" "$installed_root"
        fi
      else
        echo "[gen_cmake] [warn] NDK 下载失败或缺少 unzip" >&2
      fi
    fi

    if [ -n "$installed_root" ]; then
      local got_ver
      got_ver=$(_ndk_version "$installed_root")
      best_root="$installed_root"
      best_ver="$got_ver"
      if [ "$got_ver" != "$pinned" ]; then
        echo "[gen_cmake] [warn] 获取到的 NDK 版本为 ${got_ver}，DEPS 指定为 ${pinned}" >&2
      fi
    else
      echo "[gen_cmake] [warn] 无法获取 NDK ${pinned}，继续使用当前 NDK (${best_root:-无})" >&2
    fi
  fi

  if [ -n "$best_root" ]; then
    export ANGLE_NDK_ROOT="$best_root"
    if [ -n "${GITHUB_ENV:-}" ]; then
      echo "ANGLE_NDK_ROOT=$best_root" >> "$GITHUB_ENV"
    fi
    echo "[ndk] 使用 NDK: $best_root (Revision ${best_ver}, DEPS ${pinned})"
  fi
}

# ============================================================
# 7. 编译/链接参数
# ============================================================

add_flags() {
  CFLAGS=(); CXXFLAGS=(); LDFLAGS=(); COMPILE_OPTS=()
  local _flag
  while IFS= read -r _flag; do
    if [ -n "$_flag" ]; then CFLAGS+=("$_flag"); fi
  done < <(plist angle_extra_cflags)
  while IFS= read -r _flag; do
    if [ -n "$_flag" ]; then CXXFLAGS+=("$_flag"); fi
  done < <(plist angle_extra_cflags_cc)
  while IFS= read -r _flag; do
    if [ -n "$_flag" ]; then LDFLAGS+=("$_flag"); fi
  done < <(plist angle_extra_ldflags)
  COMPILE_OPTS=()
  if [ "${#CFLAGS[@]}" -gt 0 ]; then COMPILE_OPTS+=("${CFLAGS[@]}"); fi
  if [ "${#CXXFLAGS[@]}" -gt 0 ]; then COMPILE_OPTS+=("${CXXFLAGS[@]}"); fi

  # CMake 会对 target_compile_options 做去重（只按完整 token 比较）。
  # 像 "-mllvm -inline-threshold=350 -mllvm -inlinehint-threshold=600"
  # 这类连续参数中重复出现的 "-mllvm" 会被合并成一次，导致后面的
  # LLVM 参数失去 "-mllvm" 前缀而被 clang 当成驱动参数报错。
  # 合并成单个 token "-mllvm=<arg>" 可避免被拆散。
  local -a merged_opts=()
  local _i=0 _n=${#COMPILE_OPTS[@]} _o
  if [ "$_n" -gt 0 ]; then
    while [ "$_i" -lt "$_n" ]; do
      _o="${COMPILE_OPTS[$_i]}"
      if [ "$_o" = "-mllvm" ] && [ $((_i + 1)) -lt "$_n" ]; then
        merged_opts+=("-mllvm=${COMPILE_OPTS[$((_i + 1))]}")
        _i=$((_i + 2))
      else
        merged_opts+=("$_o")
        _i=$((_i + 1))
      fi
    done
    COMPILE_OPTS=("${merged_opts[@]}")
  fi

  local -a filtered=()
  local o
  if [ "${#LDFLAGS[@]}" -gt 0 ]; then
    for o in "${LDFLAGS[@]}"; do
      if [ "$PLATFORM" = ios ]; then
        case "$o" in -fuse-ld=*|-Wl,--*) continue ;; esac
      elif [ "$PLATFORM" = linux ] && ! command -v ld.lld >/dev/null 2>&1; then
        case "$o" in -fuse-ld=lld|-flto=thin|-Wl,--lto*) continue ;; esac
      fi
      filtered+=("$o")
    done
  fi
  LDFLAGS=()
  if [ "${#filtered[@]}" -gt 0 ]; then
    LDFLAGS=("${filtered[@]}")
  fi

  # Chromium 自带 libc++ 的编译参数（与 build/config/c++/BUILD.gn 对齐）。
  if [ "$EN_LIBCXX_UNSTABLE" = 1 ]; then
    COMPILE_OPTS+=(
      "-nostdinc++"
      '-isystem${ANGLE_ROOT}/third_party/libc++/src/include'
      '-isystem${ANGLE_ROOT}/third_party/libc++abi/src/include'
      '-isystem${ANGLE_ROOT}/third_party/llvm-libc/src'
      '-I${ANGLE_ROOT}/buildtools/third_party/libc++'
    )
    LDFLAGS+=("-nostdlib++")
    [ "$PLATFORM" = android ] && LDFLAGS+=("--unwindlib=none")
  fi
}

# ============================================================
# 8. 生成 CMakeLists.txt（入口）
# ============================================================

gen_cmake() {
  # 所有阶段都在这里按顺序执行
  parse_args "$@"
  read_dir_structure
  ensure_android_ndk
  read_properties
  init_backends
  fetch_deps
  finalize_libcxx
  read_gni_lists
  collect_sources
  add_flags

  # ---- 编译宏 ----
  # 布尔功能宏仅在启用时定义，与 GN 的 `defines += [ "ANGLE_ENABLE_..." ]`
  # 语义一致。代码中不少地方用 `#ifdef` / `#if defined(...)` 判断，
  # 定义为 0 仍会被视为已定义（例如 ANGLE_ENABLE_METAL=0 会误编译 Metal 路径）。
  DEFINES=(
    "ANGLE_STATIC=0" "ANGLE_EXPORT=" "ANGLE_UTIL_EXPORT=" "EGLAPI=" "GL_APICALL=" "GL_API="
    "ANGLE_EGL_LIBRARY_NAME=\"libEGL${ANGLE_LIBS_SUFFIX}\""
    "ANGLE_GLESV2_LIBRARY_NAME=\"libGLESv2${ANGLE_LIBS_SUFFIX}\""
    "ANGLE_VULKAN_SECONDARIES_EGL_LIBRARY_NAME=\"libEGL_vulkan_secondaries${ANGLE_LIBS_SUFFIX}\""
    "ANGLE_VULKAN_SECONDARIES_GLESV2_LIBRARY_NAME=\"libGLESv2_vulkan_secondaries${ANGLE_LIBS_SUFFIX}\""
    "USE_ANGLE=1"
    "ANGLE_VULKAN_ENABLED=$(boolv $EN_VULKAN)"
    "ANGLE_HAS_FRAME_CAPTURE=$(boolv $FRAME_CAPTURE)"
    "ANGLE_CAPTURE_ENABLED=$(boolv $FRAME_CAPTURE)"
    "TYPEDEF_OGL_EGLIMAGE_H_" "ANGLE_SOUND=0" "ANGLE_EVENT_TRACKING=0"
    "ANGLE_FEATURE_WEBGL=0" "ANGLE_FEATURE_WEBGL2=0" "ANGLE_FEATURE_WEBGL_COMPATIBILITY=0"
    "ANGLE_FEATURE_WEBGPU=0" "ANGLE_FEATURE_CL=$(boolv $EN_CL)" "ANGLE_FEATURE_OPENCL=$(boolv $EN_CL)"
    "ANGLE_FEATURE_PROGRAM_CACHE=0" "ANGLE_FEATURE_GL_ANGLE_robustness=0"
    "GL_ANGLE_no_alias_multitexture=1"
  )
  if pbool angle_assert_always_on false || [ "$MODE" != release ]; then
    DEFINES+=("ANGLE_ENABLE_ASSERTS=1")
  fi
  [ "$EN_VULKAN" = 1 ] && DEFINES+=("ANGLE_ENABLE_VULKAN=1")
  [ "$EN_GL" = 1 ] && DEFINES+=("ANGLE_ENABLE_GL=1")
  [ "$EN_GLSL" = 1 ] && DEFINES+=("ANGLE_ENABLE_GLSL=1")
  [ "$EN_ESSL" = 1 ] && DEFINES+=("ANGLE_ENABLE_ESSL=1")
  [ "$EN_METAL" = 1 ] && DEFINES+=("ANGLE_ENABLE_METAL=1")
  [ "$EN_MSL" = 1 ] && DEFINES+=("ANGLE_ENABLE_MSL=1")
  pbool angle_enable_trace false && DEFINES+=("ANGLE_ENABLE_TRACE=1")
  pbool angle_enable_perf_counter_output false && DEFINES+=("ANGLE_ENABLE_PERF_COUNTER_OUTPUT=1")
  [ "$EN_EXPLICIT_CONTEXT" = 1 ] && DEFINES+=("ANGLE_ENABLE_EXPLICIT_CONTEXT=1")
  [ "$FRAME_CAPTURE" = 1 ] && DEFINES+=("ANGLE_HAS_RAPIDJSON=1")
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
      DEFINES+=(PLATFORM_IOS=1 TARGET_OS_IPHONE=1 IOS=1 ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1 VK_USE_PLATFORM_METAL_EXT=1)
      # arm64e（VFL/VMM hook 环境）pthread TLS 不可靠，强制走标准 thread_local。
      if [ "$ARCH" = arm64e ]; then DEFINES+=(ANGLE_USE_STD_THREAD_LOCAL=1); fi ;;
  esac
  case "$ARCH" in
    arm64|arm64e) DEFINES+=(__ARM_NEON__=1) ;;
  esac
  if [ "$EN_LIBCXX_UNSTABLE" = 1 ]; then
    DEFINES+=(
      _LIBCPP_ABI_UNSTABLE
      "_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE"
      _LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS
      _LIBCXXABI_DISABLE_VISIBILITY_ANNOTATIONS
      _LIBCPP_INSTRUMENTED_WITH_ASAN=0
    )
    local _libcxx_rev _clang_rev _ndk_roll _xcode_build
    _libcxx_rev="$(read_libcxx_revision)"
    [ -n "$_libcxx_rev" ] && DEFINES+=("CR_LIBCXX_REVISION=$_libcxx_rev")
    _clang_rev="$(read_clang_revision)"
    [ -n "$_clang_rev" ] && DEFINES+=("CR_CLANG_REVISION=\"$_clang_rev\"")
    if [ "$PLATFORM" = android ]; then
      _ndk_roll="$(read_android_ndk_version_roll)"
      [ -n "$_ndk_roll" ] && DEFINES+=("ANDROID_NDK_VERSION_ROLL=$_ndk_roll")
    elif [ "$PLATFORM" = ios ]; then
      _xcode_build="$(detect_xcode_build)"
      [ -n "$_xcode_build" ] && DEFINES+=("CR_XCODE_BUILD=$_xcode_build")
    fi
  fi
  if pbool is_debug false; then DEFINES+=(NDEBUG=0); else DEFINES+=(NDEBUG=1); fi

  # ---- 链接库 ----
  LIBS=()
  case "$PLATFORM" in
    android) LIBS=(log android z EGL GLESv2) ;;
    ios)
      { [ "$EN_METAL" = 1 ] || [ "$EN_MSL" = 1 ]; } && LIBS+=(Metal MetalKit QuartzCore)
      LIBS+=(CoreGraphics IOSurface Foundation CoreFoundation) ;;
    linux) LIBS=(z pthread dl) ;;
  esac

  # ---- 嵌套的 CMake 输出辅助 ----
  cmake_quote() { local s="${1//\\/\\\\}"; s="${s//\"/\\\"}"; printf '"%s"' "$s"; }
  emit_sources() { local indent="$1"; shift; local x; for x in ${1+"$@"}; do printf '%s${ANGLE_ROOT}/%s\n' "$indent" "$x"; done; }
  emit_include_dirs() { local indent="$1"; shift; local x; for x in ${1+"$@"}; do printf '%s${ANGLE_ROOT}/%s\n' "$indent" "$x"; done; }
  emit_list_lines() { local indent="$1"; shift; local x; for x in ${1+"$@"}; do printf '%s%s\n' "$indent" "$x"; done; }
  emit_options() {
    local line="" x
    if [ "${#COMPILE_OPTS[@]}" -gt 0 ]; then
      for x in "${COMPILE_OPTS[@]}"; do line+="$(cmake_quote "$x") "; done
    fi
    [ -n "$line" ] && printf '  %s\n' "${line% }"
  }

  mkdir -p "$(dirname "$OUT")"
  local cxxstd=20; pbool use_cxx23 false && cxxstd=23
  local build_type=Debug; [ "$MODE" = release ] && build_type=Release
  local _libcxx_link_targets=""
  {
    cat <<'EOF'
# 自动生成，请勿手工修改。
# 生成器: scripts/gen_cmake.bash
EOF
    echo "# 配置: platform=$PLATFORM arch=$ARCH mode=$MODE"
    cat <<'EOF'

cmake_minimum_required(VERSION 3.16)
EOF
    if [ "$EN_LIBCXX_UNSTABLE" = 1 ]; then
      echo "# ANGLE_USE_CUSTOM_LIBCXX=1"
      if [ "$PLATFORM" = android ]; then
        echo 'set(ANDROID_STL none CACHE STRING "" FORCE)'
      fi
    fi
    cat <<'EOF'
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
EOF
    if [ "$EN_LIBCXX_UNSTABLE" = 1 ]; then
      cat <<'EOF'

# Chromium bundled libc++ (use_custom_libcxx + libcxx_abi_unstable)
include_directories(BEFORE SYSTEM
  "${ANGLE_ROOT}/third_party/libc++/src/include"
  "${ANGLE_ROOT}/third_party/libc++abi/src/include"
  "${ANGLE_ROOT}/third_party/llvm-libc/src"
  "${ANGLE_ROOT}/buildtools/third_party/libc++")
add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:-nostdinc++>")
add_compile_definitions(
  _LIBCPP_ABI_UNSTABLE
  _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE
  _LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS
  _LIBCXXABI_DISABLE_VISIBILITY_ANNOTATIONS
  _LIBCPP_INSTRUMENTED_WITH_ASAN=0
  LIBC_NAMESPACE=__llvm_libc_cr)
EOF
      if [ "$PLATFORM" = android ]; then
        echo "add_compile_definitions(_LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE)"
      fi
      cat <<'EOF'

add_library(angle_libcxx STATIC
  ${ANGLE_ROOT}/third_party/libc++/src/src/algorithm.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/any.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/atomic.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/barrier.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/bind.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/call_once.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/charconv.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/chrono.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/condition_variable.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/condition_variable_destructor.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/debugging.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/error_category.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/exception.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/filesystem/directory_iterator.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/filesystem/filesystem_clock.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/filesystem/filesystem_error.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/filesystem/operations.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/filesystem/path.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/functional.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/future.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/hash.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/ios.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/ios.instantiations.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/iostream.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/locale.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/memory.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/mutex.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/mutex_destructor.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/new.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/new_handler.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/new_helpers.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/optional.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/random.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/random_shuffle.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/regex.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/ryu/d2fixed.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/ryu/d2s.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/ryu/f2s.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/shared_mutex.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/stdexcept.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/string.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/strstream.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/system_error.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/thread.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/typeinfo.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/valarray.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/variant.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/vector.cpp
  ${ANGLE_ROOT}/third_party/libc++/src/src/verbose_abort.cpp
EOF
      if [ "$PLATFORM" = linux ]; then
        echo '  ${ANGLE_ROOT}/third_party/libc++/src/src/filesystem/directory_entry.cpp'
      fi
      cat <<'EOF'
)
target_include_directories(angle_libcxx PRIVATE
  ${ANGLE_ROOT}/third_party/libc++/src/include
  ${ANGLE_ROOT}/third_party/libc++/src/src
  ${ANGLE_ROOT}/third_party/libc++abi/src/include
  ${ANGLE_ROOT}/third_party/llvm-libc/src
  ${ANGLE_ROOT}/buildtools/third_party/libc++)
target_compile_definitions(angle_libcxx PRIVATE
  _LIBCPP_BUILDING_LIBRARY
EOF
      if [ "$PLATFORM" != ios ]; then
        cat <<'EOF'
  LIBCXX_BUILDING_LIBCXXABI
  "_LIBCPP_OVERRIDABLE_FUNC_VIS=__attribute__((__visibility__(\"default\")))"
EOF
      fi
      cat <<'EOF'
)
target_compile_options(angle_libcxx PRIVATE -std=c++26 -fPIC -fstrict-aliasing
  -fexceptions -frtti -Wno-everything -Wno-pragma-clang-attribute -Wno-ignored-attributes)
EOF
      if [ "$PLATFORM" = ios ]; then
        echo "target_compile_options(angle_libcxx PRIVATE -fvisibility-global-new-delete=force-hidden)"
      fi
      if [ "$PLATFORM" != ios ]; then
        cat <<'EOF'

add_library(angle_libcxxabi STATIC
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/abort_message.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_aux_runtime.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_default_handlers.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_exception.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_exception_storage.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_guard.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_handlers.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_personality.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_thread_atexit.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_vector.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_virtual.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/fallback_malloc.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/private_typeinfo.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/stdlib_exception.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/stdlib_stdexcept.cpp
  ${ANGLE_ROOT}/third_party/libc++abi/src/src/stdlib_typeinfo.cpp
EOF
        if [ "$PLATFORM" = android ]; then
          echo '  ${ANGLE_ROOT}/buildtools/third_party/libc++abi/cxa_demangle_stub.cc'
        else
          echo '  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_demangle.cpp'
        fi
        cat <<'EOF'
)
target_include_directories(angle_libcxxabi PRIVATE
  ${ANGLE_ROOT}/third_party/libc++abi/src/include
  ${ANGLE_ROOT}/third_party/libc++/src/include
  ${ANGLE_ROOT}/third_party/libc++/src/src
  ${ANGLE_ROOT}/third_party/llvm-libc/src
  ${ANGLE_ROOT}/buildtools/third_party/libc++)
target_compile_definitions(angle_libcxxabi PRIVATE
  _LIBCPP_BUILDING_LIBRARY
  LIBCXXABI_SILENT_TERMINATE
  _LIBCXXABI_USE_FUTEX
EOF
        if [ "$PLATFORM" = android ]; then
          echo "  HAVE___CXA_THREAD_ATEXIT_IMPL"
        fi
        cat <<'EOF'
)
target_compile_options(angle_libcxxabi PRIVATE -std=c++26 -fPIC -fstrict-aliasing
  -fexceptions -frtti -Wno-everything -Wno-pragma-clang-attribute -Wno-ignored-attributes)
EOF
      fi
      if [ "$PLATFORM" = android ]; then
        cat <<'EOF'

enable_language(ASM)
add_library(angle_libunwind STATIC
  ${ANGLE_ROOT}/third_party/libunwind/src/src/Unwind-EHABI.cpp
  ${ANGLE_ROOT}/third_party/libunwind/src/src/libunwind.cpp
  ${ANGLE_ROOT}/third_party/libunwind/src/src/Unwind-sjlj.c
  ${ANGLE_ROOT}/third_party/libunwind/src/src/UnwindLevel1-gcc-ext.c
  ${ANGLE_ROOT}/third_party/libunwind/src/src/UnwindLevel1.c
  ${ANGLE_ROOT}/third_party/libunwind/src/src/UnwindRegistersRestore.S
  ${ANGLE_ROOT}/third_party/libunwind/src/src/UnwindRegistersSave.S)
target_include_directories(angle_libunwind PRIVATE
  ${ANGLE_ROOT}/third_party/libunwind/src/include
  ${ANGLE_ROOT}/third_party/libc++/src/include
  ${ANGLE_ROOT}/third_party/libc++/src/src
  ${ANGLE_ROOT}/buildtools/third_party/libc++)
target_compile_definitions(angle_libunwind PRIVATE
  _LIBUNWIND_IS_NATIVE_ONLY
  _LIBUNWIND_DISABLE_VISIBILITY_ANNOTATIONS)
target_compile_options(angle_libunwind PRIVATE -fPIC -fstrict-aliasing
  -funwind-tables -Wno-everything)
EOF
      fi
      if [ "$PLATFORM" = ios ]; then
        _libcxx_link_targets=" angle_libcxx c++abi"
      elif [ "$PLATFORM" = android ]; then
        _libcxx_link_targets=" -Wl,--start-group angle_libcxx angle_libcxxabi angle_libunwind -Wl,--end-group"
      else
        _libcxx_link_targets=" -Wl,--start-group angle_libcxx angle_libcxxabi -Wl,--end-group"
      fi
    fi
    cat <<'EOF'

add_library(angle_compression STATIC
  ${ANGLE_ROOT}/third_party/zlib/google/compression_utils_portable.cc)
target_include_directories(angle_compression PRIVATE
  ${ANGLE_ROOT}/third_party/zlib/google
  ${ANGLE_ROOT}/third_party/zlib)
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
EOF
    if [ "$NEED_VULKAN_DEPS" = 1 ]; then
      cat <<'EOF'

add_library(angle_volk STATIC
  ${ANGLE_ROOT}/src/third_party/volk/src/volk.c)
target_include_directories(angle_volk PRIVATE
  ${ANGLE_ROOT}/src/third_party/volk/src
  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include)
EOF
      if [ "$PLATFORM" = ios ]; then
        echo "target_compile_definitions(angle_volk PRIVATE VK_USE_PLATFORM_METAL_EXT=1)"
      elif [ "$PLATFORM" = android ]; then
        echo "target_compile_definitions(angle_volk PRIVATE VK_USE_PLATFORM_ANDROID_KHR=1)"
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
  message(FATAL_ERROR "spirv-headers 缺失，请先运行 bash scripts/gen_cmake.bash 拉取依赖")
endif()
add_subdirectory(${ANGLE_ROOT}/third_party/spirv-tools/src
  ${CMAKE_BINARY_DIR}/spirv-tools EXCLUDE_FROM_ALL)
EOF
    fi
    cat <<'EOF'

add_library(angle STATIC
EOF
    if [ "${#ANGLE_SOURCES[@]}" -gt 0 ]; then emit_sources "  " "${ANGLE_SOURCES[@]}"; fi
    echo ")"
    echo ""
    echo "add_library(angle_egl STATIC"
    if [ "${#EGL_SOURCES[@]}" -gt 0 ]; then emit_sources "  " "${EGL_SOURCES[@]}"; fi
    echo ")"
    echo ""
    echo "add_library(angle_glesv2 STATIC"
    if [ "${#GLESV2_SOURCES[@]}" -gt 0 ]; then emit_sources "  " "${GLESV2_SOURCES[@]}"; fi
    echo ")"
    cat <<'EOF'

foreach(lib angle angle_egl angle_glesv2)
  target_include_directories(${lib} PRIVATE
EOF
    if [ "${#INCLUDE_DIRS[@]}" -gt 0 ]; then emit_include_dirs "    " "${INCLUDE_DIRS[@]}"; fi
    cat <<'EOF'
  )
  target_compile_definitions(${lib} PRIVATE
EOF
    if [ "${#DEFINES[@]}" -gt 0 ]; then emit_list_lines "    " "${DEFINES[@]}"; fi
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
  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include
  ${ANGLE_ROOT}/third_party/zlib/google
  ${ANGLE_ROOT}/third_party/zlib)
EOF
    if [ "$NEED_VULKAN_DEPS" = 1 ]; then
      cat <<'EOF'
target_include_directories(angle PRIVATE
  ${ANGLE_ROOT}/third_party/spirv-headers/src/include
  ${ANGLE_ROOT}/third_party/spirv-tools/src/include
  ${ANGLE_ROOT}/third_party/spirv-tools/src/source)
EOF
    fi
    cat <<'EOF'
target_compile_definitions(angle PRIVATE
  ANGLE_VK_MOCK_ICD_JSON="/var/mobile/Media/VFL/gpu/VkICD_mock_icd.json"
  ANGLE_VK_LAYERS_DIR="/var/mobile/Media/VFL/gpu")
target_link_libraries(angle PRIVATE angle_compression)
EOF
    if [ "$NEED_VULKAN_DEPS" = 1 ]; then
      echo "target_link_libraries(angle PUBLIC SPIRV-Tools SPIRV-Tools-static)"
    fi
    cat <<'EOF'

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
    if [ "${#INCLUDE_DIRS[@]}" -gt 0 ]; then emit_include_dirs "    " "${INCLUDE_DIRS[@]}"; fi
    cat <<'EOF'
  )
  target_compile_definitions(${lib} PRIVATE
EOF
    if [ "${#DEFINES[@]}" -gt 0 ]; then emit_list_lines "    " "${DEFINES[@]}"; fi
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
    if [ "${#LDFLAGS[@]}" -gt 0 ]; then
      for o in "${LDFLAGS[@]}"; do printf ' %s' "$(cmake_quote "$o")"; done
    fi
    echo ")"
    echo "endforeach()"
    local l
    if [ "${#LIBS[@]}" -gt 0 ]; then
      for l in "${LIBS[@]}"; do
        if [ "$PLATFORM" = ios ]; then
          echo "target_link_libraries(angle_egl_shared PRIVATE \"-framework $l\")"
          echo "target_link_libraries(angle_glesv2_shared PRIVATE \"-framework $l\")"
        else
          echo "target_link_libraries(angle_egl_shared PRIVATE $l)"
          echo "target_link_libraries(angle_glesv2_shared PRIVATE $l)"
        fi
      done
    fi
    local _vulkan_libs=""
    if [ "$NEED_VULKAN_DEPS" = 1 ]; then
      _vulkan_libs=" angle_volk angle_vma"
    fi
    cat <<EOF
foreach(lib angle_egl_shared angle_glesv2_shared)
  target_link_libraries(\${lib} PRIVATE angle_zlib${_vulkan_libs}${_libcxx_link_targets})
endforeach()
set_target_properties(angle_egl_shared PROPERTIES OUTPUT_NAME "EGL${ANGLE_LIBS_SUFFIX}")
set_target_properties(angle_glesv2_shared PROPERTIES OUTPUT_NAME "GLESv2${ANGLE_LIBS_SUFFIX}")
EOF
  } > "$OUT"

  echo "[gen_cmake] 已生成: $OUT"
  echo "  platform=$PLATFORM arch=$ARCH mode=$MODE"
  echo "  sources: ${#ANGLE_SOURCES[@]}  includes: ${#INCLUDE_DIRS[@]}  defines: ${#DEFINES[@]}"
  echo "  compile opts: ${#COMPILE_OPTS[@]}  link opts: ${#LDFLAGS[@]}"
}

gen_cmake "$@"
