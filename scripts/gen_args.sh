#!/usr/bin/env bash
#
# gen_args.sh <platform> <arch> <mode> <out-dir>
#
#   platform : android | ios | linux
#   arch     : arm64 | arm64e | arm32 | x86 | x86_64
#   mode     : release | debug | fastdebug
#   out-dir  : GN 输出目录名，例如 Android-arm64-fastdebug
#
# 流程：
#   1. 从 out/args.gn.in 按 section 优先级合并 -> 扁平 key=value
#        优先级（高→低）：
#          platform-<X>-<ARCH>  >  platform-<X>-<MODE>  >  platform-<X>
#          >  mode-<X>  >  arch-<X>  >  base
#        即同名 key 出现在多个 section 时，优先级最高的生效
#   2. release 且非 iOS 时，把 #@POLLY@ 占位符替换为 polly 插件参数
#      其余情况删除该占位行
#   3. 写出 out/<out-dir>/args.gn（纯 key=value，GN 可直接解析）
#
#   polly 插件来源：
#     - libcxx unstable（use_custom_libcxx 且 libcxx_(abi_)unstable）开启时，
#       使用 Chromium 自带 LLVM 的 LLVMPolly.so；
#     - 关闭时使用 Android NDK 工具链自带的 LLVMPolly.so。
#
# 设计约束：
#   - mode 与平台/架构解耦：release / debug / fastdebug 三种模式在全平台
#     全架构通用。某平台/架构是否需要屏蔽某个 mode 特有的编译开关，
#     由 args.gn.in 的 platform-* / arch-* section 覆盖来完成，脚本不再
#     硬编码平台白名单。这样后续新增平台/架构或 mode 都不会牵连本脚本。
#
set -euo pipefail

PLATFORM="${1:?usage: gen_args.sh <platform> <arch> <mode> <out-dir>}"
ARCH="${2:?}"
MODE="${3:?}"
OUT_DIR="${4:?}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
TEMPLATE="$REPO_ROOT/out/args.gn.in"
OUT_FILE="$REPO_ROOT/out/$OUT_DIR/args.gn"

if [ ! -f "$TEMPLATE" ]; then
  echo "[gen_args] 找不到模板: $TEMPLATE" >&2
  exit 1
fi

# ---------- 参数校验 ----------
case "$MODE" in
  release|debug|fastdebug) ;;
  *) echo "[gen_args] 未知模式: $MODE" >&2; exit 1 ;;
esac

case "$PLATFORM" in
  android|ios|linux) ;;
  *) echo "[gen_args] 未知平台: $PLATFORM" >&2; exit 1 ;;
esac

case "$ARCH" in
  x86_64|x64) ARCH_KEY=x64 ;;
  arm64)      ARCH_KEY=arm64 ;;
  arm64e)     ARCH_KEY=arm64e ;;
  arm32)      ARCH_KEY=arm32 ;;
  x86)        ARCH_KEY=x86 ;;
  *) echo "[gen_args] 未知架构: $ARCH" >&2; exit 1 ;;
esac

mkdir -p "$(dirname "$OUT_FILE")"

# ============================================================
#  步骤 1：按 section 优先级合并 -> 扁平 key=value
#
#  priority 列表（逗号分隔，越靠前优先级越高）：
#    platform-<X>-<ARCH>, platform-<X>-<MODE>, platform-<X>, mode-<X>, arch-<X>, base
#
#  platform-<X>-<ARCH> 用于 platform 内部按架构细分的差异
#  （典型例子：iOS 真机 vs iOS 模拟器的 target_environment）。
#  platform-<X>-<MODE> 用于 platform 在某个构建模式下需要偏离通用 mode-<X>
#  的差异（典型例子：iOS fastdebug 打开 Vulkan 验证层，而 platform-ios 默认关闭）。
#  这两个 section 都可以不存在，匹配不到只是不生效，不影响其它 section。
# ============================================================
MODE_KEY="$MODE"
PRIORITY="platform-$PLATFORM-$ARCH_KEY,platform-$PLATFORM-$MODE,platform-$PLATFORM,mode-$MODE_KEY,arch-$ARCH_KEY,base"

awk -v priority="$PRIORITY" '
BEGIN {
  n = split(priority, arr, ",")
  for (i = 1; i <= n; i++) want[arr[i]] = i   # priority 值：数字小=优先级高
  cur_pri = 0
  cur_key = ""
  cur_val = ""
  depth = 0
  count = 0
}

function count_depth(s,   tmp, o, c, o2, c2) {
  tmp = s; o = gsub(/\[/, "", tmp)
  tmp = s; c = gsub(/\]/, "", tmp)
  tmp = s; o2 = gsub(/\{/, "", tmp)
  tmp = s; c2 = gsub(/\}/, "", tmp)
  return (o - c) + (o2 - c2)
}

function emit(k, v, p) {
  if (!(k in key_pri)) {
    order[++count] = k
    key_val[k] = v
    key_pri[k] = p
  } else if (p < key_pri[k]) {
    key_val[k] = v
    key_pri[k] = p
  }
}

function flush_pending() {
  if (cur_key != "") {
    emit(cur_key, cur_val, cur_pri)
    cur_key = ""; cur_val = ""; depth = 0
  }
}

# section 头
/^# ==SECTION:/ {
  flush_pending()
  s = $0
  sub(/^# ==SECTION:/, "", s)
  sub(/==$/, "", s)
  gsub(/^[ \t]+|[ \t]+$/, "", s)
  cur_pri = (s in want) ? want[s] : 0
  next
}

# 不在目标 section 内，跳过
{
  if (cur_pri == 0) next
}

# 累积 key / value（支持数组跨行）
{
  if (cur_key == "") {
    if (match($0, /^[ \t]*[A-Za-z_][A-Za-z0-9_]*[ \t]*=/)) {
      eq = index($0, "=")
      key = substr($0, 1, eq - 1)
      gsub(/[ \t]/, "", key)
      cur_key = key
      cur_val = $0
      depth = count_depth($0)
      if (depth <= 0) {
        emit(cur_key, cur_val, cur_pri)
        cur_key = ""; cur_val = ""; depth = 0
      }
    }
  } else {
    cur_val = cur_val "\n" $0
    depth += count_depth($0)
    if (depth <= 0) {
      emit(cur_key, cur_val, cur_pri)
      cur_key = ""; cur_val = ""; depth = 0
    }
  }
}

END {
  flush_pending()
  print "# 由 scripts/gen_args.sh 自动生成"
  print "# platform=" priority
  print ""
  for (i = 1; i <= count; i++) {
    print key_val[order[i]]
    print ""
  }
}
' "$TEMPLATE" > "$OUT_FILE.tmp"

# ============================================================
#  步骤 2：polly 占位符替换
#   条件：mode == release 且 platform != ios
#   插件路径优先级：
#     1) 环境变量 POLLY_PLUGIN_PATH
#     2) libcxx unstable 开启：chromium third_party/llvm-build 内置
#        LLVMPolly.so / libLLVMPolly.so
#     3) libcxx unstable 关闭：Android NDK 工具链内置
#        LLVMPolly.so / libLLVMPolly.so
#   找不到则视为无 polly（占位行删除）
# ============================================================
POLLY_LINES=""

merged_prop() {
  local key="$1"
  awk -v key="$key" '
    $0 ~ ("^" key "[ \t]*=") {
      line = $0
      sub(/^[^=]*=[ \t]*/, "", line)
      sub(/[ \t]*$/, "", line)
      val = line
    }
    END { if (val != "") print val }
  ' "$OUT_FILE.tmp"
}

# 判断是否启用 Chromium 自带 libc++（libcxx unstable）。
# 兼容 libcxx_abi_unstable（历史名称）与 libcxx_unstable 两种 key；
# 二者任一显式为 false，或 use_custom_libcxx=false 时视为关闭。
LIBCXX_UNSTABLE=0
_use_custom_libcxx="$(merged_prop use_custom_libcxx)"
[ -n "$_use_custom_libcxx" ] || _use_custom_libcxx=true
_libcxx_unstable="$(merged_prop libcxx_unstable)"
[ -n "$_libcxx_unstable" ] || _libcxx_unstable="$(merged_prop libcxx_abi_unstable)"
[ -n "$_libcxx_unstable" ] || _libcxx_unstable="$_use_custom_libcxx"
# 允许外部（如 CI 开关 / gen_cmake.py --libcxx-unstable）覆盖。
case "${ANGLE_LIBCXX_UNSTABLE:-}" in
  true|1|on)  _libcxx_unstable=true ;;
  false|0|off) _libcxx_unstable=false ;;
esac
if [ "$_use_custom_libcxx" = "true" ] && [ "$_libcxx_unstable" = "true" ]; then
  LIBCXX_UNSTABLE=1
fi

find_ndk_polly() {
  local -a roots=()
  local r base d v
  for r in \
    "${ANGLE_NDK_ROOT:-}" \
    "${ANDROID_NDK_ROOT:-}" \
    "${ANDROID_NDK_HOME:-}" \
    "${ANDROID_NDK:-}" \
    "${ANDROID_NDK_LATEST_HOME:-}" \
    "${NDK_ROOT:-}" \
    "/opt/android-ndk"; do
    [ -n "$r" ] && roots+=("$r")
  done
  for base in \
    "${ANDROID_HOME:-}" \
    "${ANDROID_SDK_ROOT:-}" \
    "/opt/android-sdk" \
    "${HOME:-}/Android/Sdk"; do
    [ -n "$base" ] || continue
    if [ -d "$base/ndk" ]; then
      while IFS= read -r d; do
        [ -n "$d" ] && roots+=("$d")
      done < <(find "$base/ndk" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | sort -r)
    fi
    [ -d "$base/ndk-bundle" ] && roots+=("$base/ndk-bundle")
  done
  for r in "${roots[@]}"; do
    [ -d "$r" ] || continue
    for d in "$r"/toolchains/llvm/prebuilt/*/lib "$r"/toolchains/llvm/prebuilt/*/lib64; do
      [ -d "$d" ] || continue
      for v in "$d/LLVMPolly.so" "$d/libLLVMPolly.so"; do
        if [ -f "$v" ]; then printf '%s\n' "$v"; return 0; fi
      done
    done
  done
  return 1
}

# 查找当前编译工具链自带的 LLVMPolly.so（Android 用 NDK；Linux 用系统 clang）。
# pass 插件与 clang 的 LLVM 版本强绑定，必须与真正编译 ANGLE 的 clang 匹配。
find_ndk_clangxx() {
  local -a roots=()
  local r base d v
  for r in \
    "${ANGLE_NDK_ROOT:-}" \
    "${ANDROID_NDK_ROOT:-}" \
    "${ANDROID_NDK_HOME:-}" \
    "${ANDROID_NDK:-}" \
    "${ANDROID_NDK_LATEST_HOME:-}" \
    "${NDK_ROOT:-}" \
    "/opt/android-ndk"; do
    [ -n "$r" ] && roots+=("$r")
  done
  for base in \
    "${ANDROID_HOME:-}" \
    "${ANDROID_SDK_ROOT:-}" \
    "/opt/android-sdk" \
    "${HOME:-}/Android/Sdk"; do
    [ -n "$base" ] || continue
    if [ -d "$base/ndk" ]; then
      while IFS= read -r d; do
        [ -n "$d" ] && roots+=("$d")
      done < <(find "$base/ndk" -mindepth 1 -maxdepth 1 -type d 2>/dev/null | sort -r)
    fi
    [ -d "$base/ndk-bundle" ] && roots+=("$base/ndk-bundle")
  done
  for r in "${roots[@]}"; do
    [ -d "$r" ] || continue
    for v in "$r"/toolchains/llvm/prebuilt/*/bin/clang++; do
      if [ -x "$v" ]; then printf '%s\n' "$v"; return 0; fi
    done
  done
  return 1
}

find_clang_polly() {
  local -a roots=()
  local c r d v
  for c in clang clang++; do
    command -v "$c" >/dev/null 2>&1 || continue
    r="$(readlink -f "$(command -v "$c")" 2>/dev/null || true)"
    [ -n "$r" ] && roots+=("$(dirname "$r")/../lib" "$(dirname "$r")/../lib64")
    r="$("$c" -print-resource-dir 2>/dev/null || true)"
    [ -n "$r" ] && roots+=("$(dirname "$r")/lib" "$(dirname "$r")/lib64")
  done
  for d in /usr/lib/llvm-*/lib /usr/lib /usr/local/lib /usr/lib/x86_64-linux-gnu /usr/lib/aarch64-linux-gnu; do
    [ -d "$d" ] && roots+=("$d")
  done
  for d in "${roots[@]}"; do
    for v in "$d/LLVMPolly.so" "$d/libLLVMPolly.so"; do
      if [ -f "$v" ]; then printf '%s\n' "$v"; return 0; fi
    done
  done
  return 1
}

if [ "$MODE_KEY" = "release" ] && [ "$PLATFORM" != "ios" ]; then
  POLLY_PLUGIN="${POLLY_PLUGIN_PATH:-}"
  if [ -n "$POLLY_PLUGIN" ] && [ ! -f "$POLLY_PLUGIN" ]; then
    echo "[gen_args] [warn] POLLY_PLUGIN_PATH 不存在: $POLLY_PLUGIN" >&2
    POLLY_PLUGIN=""
  fi
  if [ -z "$POLLY_PLUGIN" ] && [ "$LIBCXX_UNSTABLE" = 1 ]; then
    # 若存在 Chromium 预编译 LLVM 工具链（GN 构建场景），优先用它的插件。
    for f in \
      "$REPO_ROOT/third_party/llvm-build/Release+Asserts/lib/LLVMPolly.so" \
      "$REPO_ROOT/third_party/llvm-build/Release+Asserts/lib/libLLVMPolly.so"; do
      if [ -f "$f" ]; then POLLY_PLUGIN="$f"; break; fi
    done
  fi
  if [ -z "$POLLY_PLUGIN" ]; then
    if [ "$PLATFORM" = android ]; then
      POLLY_PLUGIN="$(find_ndk_polly || true)"
    fi
    [ -n "$POLLY_PLUGIN" ] || POLLY_PLUGIN="$(find_clang_polly || true)"
  fi

  # 有些 clang（如 Android NDK 自带 clang）已内置 Polly pass；
  # 再加载 LLVMPolly.so 会因 LLVM cl::Option 重复注册导致编译器崩溃
  # （"Option 'polly-...' registered more than once"）。
  # 探测必须使用实际执行编译的编译器：GN 使用的是 Chromium 自带 LLVM
  # 工具链（third_party/llvm-build，存在时）；不能按插件路径反推 clang，
  # 否则可能拿 NDK clang 探测成功、却把 -mllvm -polly 传给没有 Polly 的
  # Chromium clang，导致 "Unknown command line argument '-polly'"。
  POLLY_BUILTIN=0
  _polly_cxx=""
  _polly_candidates=(
    "$REPO_ROOT/third_party/llvm-build/Release+Asserts/bin/clang++"
  )
  if [ "$PLATFORM" = "android" ]; then
    _ndk_polly_cxx="$(find_ndk_clangxx || true)"
    if [ -n "$_ndk_polly_cxx" ]; then
      _polly_candidates+=("$_ndk_polly_cxx")
    fi
  fi
  _sys_polly_cxx="$(command -v clang++ 2>/dev/null || true)"
  if [ -n "$_sys_polly_cxx" ]; then
    _polly_candidates+=("$_sys_polly_cxx")
  fi
  for _c in "${_polly_candidates[@]}"; do
    if [ -n "$_c" ] && [ -x "$_c" ]; then _polly_cxx="$_c"; break; fi
  done
  if [ -n "$_polly_cxx" ] && "$_polly_cxx" -x c++ -c -mllvm=-polly -o /dev/null /dev/null >/dev/null 2>&1; then
    POLLY_BUILTIN=1
  fi

  if [ "$POLLY_BUILTIN" = 1 ]; then
    echo "[gen_args] polly: 编译器已内置 Polly，跳过 LLVMPolly.so 插件"
    # 注意：awk 替换时保留每行缩进
    POLLY_LINES=$(cat <<EOF
  "-mllvm",
  "-polly",
  "-mllvm",
  "-polly-vectorizer=stripmine",
  "-mllvm",
  "-polly-invariant-load-hoisting",
  "-mllvm",
  "-polly-run-inliner",
  "-mllvm",
  "-polly-run-dce",
  "-mllvm",
  "-polly-detect-keep-going",
  "-mllvm",
  "-polly-ast-use-context",
  "-mllvm",
  "-polly-parallel",
EOF
)
  elif [ -n "$_polly_cxx" ] && [ -n "$POLLY_PLUGIN" ] && [ -f "$POLLY_PLUGIN" ] && \
       printf 'int polly_probe;\n' | "$_polly_cxx" -x c++ -c \
         "-fpass-plugin=$POLLY_PLUGIN" -mllvm -polly \
         -mllvm -polly-vectorizer=stripmine -o /dev/null - >/dev/null 2>&1; then
    case "$POLLY_PLUGIN" in
      "$REPO_ROOT"/third_party/llvm-build/*)
        echo "[gen_args] polly: 使用 Chromium LLVM 插件 $POLLY_PLUGIN" ;;
      *)
        echo "[gen_args] polly: 使用工具链插件 $POLLY_PLUGIN" ;;
    esac
    # 注意：awk 替换时保留每行缩进
    POLLY_LINES=$(cat <<EOF
  "-fpass-plugin=$POLLY_PLUGIN",
  "-mllvm",
  "-polly",
  "-mllvm",
  "-polly-vectorizer=stripmine",
  "-mllvm",
  "-polly-invariant-load-hoisting",
  "-mllvm",
  "-polly-run-inliner",
  "-mllvm",
  "-polly-run-dce",
  "-mllvm",
  "-polly-detect-keep-going",
  "-mllvm",
  "-polly-ast-use-context",
  "-mllvm",
  "-polly-parallel",
EOF
)
  else
    echo "[gen_args] polly: 当前编译器不支持 Polly 或插件不匹配，跳过（可通过 POLLY_PLUGIN_PATH 指定）" >&2
  fi
fi

awk -v repl="$POLLY_LINES" '
  /^[ \t]*#@POLLY@[ \t]*$/ {
    if (repl != "") print repl
    next
  }
  { print }
' "$OUT_FILE.tmp" > "$OUT_FILE"

rm -f "$OUT_FILE.tmp"

echo "[gen_args] 已生成: $OUT_FILE (platform=$PLATFORM arch=$ARCH mode=$MODE)"
