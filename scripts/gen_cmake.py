#!/usr/bin/env python3
"""ANGLE CMake 构建生成器（Python 实现，替代 scripts/gen_cmake.bash）。

流程：
  gen_cmake
    ├─ parse_args           解析命令行
    ├─ read_dir_structure   读取仓库目录结构（GN 文件清单、include 目录）
    ├─ ensure_android_ndk   仅 GitHub Actions Linux 上检查/拉取 NDK
    ├─ read_properties      调用 gen_args.sh 生成并读取 args.gn 属性
    ├─ init_backends        根据 args.gn 属性决定后端/功能开关
    ├─ fetch_deps           拉取依赖（GitHub 镜像 + NDK 版本检查）
    ├─ finalize_libcxx      确认 bundled libc++ 是否就绪
    ├─ read_gni_lists       解析 .gni 源文件清单
    ├─ collect_sources      组合 GN 源文件清单、平台文件和 CMake 目标
    ├─ add_flags            读取编译/链接参数
    └─ 生成 CMakeLists.txt

用法：
  python3 scripts/gen_cmake.py --platform android|linux|ios --arch ARCH \
      --mode release|debug|fastdebug --out CMakeLists.txt [--perf-track]
"""

import os
import re
import shutil
import subprocess
import sys
import urllib.request
import zipfile

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ---------- 全局状态（由各阶段函数填充） ----------
PLATFORM = "android"
ARCH = "arm64"
MODE = "release"
OUT = os.path.join(REPO_ROOT, "build", "CMakeLists.txt")
ENABLE_CL = 0
FRAME_CAPTURE_CLI = 0
FRAME_CAPTURE = 0
PERF_TRACK = 0
LIBCXX_UNSTABLE_CLI = None

PROPS = {}
GN_FILES = []
INCLUDE_DIRS = []

EN_VULKAN = 0
EN_METAL = 0
EN_MSL = 0
EN_GL = 0
EN_GLSL = 0
EN_ESSL = 0
EN_CL = 0
EN_EXPLICIT_CONTEXT = 0
EN_UNWIND_BACKTRACE = 0
EN_USE_X11 = 0
EN_USE_WAYLAND = 0
EN_USE_GBM = 0
EN_IR = 0
EN_LIBCXX_UNSTABLE = 0
NEED_VULKAN_DEPS = 0
ANGLE_LIBS_SUFFIX = ""

GN_LISTS = {}
ANGLE_SOURCES = []
EGL_SOURCES = []
GLESV2_SOURCES = []

CFLAGS = []
CXXFLAGS = []
LDFLAGS = []
COMPILE_OPTS = []
DEFINES = []
LIBS = []


def log(msg, err=False):
    print(msg, file=sys.stderr if err else sys.stdout, flush=True)


def run(cmd, cwd=None, capture=False, check=False):
    """执行外部命令，返回 CompletedProcess。"""
    if capture:
        return subprocess.run(cmd, cwd=cwd, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True, check=check)
    return subprocess.run(cmd, cwd=cwd, stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL, check=check)


# ============================================================
# 1. 参数与属性
# ============================================================

def parse_args(argv):
    global PLATFORM, ARCH, MODE, OUT, ENABLE_CL, FRAME_CAPTURE_CLI, FRAME_CAPTURE
    global LIBCXX_UNSTABLE_CLI, PERF_TRACK
    PLATFORM = "android"
    ARCH = "arm64"
    MODE = "release"
    OUT = os.path.join(REPO_ROOT, "build", "CMakeLists.txt")
    ENABLE_CL = 0
    FRAME_CAPTURE_CLI = 0
    FRAME_CAPTURE = 0
    _env_perf = os.environ.get("ANGLE_PERF_TRACK", "").strip().lower()
    PERF_TRACK = 1 if _env_perf in ("true", "1", "on", "yes") else 0
    LIBCXX_UNSTABLE_CLI = None
    env_libcxx = os.environ.get("ANGLE_LIBCXX_UNSTABLE", "").strip().lower()
    if env_libcxx in ("true", "false", "1", "0", "on", "off"):
        LIBCXX_UNSTABLE_CLI = "true" if env_libcxx in ("true", "1", "on") else "false"

    i = 0
    while i < len(argv):
        a = argv[i]
        if a == "--platform":
            PLATFORM = argv[i + 1]; i += 2
        elif a == "--arch":
            ARCH = argv[i + 1]; i += 2
        elif a == "--mode":
            MODE = argv[i + 1]; i += 2
        elif a == "--out":
            OUT = argv[i + 1]; i += 2
        elif a == "--enable-cl":
            ENABLE_CL = 1; i += 1
        elif a == "--frame-capture":
            FRAME_CAPTURE_CLI = 1; i += 1
        elif a == "--perf-track":
            PERF_TRACK = 1; i += 1
        elif a == "--no-perf-track":
            PERF_TRACK = 0; i += 1
        elif a == "--libcxx-unstable":
            v = argv[i + 1].strip().lower() if i + 1 < len(argv) else ""
            if v not in ("true", "false", "1", "0", "on", "off"):
                log("--libcxx-unstable 需要 true/false，收到: %s" % v, err=True)
                sys.exit(1)
            LIBCXX_UNSTABLE_CLI = "true" if v in ("true", "1", "on") else "false"
            i += 2
        elif a == "--no-libcxx-unstable":
            LIBCXX_UNSTABLE_CLI = "false"; i += 1
        elif a in ("-h", "--help"):
            log("usage: %s --platform android|linux|ios --arch ARCH "
                "--mode release|debug|fastdebug --out CMakeLists.txt "
                "[--libcxx-unstable true|false] [--enable-cl] [--frame-capture] "
                "[--perf-track]" % sys.argv[0])
            sys.exit(0)
        else:
            log("未知参数: %s" % a, err=True)
            sys.exit(1)

    if MODE not in ("release", "debug", "fastdebug"):
        log("未知模式: %s" % MODE, err=True)
        sys.exit(1)
    if PLATFORM not in ("android", "linux", "ios"):
        log("未知平台: %s" % PLATFORM, err=True)
        sys.exit(1)
    if ARCH not in ("arm64", "arm64e", "arm32", "x86", "x86_64"):
        log("未知架构: %s" % ARCH, err=True)
        sys.exit(1)


def prop(k, d=""):
    return PROPS.get(k, d)


def pbool(k, d=False):
    return prop(k, "true" if d else "false") == "true"


def plist(k):
    v = prop(k, "")
    if not v:
        return []
    return [x for x in v.split("\x1c") if x != ""]


def boolv(b):
    return 1 if b else 0


def bool_file(b):
    return "true" if b else "false"


def _read_first(path, regex, group=1):
    try:
        with open(path, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = re.search(regex, line)
                if m:
                    return m.group(group)
    except OSError:
        pass
    return ""


def read_libcxx_revision():
    # 以仓库索引中 third_party/libc++/src 的 gitlink 为准（与 DEPS / GN 的
    # CR_LIBCXX_REVISION 一致）；buildtools 是默认分支镜像，版本可能超前。
    rev = pinned_sha("third_party/libc++/src") or ""
    if not rev:
        p = os.path.join(REPO_ROOT, "buildtools", "deps_revisions.gni")
        if os.path.isfile(p):
            rev = _read_first(p, r'libcxx_revision\s*=\s*"([^"]*)"') or ""
    return rev


def read_clang_revision():
    rev = ""
    rev_file = os.path.join(REPO_ROOT, "third_party/llvm-build/Release+Asserts/cr_build_revision")
    if os.path.isfile(rev_file):
        try:
            with open(rev_file, encoding="utf-8", errors="replace") as fh:
                rev = "".join(fh.read().split())
        except OSError:
            rev = ""
    if not rev:
        deps = os.path.join(REPO_ROOT, "DEPS")
        if os.path.isfile(deps):
            rev = _read_first(deps, r"object_name': 'Linux_x64/clang-(llvmorg-[^']*)\.tar\.xz'") or ""
    return rev


def detect_xcode_build():
    v = ""
    if "xcode_build" in PROPS:
        v = prop("xcode_build")
    if not v:
        v = os.environ.get("CR_XCODE_BUILD", os.environ.get("XCODE_BUILD", ""))
    if not v and shutil.which("xcodebuild"):
        r = run(["xcodebuild", "-version"], capture=True)
        for line in (r.stdout or "").splitlines():
            if "Build version" in line:
                parts = line.split()
                if len(parts) >= 3:
                    v = parts[2]
                break
    return v


def read_android_ndk_version_roll():
    deps = os.path.join(REPO_ROOT, "DEPS")
    if os.path.isfile(deps):
        v = _read_first(deps, r"'android_ndk_version':\s*Str\('([^']*)'\)")
        if v:
            return v + "_1"
    return ""


def _list_items(buf):
    items = []
    for m in re.finditer(r'"([^"\\]|\\.)*"', buf):
        s = m.group(0)[1:-1]
        s = s.replace('\\"', '"').replace("\\\\", "\\")
        items.append(s)
    return "\x1c".join(items)


def parse_args_gn(text):
    """与 bash 版内嵌 awk 相同语义地解析 args.gn。"""
    props = {}
    curk = None
    buf = []
    inlist = False

    def trim(s):
        s = re.sub(r"#.*", "", s)
        return s.strip(" \t")

    for raw in text.splitlines():
        line = raw
        if inlist:
            buf.append(line)
            if "]" in line:
                inlist = False
                props[curk] = _list_items("\n".join(buf))
                curk = None
                buf = []
            continue
        t = trim(line)
        if not t:
            continue
        pos = t.find("=")
        if pos < 0:
            continue
        k = t[:pos].strip(" \t")
        v = t[pos + 1:].strip(" \t")
        if v.startswith("[") and "]" not in v:
            curk = k
            inlist = True
            buf = [line]
            continue
        if v.startswith("["):
            props[k] = _list_items(v)
            continue
        if v in ("true", "false"):
            props[k] = v
            continue
        if len(v) >= 2 and v.startswith('"') and v.endswith('"'):
            v = v[1:-1]
        props[k] = v
    return props


def read_properties():
    """args.gn 从模板生成，读取为 PROPS 表。"""
    prop_dir = os.path.join(REPO_ROOT, "out",
                            "_cmake_props_%s_%s_%s_%d" % (PLATFORM, ARCH, MODE, os.getpid()))
    prop_name = os.path.relpath(prop_dir, os.path.join(REPO_ROOT, "out"))
    genv = dict(os.environ)
    if LIBCXX_UNSTABLE_CLI is not None:
        genv["ANGLE_LIBCXX_UNSTABLE"] = LIBCXX_UNSTABLE_CLI
    try:
        subprocess.run(["bash", "scripts/gen_args.sh", PLATFORM, ARCH, MODE, prop_name],
                       cwd=REPO_ROOT, stdout=subprocess.DEVNULL, check=True, env=genv)
    except (OSError, subprocess.CalledProcessError):
        log("[gen_cmake] [error] 生成 args.gn 失败（scripts/gen_args.sh）", err=True)
        sys.exit(1)

    args_gn = os.path.join(prop_dir, "args.gn")
    try:
        with open(args_gn, encoding="utf-8", errors="replace") as fh:
            PROPS.update(parse_args_gn(fh.read()))
    except OSError:
        log("[gen_cmake] [error] 读取 %s 失败" % args_gn, err=True)
        sys.exit(1)
    shutil.rmtree(prop_dir, ignore_errors=True)

    # 从 GN 文件补充默认属性（args.gn 未提供时生效）
    ndk = ""
    for gf in GN_FILES:
        try:
            with open(os.path.join(REPO_ROOT, gf), encoding="utf-8", errors="replace") as fh:
                for line in fh:
                    m = re.search(r"android_ndk_api_level\s*=\s*(\d+)", line)
                    if m:
                        ndk = m.group(1)
                        break
        except OSError:
            continue
        if ndk:
            break
    if not PROPS.get("android_ndk_api_level"):
        PROPS["android_ndk_api_level"] = ndk or "26"
    if not PROPS.get("target_os"):
        PROPS["target_os"] = PLATFORM
    if LIBCXX_UNSTABLE_CLI is not None:
        PROPS["libcxx_unstable"] = LIBCXX_UNSTABLE_CLI
        PROPS["libcxx_abi_unstable"] = LIBCXX_UNSTABLE_CLI


# ============================================================
# 2. 目录结构
# ============================================================

def read_dir_structure():
    global GN_FILES, INCLUDE_DIRS
    gn_files = []
    prune = {"third_party", "out", "build", ".git"}

    def walk(rel, depth):
        full = os.path.join(REPO_ROOT, rel) if rel else REPO_ROOT
        try:
            entries = list(os.scandir(full))
        except OSError:
            return
        for e in entries:
            name = e.name
            r = (rel + "/" + name) if rel else name
            if e.is_dir(follow_symlinks=False):
                if depth == 1 and name in prune:
                    continue
                if depth < 4:
                    walk(r, depth + 1)
            elif e.is_file(follow_symlinks=False) and (name.endswith(".gn") or name.endswith(".gni")):
                gn_files.append(r)

    walk("", 1)
    GN_FILES = sorted(gn_files)

    INCLUDE_DIRS = []
    xxhash_include = ("src/common/third_party/xxhash/src"
                      if os.path.isdir(os.path.join(REPO_ROOT, "src/common/third_party/xxhash/src"))
                      else "src/common/third_party/xxhash")
    for d in ("include", "src", "src/common", "src/libANGLE", "src/libANGLE/renderer",
              "src/libANGLE/renderer/vulkan", "src/libANGLE/renderer/gl", "src/libANGLE/renderer/storage",
              "src/compiler", "src/compiler/translator", "src/compiler/translator/ir",
              "src/compiler/translator/essl", "src/compiler/translator/glsl", "src/compiler/translator/spirv",
              "src/libEGL", "src/libGLESv2", "src/gpu_info_util", "src/image_util",
              "src/common/base", "src/common/bit", "src/common/math", "src/common/system",
              xxhash_include, "src/third_party/ffx_spd", "src/third_party/libxnvctrl",
              "src/third_party/volk/src", "src/third_party/volk",
              "src/third_party/etc_decoder"):
        if os.path.isdir(os.path.join(REPO_ROOT, d)):
            INCLUDE_DIRS.append(d)


# ============================================================
# 3. 后端/功能开关
# ============================================================

def init_backends():
    global EN_VULKAN, EN_GLSL, EN_ESSL, EN_GL, EN_METAL, EN_MSL, EN_CL
    global NEED_VULKAN_DEPS, ANGLE_LIBS_SUFFIX, FRAME_CAPTURE
    global EN_EXPLICIT_CONTEXT, EN_UNWIND_BACKTRACE, EN_IR
    global EN_USE_X11, EN_USE_WAYLAND, EN_USE_GBM, EN_LIBCXX_UNSTABLE

    EN_VULKAN = 1 if pbool("angle_enable_vulkan", True) else 0
    EN_GLSL = 1 if pbool("angle_enable_glsl", True) else 0
    EN_ESSL = 1 if pbool("angle_enable_essl", True) else 0

    # GL 默认开启，但 iOS 未显式配置时关闭（gni/angle.gni 平台默认）
    EN_GL = 0
    if PLATFORM == "ios" and "angle_enable_gl" not in PROPS:
        EN_GL = 0
    elif pbool("angle_enable_gl", True):
        EN_GL = 1

    # Metal / MSL 仅在 iOS 构建
    EN_METAL = 0
    EN_MSL = 0
    if PLATFORM == "ios":
        if pbool("angle_enable_metal", False):
            EN_METAL = 1
        if pbool("angle_enable_msl", False):
            EN_MSL = 1

    EN_CL = 0
    if ENABLE_CL == 1:
        EN_CL = 1
    elif pbool("angle_enable_cl", False):
        log("[gen_cmake] [warn] angle_enable_cl=true 但 CMake 构建未拉取 OpenCL 依赖，已忽略（可加 --enable-cl）",
            err=True)
    if pbool("angle_enable_wgpu", False):
        log("[gen_cmake] [warn] WebGPU 后端未接入 CMake 构建，已忽略", err=True)
    if pbool("angle_enable_d3d11", False):
        log("[gen_cmake] [warn] 不支持 D3D11 后端，已忽略", err=True)

    NEED_VULKAN_DEPS = 1 if (EN_VULKAN == 1 or EN_CL == 1) else 0
    if NEED_VULKAN_DEPS == 1:
        INCLUDE_DIRS.append("third_party/vulkan_memory_allocator/include")

    ANGLE_LIBS_SUFFIX = prop("angle_libs_suffix", "__unset__")
    if ANGLE_LIBS_SUFFIX == "__unset__":
        ANGLE_LIBS_SUFFIX = "_angle" if PLATFORM == "android" else ""

    FRAME_CAPTURE = 0
    if FRAME_CAPTURE_CLI == 1 or pbool("angle_has_frame_capture", False):
        FRAME_CAPTURE = 1
    if FRAME_CAPTURE == 1:
        INCLUDE_DIRS.append("third_party/rapidjson/src/include")

    EN_EXPLICIT_CONTEXT = 1 if pbool("angle_enable_explicit_context", False) else 0
    EN_UNWIND_BACKTRACE = 1 if pbool("angle_enable_unwind_backtrace_support", False) else 0
    EN_IR = 1 if pbool("angle_ir", False) else 0

    EN_USE_X11 = 1 if pbool("angle_use_x11", False) else 0
    EN_USE_WAYLAND = 1 if pbool("angle_use_wayland", False) else 0
    EN_USE_GBM = 1 if pbool("angle_use_gbm", False) else 0

    EN_LIBCXX_UNSTABLE = 0
    want_libcxx_unstable = False
    if pbool("use_custom_libcxx", True):
        unstable = ""
        if "libcxx_unstable" in PROPS:
            unstable = prop("libcxx_unstable", "false")
        elif "libcxx_abi_unstable" in PROPS:
            unstable = prop("libcxx_abi_unstable", "false")
        else:
            unstable = "true"
        want_libcxx_unstable = unstable == "true"
    if PLATFORM == "ios":
        # iOS 不支持 bundled libc++，强制使用 Xcode 工具链 libc++。
        if want_libcxx_unstable or LIBCXX_UNSTABLE_CLI == "true":
            log("[gen_cmake] [warn] iOS 不支持 libcxx unstable（bundled libc++），"
                "已强制关闭并使用 Xcode 工具链 libc++", err=True)
        EN_LIBCXX_UNSTABLE = 0
    elif want_libcxx_unstable:
        EN_LIBCXX_UNSTABLE = 1


def finalize_libcxx():
    missing = []
    if not os.path.isfile(os.path.join(REPO_ROOT, "third_party/libc++/src/include/new")):
        missing.append("third_party/libc++/src/include/new")
    if not os.path.isfile(os.path.join(REPO_ROOT, "third_party/libc++abi/src/include/__cxxabi_config.h")):
        missing.append("third_party/libc++abi/src/include/__cxxabi_config.h")
    if PLATFORM == "android" and not os.path.isfile(
            os.path.join(REPO_ROOT, "third_party/libunwind/src/src/libunwind.cpp")):
        missing.append("third_party/libunwind/src/src/libunwind.cpp")
    if not os.path.isfile(
            os.path.join(REPO_ROOT, "third_party/llvm-libc/src/shared/fp_bits.h")):
        missing.append("third_party/llvm-libc/src/shared/fp_bits.h")
    if EN_LIBCXX_UNSTABLE == 1 and missing:
        log("[gen_cmake] [error] 已请求 libcxx unstable，但 bundled libc++ 源码缺失: %s"
            % ", ".join(missing), err=True)
        sys.exit(1)


# ============================================================
# 4. 读取 .gni 源文件清单（GN 子集解释器）
# ============================================================

GN_GNI_FILES = [
    "src/libGLESv2.gni",
    "src/compiler.gni",
    "src/libANGLE/renderer/gl/gl_backend.gni",
    "src/libANGLE/renderer/vulkan/vulkan_backend.gni",
    "src/libANGLE/renderer/metal/metal_backend.gni",
    "src/libANGLE/renderer/null/null_backend.gni",
]

GN_WANT = (
    "libangle_common_sources libangle_common_shader_state_sources "
    "libangle_common_cl_sources xxhash_sources "
    "libangle_image_util_sources "
    "libangle_gpu_info_util_sources libangle_gpu_info_util_vulkan_sources "
    "libangle_gpu_info_util_android_sources libangle_gpu_info_util_linux_sources "
    "libangle_gpu_info_util_ios_sources "
    "libangle_sources libangle_cl_sources libangle_mac_sources "
    "libangle_capture_sources "
    "libglesv2_entry_point_sources libglesv2_sources libglesv2_cl_sources "
    "libegl_sources "
    "gl_backend_sources vulkan_backend_sources metal_backend_sources null_backend_sources "
    "angle_translator_sources angle_translator_essl_symbol_table_sources "
    "angle_translator_essl_sources angle_translator_glsl_sources "
    "angle_translator_glsl_apple_sources angle_translator_glsl_base_sources "
    "angle_translator_glsl_and_vulkan_base_sources "
    "angle_translator_lib_spirv_sources angle_translator_lib_msl_sources "
    "angle_translator_lib_ir_sources angle_preprocessor_sources"
).split()


def _gn_tokenize(text):
    tokens = []
    i = 0
    n = len(text)
    while i < n:
        c = text[i]
        if c in " \t\r":
            i += 1
            continue
        if c == "\n":
            tokens.append(("nl", "\n"))
            i += 1
            continue
        if c == "#":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if c == '"':
            j = i + 1
            s = []
            while j < n:
                if text[j] == "\\" and j + 1 < n:
                    s.append(text[j + 1])
                    j += 2
                    continue
                if text[j] == '"':
                    break
                s.append(text[j])
                j += 1
            tokens.append(("str", "".join(s)))
            i = j + 1
            continue
        two = text[i:i + 2]
        if two in ("==", "!=", "&&", "||", "+=", "<=", ">="):
            tokens.append(("op", two))
            i += 2
            continue
        if c in "()[]{},=+!<>-*/;":
            tokens.append(("op", c))
            i += 1
            continue
        if c.isalpha() or c == "_":
            j = i
            while j < n and (text[j].isalnum() or text[j] == "_"):
                j += 1
            tokens.append(("id", text[i:j]))
            i = j
            continue
        if c.isdigit():
            j = i
            while j < n and (text[j].isdigit() or text[j] == "."):
                j += 1
            tokens.append(("num", text[i:j]))
            i = j
            continue
        i += 1
    return tokens


def _gn_str(v):
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, list):
        return "\x1c".join(v)
    if v is None:
        return ""
    return str(v)


def _gn_truthy(v):
    if v is None:
        return False
    if isinstance(v, bool):
        return v
    if isinstance(v, list):
        return len(v) > 0
    s = str(v)
    if s == "true":
        return True
    if s in ("false", ""):
        return False
    if s.isdigit():
        return int(s) != 0
    return True


class GnInterp:
    """够用的 GN 子集解释器：赋值、+=、if/else、列表拼接、import（忽略）。"""

    def __init__(self, vars_map):
        self.vars = vars_map
        self.toks = []
        self.i = 0

    # -- token helpers --
    def peek(self, off=0):
        idx = self.i + off
        if idx < len(self.toks):
            return self.toks[idx]
        return (None, None)

    def next(self):
        t = self.peek()
        self.i += 1
        return t

    def skip_newlines(self):
        while self.peek()[0] == "nl" or self.peek() == ("op", ";"):
            self.i += 1

    def run_file(self, path):
        with open(path, encoding="utf-8", errors="replace") as fh:
            self.toks = _gn_tokenize(fh.read())
        self.i = 0
        self.parse_block(True, top=True)

    # -- statements --
    def parse_block(self, active, top=False):
        while True:
            self.skip_newlines()
            kind, tok = self.peek()
            if kind is None:
                return
            if tok == "}":
                if top:
                    self.i += 1
                    continue
                self.i += 1
                return
            if kind == "id" and tok == "if":
                self.parse_if(active)
                continue
            if kind == "id" and tok == "import":
                self.i += 1
                if self.peek() == ("op", "("):
                    self.skip_parens()
                continue
            if kind == "id" and self.peek(1) in (("op", "="), ("op", "+=")):
                op = self.peek(1)[1]
                self.i += 2
                rhs = self.parse_expr()
                if active:
                    self.assign(tok, op, rhs)
                continue
            if kind == "id" and self.peek(1) == ("op", "{"):
                self.i += 1
                self.skip_brace_block()
                continue
            # 其它语句：跳到行尾
            self.skip_statement_tail()

    def parse_if(self, active):
        self.i += 1  # if
        cond = self.parse_condition()
        taken = active and _gn_truthy(cond)
        while self.peek()[0] == "nl":
            self.i += 1
        if self.peek() == ("op", "{"):
            self.i += 1
            self.parse_block(taken)
        while True:
            save = self.i
            self.skip_newlines()
            if self.peek() == ("id", "else"):
                self.i += 1
                if self.peek() == ("id", "if"):
                    self.i += 1
                    c = self.parse_condition()
                    t = active and not taken and _gn_truthy(c)
                    while self.peek()[0] == "nl":
                        self.i += 1
                    if self.peek() == ("op", "{"):
                        self.i += 1
                        self.parse_block(t)
                    if t:
                        taken = True
                    continue
                t = active and not taken
                while self.peek()[0] == "nl":
                    self.i += 1
                if self.peek() == ("op", "{"):
                    self.i += 1
                    self.parse_block(t)
                taken = True
                return
            self.i = save
            return

    def parse_condition(self):
        if self.peek() == ("op", "("):
            self.i += 1
            v = self.parse_expr()
            if self.peek() == ("op", ")"):
                self.i += 1
            return v
        return self.parse_expr()

    def skip_parens(self):
        if self.peek() != ("op", "("):
            return
        depth = 0
        while True:
            k, t = self.peek()
            if k is None:
                return
            self.i += 1
            if t == "(":
                depth += 1
            elif t == ")":
                depth -= 1
                if depth == 0:
                    return

    def skip_brace_block(self):
        depth = 0
        while True:
            k, t = self.peek()
            if k is None:
                return
            self.i += 1
            if t == "{":
                depth += 1
            elif t == "}":
                depth -= 1
                if depth == 0:
                    return

    def skip_statement_tail(self):
        depth = 0
        while True:
            k, t = self.peek()
            if k is None:
                return
            if k == "nl" and depth == 0:
                self.i += 1
                return
            if t == "}" and depth == 0:
                return
            self.i += 1
            if t in ("(", "[", "{"):
                depth += 1
            elif t in (")", "]", "}"):
                depth -= 1

    # -- expressions --
    def parse_expr(self):
        return self.parse_or()

    def parse_or(self):
        v = self.parse_and()
        while self.peek() == ("op", "||"):
            self.i += 1
            r = self.parse_and()
            v = _gn_truthy(v) or _gn_truthy(r)
        return v

    def parse_and(self):
        v = self.parse_cmp()
        while self.peek() == ("op", "&&"):
            self.i += 1
            r = self.parse_cmp()
            v = _gn_truthy(v) and _gn_truthy(r)
        return v

    def parse_cmp(self):
        left = self.parse_add()
        while self.peek()[0] == "op" and self.peek()[1] in ("==", "!="):
            op = self.next()[1]
            right = self.parse_add()
            eq = _gn_str(left) == _gn_str(right)
            left = eq if op == "==" else not eq
        return left

    def parse_add(self):
        v = self.parse_unary()
        while self.peek() == ("op", "+"):
            self.i += 1
            r = self.parse_unary()
            v = self.concat(v, r)
        return v

    @staticmethod
    def _as_items(v):
        if isinstance(v, list):
            return list(v)
        s = _gn_str(v)
        if s in ("", "true", "false"):
            return []
        return [x for x in s.split("\x1c") if x != ""]

    @classmethod
    def concat(cls, a, b):
        if isinstance(a, list) or isinstance(b, list):
            return cls._as_items(a) + cls._as_items(b)
        sa, sb = _gn_str(a), _gn_str(b)
        if sa in ("", "true", "false"):
            return b
        if sb in ("", "true", "false"):
            return a
        return sa + "\x1c" + sb

    def parse_unary(self):
        if self.peek() == ("op", "!"):
            self.i += 1
            return not _gn_truthy(self.parse_unary())
        if self.peek() == ("op", "-"):
            self.i += 1
            return self.parse_unary()
        return self.parse_primary()

    def parse_primary(self):
        while self.peek()[0] == "nl":
            self.i += 1
        k, t = self.peek()
        if k is None:
            return None
        if k == "str":
            self.i += 1
            return t
        if k == "num":
            self.i += 1
            return t
        if k == "op" and t == "(":
            self.i += 1
            v = self.parse_expr()
            if self.peek() == ("op", ")"):
                self.i += 1
            return v
        if k == "op" and t == "[":
            self.i += 1
            items = []
            while True:
                kk, tt = self.peek()
                if kk is None:
                    break
                if kk == "nl":
                    self.i += 1
                    continue
                if kk == "op" and tt == "]":
                    self.i += 1
                    break
                if kk == "op" and tt == ",":
                    self.i += 1
                    continue
                if kk == "op" and tt == "-":
                    self.i += 1
                    continue
                v = self.parse_unary()
                if isinstance(v, list):
                    items.extend(v)
                elif v is not None and _gn_str(v) not in ("true", "false"):
                    items.append(_gn_str(v))
            return items
        if k == "id":
            self.i += 1
            if t == "true":
                return True
            if t == "false":
                return False
            if self.peek() == ("op", "("):
                # 函数调用：跳过参数
                self.skip_parens()
                if t == "defined":
                    return False
                return None
            if t in self.vars:
                return self.vars[t]
            return None
        if k == "op" and t in ("{",):
            self.skip_brace_block()
            return None
        self.i += 1
        return None

    def assign(self, name, op, value):
        val = _gn_str(value) if value is not None else "false"
        if isinstance(value, bool):
            val = "true" if value else "false"
        if op == "=":
            self.vars[name] = val
        elif op == "+=":
            cur = self.vars.get(name, "")
            if cur == "":
                self.vars[name] = val
            elif val != "":
                self.vars[name] = cur + "\x1c" + val


def read_gni_lists():
    global GN_LISTS
    gn_vars = {}
    gn_vars["is_android"] = "true" if PLATFORM == "android" else "false"
    gn_vars["is_linux"] = "true" if PLATFORM == "linux" else "false"
    gn_vars["is_ios"] = "true" if PLATFORM == "ios" else "false"
    gn_vars["is_apple"] = "true" if PLATFORM == "ios" else "false"
    gn_vars["is_mac"] = "false"
    gn_vars["is_win"] = "false"
    gn_vars["is_chromeos"] = "false"
    gn_vars["is_fuchsia"] = "false"
    gn_vars["angle_has_build"] = "true"
    gn_vars["angle_standalone"] = prop("angle_standalone", "false")
    gn_vars["angle_has_astc_encoder"] = bool_file(pbool("angle_has_astc_encoder", False))
    gn_vars["angle_enable_unwind_backtrace_support"] = bool_file(EN_UNWIND_BACKTRACE)
    gn_vars["angle_is_winuwp"] = "false"
    gn_vars["angle_use_x11"] = bool_file(EN_USE_X11)
    gn_vars["angle_use_wayland"] = bool_file(EN_USE_WAYLAND)
    gn_vars["angle_use_gbm"] = bool_file(EN_USE_GBM)
    gn_vars["angle_use_vulkan_null_display"] = "false"
    gn_vars["angle_enable_cgl"] = "false"
    gn_vars["angle_enable_explicit_context"] = bool_file(EN_EXPLICIT_CONTEXT)
    gn_vars["angle_enable_cl"] = bool_file(EN_CL)
    gn_vars["angle_enable_vulkan"] = bool_file(EN_VULKAN)
    gn_vars["angle_enable_gl"] = bool_file(EN_GL)
    gn_vars["angle_enable_glsl"] = bool_file(EN_GLSL)
    gn_vars["angle_enable_essl"] = bool_file(EN_ESSL)
    gn_vars["angle_enable_metal"] = bool_file(EN_METAL)
    gn_vars["angle_enable_msl"] = bool_file(EN_MSL)
    gn_vars["angle_enable_hlsl"] = "false"
    gn_vars["angle_enable_wgpu"] = "false"
    gn_vars["angle_enable_null"] = bool_file(pbool("angle_enable_null", False))
    gn_vars["angle_enable_d3d11"] = "false"
    gn_vars["angle_ir"] = bool_file(EN_IR)
    gn_vars["angle_has_frame_capture"] = bool_file(FRAME_CAPTURE)
    gn_vars["angle_build_vulkan_system_info"] = "true"
    gn_vars["angle_metal_toolchain_dir"] = ""
    gn_vars["target_os"] = PLATFORM
    gn_vars["host_os"] = "mac" if PLATFORM == "ios" else "linux"
    gn_vars["build_with_chromium"] = "false"
    gn_vars["use_fuzzing_engine"] = "false"

    interp = GnInterp(gn_vars)
    for rel in GN_GNI_FILES:
        p = os.path.join(REPO_ROOT, rel)
        if not os.path.isfile(p):
            continue
        interp.run_file(p)

    GN_LISTS = {}
    for w in GN_WANT:
        if w:
            GN_LISTS[w] = gn_vars.get(w, "")


# ============================================================
# 5. 源文件收集
# ============================================================

def collect_sources():
    global ANGLE_SOURCES, EGL_SOURCES, GLESV2_SOURCES
    ANGLE_SOURCES = []
    EGL_SOURCES = []
    GLESV2_SOURCES = []
    seen = set()

    def add_source(f):
        if not f.endswith((".cpp", ".cc", ".c", ".mm")):
            return
        if not os.path.isfile(os.path.join(REPO_ROOT, f)):
            log("[gen_cmake] [warn] 源文件不存在: %s" % f, err=True)
            return
        ANGLE_SOURCES.append(f)

    def gn_items(name):
        v = GN_LISTS.get(name, "")
        if not v:
            return []
        return [x for x in v.split("\x1c") if x]

    def add_gn_list(name, prefix=""):
        for item in gn_items(name):
            add_source(prefix + item)

    def add_target_list(out_name, name, prefix=""):
        for item in gn_items(name):
            path = prefix + item
            if not path.endswith((".cpp", ".cc", ".c", ".mm")):
                continue
            if not os.path.isfile(os.path.join(REPO_ROOT, path)):
                continue
            if path in seen:
                continue
            seen.add(path)
            if out_name == "EGL_SOURCES":
                EGL_SOURCES.append(path)
            else:
                GLESV2_SOURCES.append(path)

    # ---- common / image_util / gpu_info_util ----
    add_gn_list("libangle_common_sources")
    add_gn_list("libangle_common_shader_state_sources")
    if EN_CL == 1:
        add_gn_list("libangle_common_cl_sources")
    add_gn_list("xxhash_sources")

    add_source("src/common/angle_version_info.cpp")
    add_source("src/common/gl_enum_utils.cpp")
    add_source("src/common/gl_enum_utils_autogen.cpp")
    if PLATFORM in ("linux", "android"):
        add_source("src/common/linux/dma_buf_utils.cpp")

    add_gn_list("libangle_image_util_sources")

    add_gn_list("libangle_gpu_info_util_sources")
    add_gn_list("libangle_gpu_info_util_vulkan_sources")
    if PLATFORM == "android":
        add_gn_list("libangle_gpu_info_util_android_sources")
    elif PLATFORM == "linux":
        add_gn_list("libangle_gpu_info_util_linux_sources")
    elif PLATFORM == "ios":
        add_gn_list("libangle_gpu_info_util_ios_sources")

    # libANGLE 主体
    add_gn_list("libangle_sources")
    if EN_CL == 1:
        add_gn_list("libangle_cl_sources")
    if PLATFORM == "ios":
        add_gn_list("libangle_mac_sources")
        add_source("src/libANGLE/renderer/driver_utils_ios.mm")

    # frame capture
    if FRAME_CAPTURE == 1:
        add_gn_list("libangle_capture_sources")
        add_source("src/common/frame_capture_shared.cpp")
        add_source("src/common/frame_capture_binary_data.cpp")
        add_source("src/common/frame_capture_utils.cpp")
        add_source("src/common/frame_capture_utils_autogen.cpp")
        add_source("src/libANGLE/capture/validation_expression.cpp")
        add_source("src/libANGLE/capture/serialize.cpp")
        add_source("src/common/serializer/JsonSerializer.cpp")
    else:
        add_source("src/libANGLE/capture/FrameCapture_mock.cpp")
        add_source("src/libANGLE/capture/serialize_mock.cpp")

    # translator / preprocessor
    add_gn_list("angle_translator_sources")
    add_gn_list("angle_translator_essl_symbol_table_sources")
    needs_glsl_base = 0
    needs_glsl_and_vulkan_base = 0
    if EN_ESSL == 1:
        needs_glsl_base = 1
        add_gn_list("angle_translator_essl_sources")
    if EN_GLSL == 1:
        needs_glsl_base = 1
        needs_glsl_and_vulkan_base = 1
        add_gn_list("angle_translator_glsl_sources")
        if PLATFORM == "ios":
            add_gn_list("angle_translator_glsl_apple_sources")
    if EN_VULKAN == 1:
        needs_glsl_base = 1
        needs_glsl_and_vulkan_base = 1
        add_gn_list("angle_translator_lib_spirv_sources")
    if EN_MSL == 1:
        add_gn_list("angle_translator_lib_msl_sources")
    if EN_IR == 1:
        add_gn_list("angle_translator_lib_ir_sources")
    if needs_glsl_base == 1:
        add_gn_list("angle_translator_glsl_base_sources")
    if needs_glsl_and_vulkan_base == 1:
        add_gn_list("angle_translator_glsl_and_vulkan_base_sources")
    add_gn_list("angle_preprocessor_sources")

    # 后端
    if EN_VULKAN == 1:
        add_gn_list("vulkan_backend_sources", "src/libANGLE/renderer/vulkan/")
        add_source("src/libANGLE/renderer/vulkan/vk_mem_alloc_wrapper.cpp")
    if EN_GL == 1:
        add_gn_list("gl_backend_sources", "src/libANGLE/renderer/gl/")
    if EN_METAL == 1 or EN_MSL == 1:
        add_gn_list("metal_backend_sources", "src/libANGLE/renderer/metal/")
    if pbool("angle_enable_null", False):
        add_gn_list("null_backend_sources", "src/libANGLE/renderer/null/")

    # Vulkan loader / ICD / SPIR-V 工具
    add_source("src/common/vulkan/libvulkan_loader.cpp")
    add_source("src/common/vulkan/vulkan_icd.cpp")
    if PLATFORM == "android" and os.path.isfile(
            os.path.join(REPO_ROOT, "src/common/driver_helper.cpp")):
        add_source("src/common/driver_helper.cpp")
    if EN_VULKAN == 1 or EN_CL == 1:
        add_source("src/common/spirv/angle_spirv_utils.cpp")
        add_source("src/common/spirv/spirv_instruction_builder_autogen.cpp")
        add_source("src/common/spirv/spirv_instruction_parser_autogen.cpp")

    # libEGL / libGLESv2 目标源文件
    add_target_list("EGL_SOURCES", "libegl_sources")
    add_target_list("GLESV2_SOURCES", "libglesv2_entry_point_sources")
    add_target_list("GLESV2_SOURCES", "libglesv2_sources")
    if EN_CL == 1:
        add_target_list("GLESV2_SOURCES", "libglesv2_cl_sources")

    # 去重并保持首次出现顺序
    deduped = []
    seen2 = set()
    for f in ANGLE_SOURCES:
        if f not in seen2:
            seen2.add(f)
            deduped.append(f)
    ANGLE_SOURCES = deduped


# ============================================================
# 6. 依赖拉取与 Android NDK
# ============================================================

def _parse_gitmodules():
    mods = {}
    path = url = cond = ""
    gm = os.path.join(REPO_ROOT, ".gitmodules")
    if not os.path.isfile(gm):
        return mods
    with open(gm, encoding="utf-8", errors="replace") as fh:
        for line in fh:
            if re.match(r'^\s*\[submodule\s+"', line):
                if path:
                    mods[path] = (cond, url)
                path = url = cond = ""
                continue
            m = re.match(r"^\s*path\s*=\s*(.*?)\s*$", line)
            if m:
                path = m.group(1)
                continue
            m = re.match(r"^\s*url\s*=\s*(.*?)\s*$", line)
            if m:
                url = m.group(1)
                continue
            m = re.match(r"^\s*gclient-condition\s*=\s*(.*?)\s*$", line)
            if m:
                cond = m.group(1)
                continue
    if path:
        mods[path] = (cond, url)
    return mods


def _host_os():
    sysname = os.uname().sysname if hasattr(os, "uname") else ""
    if sysname.startswith("Darwin"):
        return "mac"
    if sysname.startswith(("MINGW", "MSYS", "CYGWIN")):
        return "win"
    return "linux"


class _CondParser:
    def __init__(self, tokens, host_os):
        self.tokens = tokens
        self.pos = 0
        self.host_os = host_os

    def peek(self):
        return self.tokens[self.pos] if self.pos < len(self.tokens) else None

    def consume(self):
        t = self.peek()
        self.pos += 1
        return t

    def parse_atom(self):
        tok = self.consume()
        if tok == "(":
            r = self.parse_or()
            if self.peek() == ")":
                self.consume()
            return r
        if self.peek() == "==":
            self.consume()
            right = self.consume()
            left = self.host_os if tok == "host_os" else tok
            return left == right
        if tok == "build_with_chromium":
            return False
        if tok == "checkout_android":
            return PLATFORM == "android"
        if tok == "checkout_linux":
            return PLATFORM == "linux"
        if tok == "checkout_mac":
            return PLATFORM == "mac"
        if tok == "checkout_win":
            return PLATFORM == "win"
        if tok == "checkout_ios":
            return PLATFORM == "ios"
        if tok in ("checkout_angle_dawn_deps", "checkout_angle_cl_deps",
                   "checkout_angle_mesa", "checkout_angle_partition_alloc"):
            return False
        if tok == "true":
            return True
        if tok == "false":
            return False
        return True

    def parse_not(self):
        if self.peek() == "not":
            self.consume()
            return not self.parse_not()
        return self.parse_atom()

    def parse_and(self):
        v = self.parse_not()
        while self.peek() == "and":
            self.consume()
            r = self.parse_not()
            v = v and r
        return v

    def parse_or(self):
        v = self.parse_and()
        while self.peek() == "or":
            self.consume()
            r = self.parse_and()
            v = v or r
        return v


def evaluate_condition(cond):
    normalized = cond.replace("(", " ( ").replace(")", " ) ").replace("==", " == ").replace('"', " ")
    tokens = normalized.split()
    if not tokens:
        return True
    return _CondParser(tokens, _host_os()).parse_or()


def map_url_to_github(u):
    """返回 (url, is_gh, sparse_subdir)。"""
    if u.startswith("https://github.com/"):
        return u, True, ""
    m = re.match(r"^https://chromium\.googlesource\.com/external/github\.com/(.+)$", u)
    if m:
        p = m.group(1)
        if p.endswith(".git"):
            p = p[:-4]
        if p.startswith("llvm/llvm-project/"):
            return "https://github.com/llvm/llvm-project.git", False, p[len("llvm/llvm-project/"):]
        return "https://github.com/%s.git" % p, True, ""
    prefix = "https://chromium.googlesource.com/chromium/src/"
    if u.startswith(prefix):
        p = u[len(prefix):]
        if p.endswith(".git"):
            p = p[:-4]
        return "https://github.com/chromium-full-mirror/chromium_src_%s.git" % p.replace("/", "_"), True, ""
    prefix = "https://chromium.googlesource.com/chromium/tools/"
    if u.startswith(prefix):
        p = u[len(prefix):]
        if p.endswith(".git"):
            p = p[:-4]
        return "https://github.com/chromium-full-mirror/chromium_tools_%s.git" % p.replace("/", "_"), True, ""
    if u.startswith("https://swiftshader.googlesource.com/SwiftShader"):
        return "https://github.com/google/swiftshader.git", True, ""
    if u.startswith("https://dawn.googlesource.com/dawn"):
        return "https://github.com/google/dawn.git", True, ""
    if u.startswith("https://chromium.googlesource.com/vulkan-deps"):
        return "https://github.com/google/vulkan-deps.git", True, ""
    if u.startswith("https://chromium.googlesource.com/catapult"):
        return "https://github.com/google/catapult.git", True, ""
    return u, False, ""


def pinned_sha(p):
    r = run(["git", "ls-tree", "HEAD", "--", p], cwd=REPO_ROOT, capture=True)
    lines = (r.stdout or "").splitlines()
    if not lines:
        return None
    line = lines[0]
    if line.startswith("160000 commit ") and "\t" in line:
        parts = line.split()
        if len(parts) >= 3:
            return parts[2]
    return None


def clone_github_default(p, u, force):
    full = os.path.join(REPO_ROOT, p)
    if os.path.exists(full) and not os.path.exists(os.path.join(full, ".git")):
        log("[clean] %s: 目录不是有效 git 仓库，重置" % p)
        shutil.rmtree(full, ignore_errors=True)
    if os.path.exists(full) and force == 1:
        log("[reset] %s" % p)
        shutil.rmtree(full, ignore_errors=True)

    run(["git", "config", "submodule.%s.url" % p, u], cwd=REPO_ROOT)

    if os.path.exists(os.path.join(full, ".git")):
        log("[update] %s <- %s (默认分支)" % (p, u))
        ok = run(["git", "-C", full, "remote", "set-url", "origin", u]).returncode == 0
        if not ok:
            ok = run(["git", "-C", full, "remote", "add", "origin", u]).returncode == 0
        if ok:
            if run(["git", "-C", full, "fetch", "--depth", "1", "origin", "HEAD"]).returncode == 0 and \
                    run(["git", "-C", full, "reset", "--hard", "-q", "FETCH_HEAD"]).returncode == 0:
                head = (run(["git", "-C", full, "rev-parse", "--short", "HEAD"], capture=True).stdout or "").strip()
                log("[ok] %s @ %s (默认分支)" % (p, head))
                return True
        log("[warn] %s: 更新默认分支失败，沿用现有版本" % p, err=True)
        return True

    os.makedirs(os.path.dirname(full), exist_ok=True)
    log("[clone] %s <- %s (默认分支, depth 1)" % (p, u))
    if run(["git", "clone", "--depth", "1", u, full]).returncode != 0:
        shutil.rmtree(full, ignore_errors=True)
        log("[fail] %s: git clone 失败" % p, err=True)
        return False
    head = (run(["git", "-C", full, "rev-parse", "--short", "HEAD"], capture=True).stdout or "").strip()
    log("[ok] %s @ %s (默认分支)" % (p, head))
    return True


def already_ok(p, sha):
    full = os.path.join(REPO_ROOT, p)
    if not os.path.exists(os.path.join(full, ".git")):
        return False
    cur = (run(["git", "-C", full, "rev-parse", "HEAD"], capture=True).stdout or "").strip()
    return cur == sha


def clone_submodule(p, u, sha, force):
    full = os.path.join(REPO_ROOT, p)
    if already_ok(p, sha):
        log("[skip] %s 已是 %s" % (p, sha[:10]))
        return True

    if os.path.exists(full):
        if not os.path.exists(os.path.join(full, ".git")):
            log("[clean] %s: 目录不是有效 submodule，重置" % p)
            shutil.rmtree(full, ignore_errors=True)
        elif force == 1:
            log("[reset] %s" % p)
            shutil.rmtree(full, ignore_errors=True)

    run(["git", "config", "submodule.%s.url" % p, u], cwd=REPO_ROOT)

    log("[fetch] %s <- %s @ %s" % (p, u, sha[:10]))
    mod_dir = os.path.join(REPO_ROOT, ".git", "modules", p)
    if not os.path.isdir(mod_dir):
        os.makedirs(mod_dir, exist_ok=True)
        run(["git", "init", "-q", "--bare", mod_dir])
    if run(["git", "-C", mod_dir, "remote", "set-url", "origin", u]).returncode != 0:
        run(["git", "-C", mod_dir, "remote", "add", "origin", u])

    for lk in ("shallow.lock", "index.lock", "HEAD.lock"):
        try:
            os.remove(os.path.join(mod_dir, lk))
        except OSError:
            pass

    if run(["git", "-C", mod_dir, "fetch", "--depth", "1", "origin", sha]).returncode != 0:
        if run(["git", "-C", mod_dir, "fetch", "--depth", "50", "origin"]).returncode != 0:
            log("[fail] %s: fetch 失败" % p, err=True)
            return False

    if os.path.isdir(os.path.join(full, ".git")):
        shutil.rmtree(os.path.join(full, ".git"), ignore_errors=True)
    os.makedirs(full, exist_ok=True)
    depth = len([x for x in p.split("/") if x])
    ups = "../" * depth
    rel_mod = ups + ".git/modules/" + p
    with open(os.path.join(full, ".git"), "w", encoding="utf-8") as fh:
        fh.write("gitdir: %s\n" % rel_mod)

    rel_work = "../" * (2 + depth) + p
    run(["git", "-C", mod_dir, "config", "core.bare", "false"])
    run(["git", "-C", mod_dir, "config", "core.worktree", rel_work])

    if run(["git", "-C", full, "checkout", "-q", "-f", sha]).returncode != 0:
        log("[fail] %s: checkout 失败" % p, err=True)
        return False
    if not already_ok(p, sha):
        log("[fail] %s: SHA 不匹配 (期望 %s)" % (p, sha[:10]), err=True)
        return False
    log("[ok] %s @ %s" % (p, sha[:10]))
    return True


def sparse_paths_for(subdir):
    # libc++ 新版本通过 shared/*.h 复用 llvm-libc 的头部实现；submodule
    # third_party/llvm-libc/src 对应 llvm-project/libc，只需拉取编译所需子目录。
    if subdir == "libc":
        return ["libc/shared", "libc/src/__support", "libc/hdr", "libc/include"]
    return [subdir]


def clone_llvm_sparse(p, u, sha, subdir):
    full = os.path.join(REPO_ROOT, p)
    nested = os.path.join(full, subdir)
    paths = sparse_paths_for(subdir)

    def populated():
        # 稀疏拉取后，subdir 的内容会被搬到 full 根目录（与 gitlink 目录布局一致），
        # 因此只要 full 下存在除 .git 外的条目，且不存在嵌套的 subdir，即视为已就绪。
        if not os.path.isdir(full) or os.path.isdir(nested):
            return False
        return any(e.name != ".git" for e in os.scandir(full))

    if os.path.exists(os.path.join(full, ".git")) and os.listdir(full):
        cur = (run(["git", "-C", full, "rev-parse", "HEAD"], capture=True).stdout or "").strip()
        if cur == sha and populated():
            log("[skip] %s 已是 %s (sparse:%s)" % (p, sha[:10], subdir))
            run(["git", "config", "submodule.%s.ignore" % p, "all"], cwd=REPO_ROOT)
            return True

    shutil.rmtree(full, ignore_errors=True)
    os.makedirs(full, exist_ok=True)
    log("[sparse] %s <- %s @ %s (%s)" % (p, u, sha[:10], subdir))
    run(["git", "-C", full, "init", "-q"])
    run(["git", "-C", full, "remote", "add", "origin", u])
    run(["git", "-C", full, "config", "remote.origin.promisor", "true"])
    run(["git", "-C", full, "config", "remote.origin.partialclonefilter", "blob:none"])
    run(["git", "-C", full, "config", "core.sparseCheckout", "true"])
    run(["git", "-C", full, "config", "core.sparseCheckoutCone", "false"])
    os.makedirs(os.path.join(full, ".git", "info"), exist_ok=True)
    with open(os.path.join(full, ".git", "info", "sparse-checkout"), "w", encoding="utf-8") as fh:
        for sp in paths:
            fh.write("/%s/\n" % sp)

    if run(["git", "-C", full, "fetch", "--depth", "1", "--filter=blob:none", "origin", sha]).returncode != 0:
        if run(["git", "-C", full, "fetch", "--filter=blob:none", "origin", sha]).returncode != 0:
            log("[fail] %s: sparse fetch 失败" % p, err=True)
            return False
    if run(["git", "-C", full, "checkout", "-q", "-f", sha]).returncode != 0:
        log("[fail] %s: sparse checkout 失败" % p, err=True)
        return False
    if not populated():
        # 某些 git 版本在首次 checkout 时未应用 sparse-checkout，重放一次。
        run(["git", "-C", full, "sparse-checkout", "reapply"])
        run(["git", "-C", full, "read-tree", "-mu", "HEAD"])
        run(["git", "-C", full, "checkout", "-q", "-f", sha])
    # sparse-checkout 会把 subdir 检出到 full/<subdir>；而 submodule 的目录布局
    # 是该 subdir 的内容直接位于 full 根下，因此把内容上移一层并删除多余目录。
    if os.path.isdir(nested):
        for name in os.listdir(nested):
            src_path = os.path.join(nested, name)
            dst_path = os.path.join(full, name)
            if os.path.exists(dst_path):
                if os.path.isdir(dst_path) and not os.path.islink(dst_path):
                    shutil.rmtree(dst_path)
                else:
                    os.unlink(dst_path)
            shutil.move(src_path, dst_path)
        os.rmdir(nested)
    if not populated():
        log("[fail] %s: sparse checkout 后目录 %s 为空" % (p, subdir), err=True)
        return False
    run(["git", "config", "submodule.%s.ignore" % p, "all"], cwd=REPO_ROOT)
    log("[ok] %s @ %s (%s, sparse)" % (p, sha[:10], subdir))
    return True


PERFETTO_SDK_URLS = {
    "perfetto.h": "https://raw.githubusercontent.com/google/perfetto/v47.0/sdk/perfetto.h",
    "perfetto.cc": "https://raw.githubusercontent.com/google/perfetto/v47.0/sdk/perfetto.cc",
}
RENDERDOC_HEADER_URL = (
    "https://raw.githubusercontent.com/baldurk/renderdoc/v1.1/renderdoc/api/app/renderdoc_app.h"
)


def fetch_perf_tracker_deps():
    if PERF_TRACK != 1:
        return
    log(">>> 拉取 PERF_TRACK 依赖 (perfetto SDK + renderdoc header)...")
    sdk_dir = os.path.join(REPO_ROOT, "third_party", "perfetto_sdk")
    os.makedirs(sdk_dir, exist_ok=True)
    for name, url in PERFETTO_SDK_URLS.items():
        dst = os.path.join(sdk_dir, name)
        if os.path.isfile(dst) and os.path.getsize(dst) > 1024:
            continue
        log("  [download] %s" % name)
        try:
            req = urllib.request.Request(url, headers={"User-Agent": "angle-gen-cmake"})
            with urllib.request.urlopen(req, timeout=120) as resp:
                data = resp.read()
            if len(data) < 1024:
                raise RuntimeError("empty download")
            with open(dst, "wb") as fh:
                fh.write(data)
        except Exception as exc:
            log("[gen_cmake] [warn] 下载 %s 失败: %s（CMake 配置阶段会重试）" % (name, exc),
                err=True)
    rd = os.path.join(REPO_ROOT, "third_party", "renderdoc", "src", "renderdoc_app.h")
    if not os.path.isfile(rd):
        log("  [download] renderdoc_app.h")
        try:
            req = urllib.request.Request(RENDERDOC_HEADER_URL,
                                         headers={"User-Agent": "angle-gen-cmake"})
            with urllib.request.urlopen(req, timeout=60) as resp:
                data = resp.read()
            os.makedirs(os.path.dirname(rd), exist_ok=True)
            with open(rd, "wb") as fh:
                fh.write(data)
        except Exception as exc:
            log("[gen_cmake] [warn] 下载 renderdoc_app.h 失败: %s" % exc, err=True)
    log(">>> PERF_TRACK 依赖检查完成")


def fetch_deps():
    if os.environ.get("SKIP_DEPS", "0") == "1":
        log(">>> 跳过依赖拉取 (SKIP_DEPS=1)")
        return

    log(">>> 拉取依赖 (GitHub 镜像, python)...")
    os.environ["GIT_TERMINAL_PROMPT"] = "0"

    mods = _parse_gitmodules()
    mod_url = {k: v[1] for k, v in mods.items()}
    mod_cond = {k: v[0] for k, v in mods.items()}

    excludes = set([
        "third_party/dawn", "third_party/perfetto",
        "third_party/OpenCL-CTS/src", "third_party/OpenCL-Docs/src",
        "third_party/OpenCL-ICD-Loader/src", "third_party/clspv/src",
        "third_party/SwiftShader",
        "third_party/mesa/src", "third_party/meson", "third_party/libdrm/src", "third_party/llvm/src",
        "tools/clang", "tools/mb", "tools/md_browser", "tools/memory", "tools/perf",
        "tools/protoc_wrapper", "tools/valgrind", "tools/win", "tools/python", "tools/rust", "tools/android",
        "testing", "third_party/android_build_tools", "third_party/android_deps",
        "third_party/android_platform", "third_party/android_sdk", "third_party/ijar",
        "third_party/flatbuffers/src", "third_party/requests/src", "third_party/cpu_features/src",
        "third_party/libpng/src", "third_party/colorama/src",
        "third_party/rust", "third_party/partition_alloc",
        "third_party/clang-format/script", "third_party/VK-GL-CTS/src", "third_party/gles1_conform",
        "third_party/googletest/src", "third_party/vulkan-tools/src",
        "third_party/vulkan-validation-layers/src", "third_party/lunarg-vulkantools/src",
        "third_party/OpenGL-Registry/src",
        "third_party/wayland/src", "third_party/wayland-protocols/src",
        "third_party/cherry", "third_party/Python-Markdown", "third_party/jinja2",
        "third_party/markupsafe", "third_party/jsoncpp", "third_party/catapult",
        "third_party/gles1_conform", "third_party/depot_tools", "third_party/vulkan-deps",
        "third_party/glslang/src", "third_party/re2/src", "third_party/zstd/src",
        "third_party/protobuf", "third_party/expat/src", "third_party/EGL-Registry/src",
        "third_party/spirv-cross/src", "third_party/vulkan-loader/src",
        "third_party/vulkan-utility-libraries/src", "third_party/six", "build",
    ])
    if not pbool("angle_enable_abseil", False):
        excludes.add("third_party/abseil-cpp")
    if not pbool("angle_has_astc_encoder", False):
        excludes.add("third_party/astc-encoder/src")
    if FRAME_CAPTURE != 1:
        excludes.add("third_party/rapidjson/src")
    if NEED_VULKAN_DEPS != 1:
        excludes.add("third_party/spirv-headers/src")
        excludes.add("third_party/spirv-tools/src")
        excludes.add("third_party/vulkan_memory_allocator")
    # llvm-libc 仅作为 bundled libc++ 的公共头文件依赖（libc/shared），
    # 非 libcxx unstable 构建时不需要。
    if EN_LIBCXX_UNSTABLE != 1:
        excludes.add("buildtools")
        excludes.add("third_party/libc++/src")
        excludes.add("third_party/libc++abi/src")
        excludes.add("third_party/libunwind/src")
        excludes.add("third_party/llvm-libc/src")

    extra_include = set()
    for ex in os.environ.get("DEPS_INCLUDE", "").split(","):
        if ex:
            extra_include.add(ex)
    force_deps = 1 if os.environ.get("DEPS_FORCE", "0") == "1" else 0

    llvm_url = "https://github.com/llvm/llvm-project.git"
    llvm_sha = pinned_sha("third_party/llvm/src") or ""
    if not llvm_sha:
        deps = os.path.join(REPO_ROOT, "DEPS")
        if os.path.isfile(deps):
            llvm_sha = _read_first(deps, r"external/github\.com/llvm/llvm-project@([0-9a-f]+)'") or ""

    selected = []
    for path in sorted(mod_url.keys()):
        if path in excludes and path not in extra_include:
            continue
        cond = mod_cond.get(path, "")
        if not evaluate_condition(cond):
            continue
        url, is_gh, sparse = map_url_to_github(mod_url[path])
        if sparse:
            # 注意：DEPS 中 libcxx/libcxxabi/libunwind 的 SHA 是 Chromium 镜像仓库
            # 的提交（如 libc++ 2be29ad5），不在 llvm-project 单仓库里；sparse 拉取
            # 必须用 llvm-project 单仓库的 pinned SHA（third_party/llvm/src）。
            sha = llvm_sha
            if not sha:
                log("[skip] %s: DEPS 中无 llvm-project pinned SHA" % path)
                continue
        elif is_gh:
            sha = "default"
        else:
            sha = pinned_sha(path)
            if not sha:
                log("[skip] %s: 索引中无 pinned SHA" % path)
                continue
        selected.append((path, url, sha, is_gh, sparse))

    log("=== 计划拉取 %d 个 submodule (platform=%s arch=%s mode=%s) ===" %
        (len(selected), PLATFORM, ARCH, MODE))
    for path, url, sha, is_gh, sparse in selected:
        if sparse:
            log("  [%-6s] %-44s %-8s %s (%s)" % ("sparse", path, sha[:10], url, sparse))
        elif is_gh:
            log("  [%-6s] %-44s %-8s %s" % ("github", path, "main", url))
        else:
            log("  [%-6s] %-44s %s  %s" % ("gs", path, sha[:10], url))

    if os.environ.get("DEPS_LIST", "0") == "1":
        return

    ok = 0
    failed = 0
    for path, url, sha, is_gh, sparse in selected:
        if sparse:
            good = clone_llvm_sparse(path, url, sha, sparse)
        elif is_gh:
            good = clone_github_default(path, url, force_deps)
        else:
            good = clone_submodule(path, url, sha, force_deps)
        if good:
            ok += 1
        else:
            failed += 1
    log("")
    log("=== 依赖拉取完成: 成功 %d, 失败 %d ===" % (ok, failed))
    if failed != 0:
        log("[gen_cmake] [warn] 部分依赖拉取失败，继续生成（缺失项会在编译/配置阶段报错）", err=True)


def _ver_key(v):
    """近似 sort -V 的比较键。"""
    parts = re.split(r"(\d+)", v)
    key = []
    for p in parts:
        if p.isdigit():
            key.append((1, int(p)))
        elif p:
            key.append((0, p))
    return key


def _ndk_version(d):
    sp = os.path.join(d, "source.properties")
    if not os.path.isfile(sp):
        return ""
    try:
        with open(sp, encoding="utf-8", errors="replace") as fh:
            for line in fh:
                m = re.match(r"^Pkg\.Revision\s*=\s*(.*)$", line)
                if m:
                    return m.group(1).strip()
    except OSError:
        pass
    return ""


def _http_get(url, timeout=30):
    try:
        with urllib.request.urlopen(url, timeout=timeout) as resp:
            return resp.read().decode("utf-8", errors="replace")
    except Exception:
        return ""


def _http_download(url, dest):
    try:
        req = urllib.request.Request(url, headers={"User-Agent": "angle-gen-cmake"})
        with urllib.request.urlopen(req, timeout=120) as resp, open(dest, "wb") as fh:
            shutil.copyfileobj(resp, fh)
        return True
    except Exception:
        return False


def ensure_android_ndk():
    # 仅在 GitHub Actions Ubuntu 上检查/拉取 DEPS 指定的 Android NDK
    if os.environ.get("GITHUB_ACTIONS") != "true":
        return
    if _host_os() != "linux":
        return
    if PLATFORM != "android":
        return

    deps = os.path.join(REPO_ROOT, "DEPS")
    pinned = _read_first(deps, r"'android_ndk_version':\s*Str\('[^']*@([^']*)'\)") or ""
    if not pinned:
        pinned = _read_first(deps, r"'android_ndk_version':\s*Str\('([^']*)'\)") or ""
    if not pinned:
        # old_angle 的 DEPS 没有 android_ndk_version，固定使用 NDK r30 以保证 CI 可复现。
        pinned = "30.0.16248370"
        log("[gen_cmake] [warn] DEPS 未指定 android_ndk_version，使用默认 NDK r30 (%s)"
            % pinned, err=True)

    candidates = []
    for var in ("ANDROID_NDK_ROOT", "ANDROID_NDK_HOME", "ANDROID_NDK", "ANDROID_NDK_LATEST_HOME"):
        val = os.environ.get(var, "")
        if val and os.path.isfile(os.path.join(val, "source.properties")):
            candidates.append(val)
    sdk_root = os.environ.get("ANDROID_HOME", os.environ.get("ANDROID_SDK_ROOT", ""))
    if not sdk_root:
        for d in ("/usr/local/lib/android/sdk", os.path.expanduser("~/Android/Sdk"),
                  os.path.expanduser("~/Library/Android/sdk")):
            if os.path.isdir(os.path.join(d, "ndk")):
                sdk_root = d
                break
    if sdk_root and os.path.isdir(os.path.join(sdk_root, "ndk")):
        try:
            for name in sorted(os.listdir(os.path.join(sdk_root, "ndk"))):
                d = os.path.join(sdk_root, "ndk", name)
                if os.path.isfile(os.path.join(d, "source.properties")):
                    candidates.append(d)
        except OSError:
            pass

    best_root = ""
    best_ver = ""
    for d in candidates:
        v = _ndk_version(d)
        if not v:
            continue
        if not best_ver:
            best_root, best_ver = d, v
            continue
        if _ver_key(v) > _ver_key(best_ver):
            best_root, best_ver = d, v

    need_fetch = True
    if best_ver and _ver_key(best_ver) >= _ver_key(pinned):
        need_fetch = False

    if need_fetch:
        log(">>> [ndk] 当前 NDK (%s) 低于 DEPS 固定版本 %s，开始拉取..." % (best_ver or "未找到", pinned))
        if not sdk_root and best_root:
            m = re.match(r"^(.*)/ndk/[^/]+$", best_root)
            if m:
                sdk_root = m.group(1)
        sdk_root = sdk_root or "/usr/local/lib/android/sdk"

        sdkmanager = ""
        for v in (os.path.join(sdk_root, "cmdline-tools/latest/bin/sdkmanager"),
                  os.path.join(sdk_root, "tools/bin/sdkmanager"),
                  shutil.which("sdkmanager") or ""):
            if v and os.path.isfile(v) and os.access(v, os.X_OK):
                sdkmanager = v
                break

        installed_root = ""
        # 优先复用 action cache 中已经解压好的 NDK，避免每次 CI 都重新下载。
        for cached in (os.path.join(os.path.expanduser("~/.cache/angle-ndk"), pinned),
                       os.path.join(sdk_root, "ndk", pinned)):
            if os.path.isfile(os.path.join(cached, "source.properties")):
                installed_root = cached
                break
        if not installed_root and sdkmanager:
            log("[ndk] 使用 sdkmanager 安装 ndk;%s" % pinned)
            try:
                subprocess.run([sdkmanager, "--sdk_root=%s" % sdk_root, "--channel=1",
                                "--install", "ndk;%s" % pinned],
                               input="y\n" * 20, text=True,
                               stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=1800)
            except Exception:
                pass
            cand = os.path.join(sdk_root, "ndk", pinned)
            if os.path.isfile(os.path.join(cand, "source.properties")):
                installed_root = cand

        if not installed_root:
            major = pinned.split(".")[0]
            dl_dir = os.path.expanduser("~/.cache/angle-ndk")
            os.makedirs(dl_dir, exist_ok=True)
            dl_urls = []
            override = os.environ.get("ANGLE_NDK_DOWNLOAD_URL", "")
            if override:
                dl_urls.append(override)
            else:
                repo_base = "https://dl.google.com/android/repository"
                mirror_base = "https://googledownloads.cn/android/repository"
                manifest = _http_get(repo_base + "/repository2-3.xml") or \
                    _http_get(mirror_base + "/repository2-3.xml")
                archive_name = ""
                if manifest:
                    host_arch = "aarch64" if os.uname().machine == "aarch64" else "x64"
                    archive_name = _parse_ndk_archive(manifest, "ndk;" + pinned, host_arch)
                if archive_name:
                    dl_urls.append(repo_base + "/" + archive_name)
                    dl_urls.append(mirror_base + "/" + archive_name)
                dl_urls.append(repo_base + "/android-ndk-r%s-linux.zip" % major)
                dl_urls.append(mirror_base + "/android-ndk-r%s-linux.zip" % major)
            zip_file = ""
            dl_ok = False
            for dl_url in dl_urls:
                zip_file = os.path.join(dl_dir, os.path.basename(dl_url))
                log("[ndk] 回退下载: %s" % dl_url)
                try:
                    os.remove(zip_file)
                except OSError:
                    pass
                if _http_download(dl_url, zip_file):
                    dl_ok = True
                    break
            if dl_ok and zip_file and os.path.isfile(zip_file):
                extract_dir = os.path.join(dl_dir, "extract")
                shutil.rmtree(extract_dir, ignore_errors=True)
                os.makedirs(extract_dir, exist_ok=True)
                try:
                    with zipfile.ZipFile(zip_file) as zf:
                        zf.extractall(extract_dir)
                except Exception:
                    pass
                extracted = ""
                for name in sorted(os.listdir(extract_dir)):
                    d = os.path.join(extract_dir, name)
                    if os.path.isdir(d):
                        extracted = d
                        break
                if extracted and os.path.isfile(os.path.join(extracted, "source.properties")):
                    installed_root = os.path.join(dl_dir, pinned)
                    shutil.rmtree(installed_root, ignore_errors=True)
                    shutil.move(extracted, installed_root)
            else:
                log("[gen_cmake] [warn] NDK 下载失败", err=True)

        if installed_root:
            got_ver = _ndk_version(installed_root)
            best_root, best_ver = installed_root, got_ver
            if got_ver != pinned:
                log("[gen_cmake] [warn] 获取到的 NDK 版本为 %s，DEPS 指定为 %s" % (got_ver, pinned), err=True)
        else:
            log("[gen_cmake] [warn] 无法获取 NDK %s，继续使用当前 NDK (%s)" % (pinned, best_root or "无"), err=True)

    if best_root:
        os.environ["ANGLE_NDK_ROOT"] = best_root
        genv = os.environ.get("GITHUB_ENV", "")
        if genv:
            try:
                with open(genv, "a", encoding="utf-8") as fh:
                    fh.write("ANGLE_NDK_ROOT=%s\n" % best_root)
            except OSError:
                pass
        log("[ndk] 使用 NDK: %s (Revision %s, DEPS %s)" % (best_root, best_ver, pinned))


def _parse_ndk_archive(manifest, pkg, arch):
    """从 SDK repository 清单解析指定 NDK 包在当前平台的归档名。"""
    found = ""
    any_linux = ""
    in_pkg = False
    in_arch = False
    url = os_ = harch = ""
    for line in manifest.splitlines():
        if '<remotePackage path="%s">' % pkg in line:
            in_pkg = True
            continue
        if not in_pkg:
            continue
        if "</remotePackage>" in line:
            in_pkg = False
            in_arch = False
            continue
        if "<archive>" in line:
            in_arch = True
            url = os_ = harch = ""
            continue
        if "</archive>" in line:
            if in_arch and os_ == "linux" and url:
                if harch == arch:
                    return url
                if not any_linux:
                    any_linux = url
            in_arch = False
            continue
        if in_arch:
            m = re.search(r"<url>(.*?)</url>", line)
            if m:
                url = m.group(1)
            m = re.search(r"<host-os>(.*?)</host-os>", line)
            if m:
                os_ = m.group(1)
            m = re.search(r"<host-arch>(.*?)</host-arch>", line)
            if m:
                harch = m.group(1)
    return found or any_linux


# ============================================================
# 7. 编译/链接参数
# ============================================================

def add_flags():
    global CFLAGS, CXXFLAGS, LDFLAGS, COMPILE_OPTS
    CFLAGS = list(plist("angle_extra_cflags"))
    CXXFLAGS = list(plist("angle_extra_cflags_cc"))
    LDFLAGS = list(plist("angle_extra_ldflags"))
    COMPILE_OPTS = CFLAGS + CXXFLAGS

    # 合并 "-mllvm <arg>" 为 "-mllvm=<arg>"，避免 CMake 去重破坏参数
    merged = []
    i = 0
    n = len(COMPILE_OPTS)
    while i < n:
        o = COMPILE_OPTS[i]
        if o == "-mllvm" and i + 1 < n:
            merged.append("-mllvm=" + COMPILE_OPTS[i + 1])
            i += 2
        else:
            merged.append(o)
            i += 1
    # 去重，避免 cflags / cflags_cc 重复叠加同一选项。
    dedup = []
    seen = set()
    for o in merged:
        if o not in seen:
            seen.add(o)
            dedup.append(o)
    COMPILE_OPTS = dedup

    # 对齐 GN/Chromium 默认编译参数（build/config/compiler/BUILD.gn）。
    gn_default_cflags = [
        "-fno-delete-null-pointer-checks",
        "-fno-strict-overflow",
        "-fno-ident",
        "-fno-math-errno",
        "-fno-strict-aliasing",
        "-fstack-protector",
        "-fmerge-all-constants",
        "-ffp-contract=off",
        "-fcomplete-member-pointers",
        "-fno-short-enums",
        "-ffile-compilation-dir=.",
        "-fno-unique-section-names",
        "-Wno-invalid-offsetof",
        "-Wenum-compare-conditional",
        "-Wno-nullability-completeness",
        "-Wno-trigraphs",
        "-gsimple-template-names",
    ]
    # 相对 vtable 会改变 C++ ABI，只有应用代码与 libc++ 使用同一套编译选项时才安全。
    # 对齐 Chromium GN：仅在 Android arm64/x86_64 且使用 bundled libc++ 时启用，
    # 避免与 iOS/Linux 的系统 libc++ 发生 ABI 不匹配。
    if (
        PLATFORM == "android"
        and ARCH in ("arm64", "x86_64")
        and EN_LIBCXX_UNSTABLE == 1
    ):
        gn_default_cflags.append("-fexperimental-relative-c++-abi-vtables")
    # 调试/诊断向参数只在 debug/fastdebug 保留，release 不启用：
    # 栈变量 pattern 初始化、保留帧指针、未定义行为 trap 以及调试变量保留都会
    # 带来额外的运行时/代码生成开销，不应进入发布构建。
    if MODE in ("debug", "fastdebug"):
        gn_default_cflags += [
            "-mllvm=-instcombine-lower-dbg-declare=0",
            "-mllvm=-split-threshold-for-reg-with-hint=0",
            "-ftrivial-auto-var-init=pattern",
            "-fno-omit-frame-pointer",
            "-fsanitize=return",
            "-fsanitize-trap=return",
            "-fsanitize=unreachable",
            "-fsanitize-trap=unreachable",
        ]
    if PLATFORM == "android" and ARCH in ("arm64", "arm64e"):
        gn_default_cflags.append("-mbranch-protection=standard")
    if ARCH in ("arm64", "arm64e"):
        gn_default_cflags.append("-mno-outline")
    # 对齐旧 GN out/Android-arm64/args.gn 的 cflags_cc：ARMv8.2 + LSE/dotprod/fp16、
    # 帧指针、内部调用/虚调用优化与向量化。
    if PLATFORM == "android" and ARCH == "arm64" and MODE == "release":
        gn_default_cflags += [
            "-march=armv8-a+simd+crc+fp16+dotprod+lse",
            "-fomit-frame-pointer",
            "-fno-semantic-interposition",
            "-ftree-vectorize",
            "-fvectorize",
            "-fslp-vectorize",
            "-fwhole-program-vtables",
        ]
    if pbool("exclude_unwind_tables", False):
        gn_default_cflags += ["-fno-unwind-tables", "-fno-asynchronous-unwind-tables"]
    if MODE == "release":
        gn_default_cflags.append("-g0")
    COMPILE_OPTS += [o for o in gn_default_cflags if o not in seen]

    filtered = []
    for o in LDFLAGS:
        if PLATFORM == "ios":
            if o.startswith("-fuse-ld=") or o.startswith("-Wl,--"):
                continue
        elif PLATFORM == "linux" and not shutil.which("ld.lld"):
            if o in ("-fuse-ld=lld", "-flto=thin") or o.startswith("-Wl,--lto"):
                continue
        filtered.append(o)
    LDFLAGS = filtered

    # Chromium 自带 libc++ 的编译参数
    if EN_LIBCXX_UNSTABLE == 1:
        COMPILE_OPTS += [
            "-nostdinc++",
            "-isystem${ANGLE_ROOT}/third_party/libc++/src/include",
            "-isystem${ANGLE_ROOT}/third_party/libc++abi/src/include",
            "-I${ANGLE_ROOT}/buildtools/third_party/libc++",
        ]
        LDFLAGS.append("-nostdlib++")
        if PLATFORM == "android":
            LDFLAGS.append("--unwindlib=none")


# ============================================================
# 8. 生成 CMakeLists.txt
# ============================================================

def cmake_quote(s):
    s = s.replace("\\", "\\\\").replace('"', '\\"')
    return '"%s"' % s


def gen_cmake(argv):
    parse_args(argv)
    read_dir_structure()
    ensure_android_ndk()
    read_properties()
    init_backends()
    fetch_deps()
    fetch_perf_tracker_deps()
    finalize_libcxx()
    read_gni_lists()
    collect_sources()
    # 代理与 dlopen 加载器始终编译，是否生效由 CMake option PERF_TRACK / 宏决定。
    ANGLE_SOURCES.append("src/common/perf_tracker_proxy.cpp")
    GLESV2_SOURCES.append("src/libGLESv2/perf_tracker_loader.cpp")
    add_flags()

    linux_x11_sources = []
    linux_wayland_sources = []
    if PLATFORM == "linux":
        linux_core_sources = []
        for src in ANGLE_SOURCES:
            if src.startswith((
                    "src/libANGLE/renderer/vulkan/linux/xcb/",
                    "src/libANGLE/renderer/gl/glx/")):
                linux_x11_sources.append(src)
            elif src.startswith("src/libANGLE/renderer/vulkan/linux/wayland/"):
                linux_wayland_sources.append(src)
            else:
                linux_core_sources.append(src)
        ANGLE_SOURCES[:] = linux_core_sources

    defines = [
        "ANGLE_STATIC=0",
        'ANGLE_EGL_LIBRARY_NAME="libEGL%s"' % ANGLE_LIBS_SUFFIX,
        'ANGLE_GLESV2_LIBRARY_NAME="libGLESv2%s"' % ANGLE_LIBS_SUFFIX,
        'ANGLE_VULKAN_SECONDARIES_EGL_LIBRARY_NAME="libEGL_vulkan_secondaries%s"' % ANGLE_LIBS_SUFFIX,
        'ANGLE_VULKAN_SECONDARIES_GLESV2_LIBRARY_NAME="libGLESv2_vulkan_secondaries%s"' % ANGLE_LIBS_SUFFIX,
        "USE_ANGLE=1",
        "ANGLE_VULKAN_ENABLED=%d" % boolv(EN_VULKAN),
        "ANGLE_HAS_FRAME_CAPTURE=%d" % boolv(FRAME_CAPTURE),
        "ANGLE_CAPTURE_ENABLED=%d" % boolv(FRAME_CAPTURE),
        "TYPEDEF_OGL_EGLIMAGE_H_", "ANGLE_SOUND=0", "ANGLE_EVENT_TRACKING=0",
        "ANGLE_FEATURE_WEBGL=0", "ANGLE_FEATURE_WEBGL2=0", "ANGLE_FEATURE_WEBGL_COMPATIBILITY=0",
        "ANGLE_FEATURE_WEBGPU=0", "ANGLE_FEATURE_CL=%d" % boolv(EN_CL),
        "ANGLE_FEATURE_OPENCL=%d" % boolv(EN_CL),
        "ANGLE_FEATURE_PROGRAM_CACHE=0", "ANGLE_FEATURE_GL_ANGLE_robustness=0",
        "GL_ANGLE_no_alias_multitexture=1",
    ]
    if pbool("angle_assert_always_on", False) or MODE in ("debug", "fastdebug"):
        defines.append("ANGLE_ENABLE_ASSERTS=1")
    if pbool("is_debug", False):
        defines.append("ANGLE_GENERATE_SHADER_DEBUG_INFO")
    if EN_VULKAN == 1:
        defines.append("ANGLE_ENABLE_VULKAN")
    # GN angle_shared_libvulkan 默认在所有当前支持的平台（Android/Linux/iOS）开启：
    # 通过 volk 动态加载 Vulkan 入口，必须与 angle_volk 静态库成对使用。
    if NEED_VULKAN_DEPS == 1:
        defines.append("ANGLE_SHARED_LIBVULKAN=1")
    if EN_GL == 1:
        # GN 的 GL 后端宏是 ANGLE_ENABLE_OPENGL（不是 ANGLE_ENABLE_GL）。
        defines.append("ANGLE_ENABLE_OPENGL")
        if pbool("angle_enable_gl_desktop_backend", PLATFORM not in ("android", "ios")):
            defines.append("ANGLE_ENABLE_GL_DESKTOP_BACKEND")
        if pbool("angle_use_gbm", False):
            defines.append("ANGLE_USE_GBM")
    if EN_GLSL == 1:
        defines.append("ANGLE_ENABLE_GLSL")
    if EN_ESSL == 1:
        defines.append("ANGLE_ENABLE_ESSL")
    if pbool("angle_enable_null", False):
        defines.append("ANGLE_ENABLE_NULL")
    if EN_METAL == 1:
        defines.append("ANGLE_ENABLE_METAL")
    if EN_MSL == 1:
        defines.append("ANGLE_ENABLE_MSL")
    if EN_VULKAN == 1:
        if pbool("angle_enable_swiftshader", False):
            defines.append("ANGLE_ENABLE_SWIFTSHADER")
        if pbool("angle_enable_lavapipe", False):
            defines.append("ANGLE_ENABLE_LAVAPIPE")
        defines.append("ANGLE_VULKAN_API_PERF_COUNTERS_MODE=%s" %
                       prop("angle_vulkan_api_perf_counters_mode", "0"))
        # GN src/libANGLE/renderer/vulkan/BUILD.gn 默认开启自定义 secondary
        # command buffer；args.gn 可覆盖。
        custom_vk_cmd_buffers = pbool("angle_enable_custom_vulkan_cmd_buffers", True)
        if pbool("angle_enable_custom_vulkan_outside_render_pass_cmd_buffers",
                 custom_vk_cmd_buffers):
            defines.append("ANGLE_USE_CUSTOM_VULKAN_OUTSIDE_RENDER_PASS_CMD_BUFFERS=1")
        if pbool("angle_enable_custom_vulkan_render_pass_cmd_buffers",
                 custom_vk_cmd_buffers):
            defines.append("ANGLE_USE_CUSTOM_VULKAN_RENDER_PASS_CMD_BUFFERS=1")
        # GN vulkan/BUILD.gn declare_args 默认 true，args.gn 可显式关闭。
        if pbool("angle_enable_crc_for_pipeline_cache", True):
            defines.append("ANGLE_ENABLE_CRC_FOR_PIPELINE_CACHE")
    # GN internal_config 的 Vulkan display 选择，基于 args.gn 并回退到 GN 默认值。
    use_vulkan_null_display = pbool("angle_use_vulkan_null_display", False)
    use_vulkan_display = pbool("angle_use_vulkan_display", PLATFORM == "linux")
    if use_vulkan_null_display:
        defines.append("ANGLE_USE_VULKAN_NULL_DISPLAY")
    elif use_vulkan_display:
        defines.append("ANGLE_USE_VULKAN_DISPLAY")
        vk_display_mode = prop("angle_vulkan_display_mode", "simple")
        if vk_display_mode == "simple":
            defines.append("ANGLE_VULKAN_DISPLAY_MODE_SIMPLE")
        elif vk_display_mode == "headless":
            defines.append("ANGLE_VULKAN_DISPLAY_MODE_HEADLESS")
        elif vk_display_mode == "offscreen":
            defines.append("ANGLE_VULKAN_DISPLAY_MODE_OFFSCREEN")
    # GN internal_config: 上下文锁 / 全局锁 / 平台宏。
    share_context_lock = pbool("angle_enable_share_context_lock", True) and not pbool("build_with_chromium", False)
    force_context_check = pbool("angle_force_context_check_every_call", False)
    global_mutex_recursion = PLATFORM == "android" and EN_VULKAN == 1 and not pbool("build_with_chromium", False)
    if share_context_lock:
        defines.append("ANGLE_ENABLE_SHARE_CONTEXT_LOCK=1")
    if global_mutex_recursion:
        defines.append("ANGLE_ENABLE_GLOBAL_MUTEX_RECURSION=1")
    if PLATFORM == "android" and not pbool("build_with_chromium", False):
        defines.append("ANGLE_ENABLE_GLOBAL_MUTEX_LOAD_TIME_ALLOCATE=1")
    if share_context_lock and not force_context_check:
        defines.append("ANGLE_ENABLE_CONTEXT_MUTEX=1")
    if global_mutex_recursion:
        defines.append("ANGLE_ENABLE_CONTEXT_MUTEX_RECURSION=1")
    if force_context_check:
        defines.append("ANGLE_FORCE_CONTEXT_CHECK_EVERY_CALL=1")
    if pbool("angle_expose_non_conformant_extensions_and_versions", False):
        defines.append("ANGLE_EXPOSE_NON_CONFORMANT_EXTENSIONS_AND_VERSIONS")
    if pbool("angle_enable_trace", False):
        defines.append("ANGLE_ENABLE_DEBUG_TRACE=1")
    if pbool("angle_enable_trace_android_logcat", False):
        defines.append("ANGLE_ENABLE_TRACE_ANDROID_LOGCAT=1")
    if pbool("angle_enable_trace_events", False):
        defines.append("ANGLE_ENABLE_TRACE_EVENTS=1")
    if pbool("angle_enable_perf_counter_output", False):
        defines.append("ANGLE_ENABLE_PERF_COUNTER_OUTPUT=1")
    if EN_CL == 1:
        defines.append("ANGLE_ENABLE_CL")
    if EN_EXPLICIT_CONTEXT == 1:
        defines.append("ANGLE_ENABLE_EXPLICIT_CONTEXT=1")
    # GN/Chromium 工具链与第三方依赖通用宏。
    defines += [
        "__STDC_CONSTANT_MACROS",
        "__STDC_FORMAT_MACROS",
        "_GNU_SOURCE",
        "NVALGRIND",
        "DYNAMIC_ANNOTATIONS_ENABLED=0",
    ]
    # Android NDK 工具链（r30=2 / CI 的 r31=3）会统一注入 _FORTIFY_SOURCE；
    # 再传 =2 会与工具链值冲突产生大量 -Wmacro-redefined 警告。
    if PLATFORM != "android":
        defines.append("_FORTIFY_SOURCE=2")
    if FRAME_CAPTURE == 1:
        defines.append("ANGLE_HAS_RAPIDJSON=1")
    if pbool("dcheck_always_on", False):
        defines.append("DCHECK_ALWAYS_ON=1")
    if pbool("angle_enable_vulkan_validation_layers", False):
        defines.append("ANGLE_ENABLE_VULKAN_VALIDATION_LAYERS")
        defines.append("ANGLE_ENABLE_VULKAN_VALIDATION_LAYERS_BY_DEFAULT")
    if pbool("angle_enable_vulkan_api_dump_layer", False):
        defines.append("ANGLE_ENABLE_VULKAN_API_DUMP_LAYER")
    if pbool("angle_always_log_info", False):
        defines.append("ANGLE_ALWAYS_LOG_INFO")
    if pbool("angle_always_log_gles_errors", False):
        defines.append("ANGLE_ALWAYS_LOG_GLES_ERRORS")
    if pbool("angle_dump_pipeline_cache_graph", False):
        defines.append("ANGLE_DUMP_PIPELINE_CACHE_GRAPH=1")
    if pbool("angle_log_pipeline_creation_duration", False):
        defines.append("ANGLE_LOG_PIPELINE_CREATION_DURATION_STATS=1")
    if pbool("angle_log_perf_counters", False):
        defines.append("ANGLE_LOG_PERF_COUNTERS=1")
    if pbool("angle_enable_memory_alloc_logging", False):
        defines.append("ANGLE_ENABLE_MEMORY_ALLOC_LOGGING=1")
    if pbool("angle_enable_vulkan_system_info", False):
        defines.append("ANGLE_USE_VULKAN_SYSTEM_INFO")
    if pbool("angle_enable_annotator_run_time_checks", False):
        defines.append("ANGLE_ENABLE_ANNOTATOR_RUN_TIME_CHECKS")
    if pbool("angle_assert_always_on", False):
        defines.append("ANGLE_ASSERT_ALWAYS_ON")
    if pbool("is_debug", False):
        defines.append("ANGLE_ENABLE_DEBUG_ANNOTATIONS")
    if pbool("angle_debug_layers_enabled",
             pbool("is_debug", False) or pbool("angle_assert_always_on", False)):
        defines.append("ANGLE_DEBUG_LAYERS_ENABLED")
    standalone = pbool("angle_standalone", not pbool("build_with_chromium", False))
    if standalone or pbool("build_with_chromium", False):
        defines.append("ANGLE_OUTSIDE_WEBKIT")
    if pbool("angle_trace_events_ignore_timestamp",
             PLATFORM == "android" and standalone):
        defines.append("ANGLE_TRACE_EVENTS_IGNORE_TIMESTAMP")
    if pbool("angle_use_crypto_hasher", pbool("build_with_chromium", False)):
        defines.append("ANGLE_USE_CRYPTO_HASHER=1")
    if pbool("angle_enable_abseil", False):
        defines.append("ANGLE_USE_ABSEIL")
    if pbool("angle_use_partition_alloc", False):
        defines.append("ANGLE_USE_PARTITION_ALLOC")
    if pbool("angle_delegate_workers", pbool("build_with_chromium", False)):
        defines.append("ANGLE_DELEGATE_WORKERS=1")
    if pbool("use_fuzzing_engine", False):
        defines.append("ANGLE_DISABLE_POOL_ALLOC")
    if EN_CL == 1 and pbool("angle_enable_cl_passthrough", True):
        defines.append("ANGLE_ENABLE_CL_PASSTHROUGH")
    if PLATFORM == "android" and pbool("angle_use_android_tls_slot",
                                       not pbool("build_with_chromium", False)):
        defines.append("ANGLE_USE_ANDROID_TLS_SLOT=1")

    if PLATFORM == "android":
        defines += ["PLATFORM_ANDROID=1", "__ANDROID__=1", "ANDROID=1",
                    "__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__",
                    "HAVE_SYS_UIO_H",
                    "EGL_NO_X11",
                    "ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1",
                    "ANGLE_ENABLE_COMPRESSED_TEXTURE_STREAMING=1",
                    "_LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE",
                    "VK_USE_PLATFORM_ANDROID_KHR=1"]
        if ARCH in ("arm64", "arm64e"):
            defines.append("__aarch64__=1")
        elif ARCH == "arm32":
            defines += ["__arm__=1", "ARM_NEON=1"]
        elif ARCH == "x86":
            defines.append("__i386__=1")
        elif ARCH == "x86_64":
            defines.append("__x86_64__=1")
    elif PLATFORM == "linux":
        defines += ["PLATFORM_LINUX=1", "LINUX=1", "ANGLE_IS_LINUX",
                    "ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1"]
        # X11/XCB and Wayland defines are emitted conditionally by CMake detection below.
    elif PLATFORM == "ios":
        defines += ["PLATFORM_IOS=1", "TARGET_OS_IPHONE=1", "IOS=1",
                    "EGL_NO_X11",
                    "ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1",
                    "VK_USE_PLATFORM_METAL_EXT=1"]
        if ARCH == "arm64e":
            defines.append("ANGLE_USE_STD_THREAD_LOCAL=1")
    if ARCH in ("arm64", "arm64e"):
        defines.append("__ARM_NEON__=1")

    if EN_LIBCXX_UNSTABLE == 1:
        # 与 GN（build/config/c++/BUILD.gn）保持一致；GN 不依赖 llvm-libc。
        defines += [
            "_LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE",
            "_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS",
            "_LIBCXXABI_DISABLE_VISIBILITY_ANNOTATIONS",
            "_LIBCPP_INSTRUMENTED_WITH_ASAN=0",
        ]
        libcxx_rev = read_libcxx_revision()
        if libcxx_rev:
            defines.append("CR_LIBCXX_REVISION=%s" % libcxx_rev)
        clang_rev = read_clang_revision()
        if clang_rev:
            defines.append('CR_CLANG_REVISION="%s"' % clang_rev)
        if PLATFORM == "android":
            ndk_roll = read_android_ndk_version_roll()
            if ndk_roll:
                defines.append("ANDROID_NDK_VERSION_ROLL=%s" % ndk_roll)
        elif PLATFORM == "ios":
            xcode_build = detect_xcode_build()
            if xcode_build:
                defines.append("CR_XCODE_BUILD=%s" % xcode_build)
    if not pbool("is_debug", False):
        defines.append("NDEBUG")
    if not PLATFORM == "android":
        defines.append("ANGLE_PLATFORM_EXPORT=")
    DEFINES[:] = defines

    libs = []
    if PLATFORM == "android":
        libs = ["log", "nativewindow", "android", "z"]
    elif PLATFORM == "ios":
        if EN_METAL == 1 or EN_MSL == 1:
            libs += ["Metal", "MetalKit", "QuartzCore"]
        libs += ["CoreGraphics", "IOSurface", "Foundation", "CoreFoundation"]
    elif PLATFORM == "linux":
        libs = ["z", "pthread", "dl"]
    LIBS[:] = libs

    out_lines = []
    w = out_lines.append

    cxxstd = 23 if pbool("use_cxx23", False) else 20
    build_type = "Release" if MODE == "release" else "Debug"
    # 发布构建自动 strip 共享库；debug/fastdebug 默认保留调试符号。
    strip_release = pbool("enable_stripping", False) and pbool("strip_debug_info", False)
    libcxx_link_targets = ""

    w("# 自动生成，请勿手工修改。")
    w("# 生成器: scripts/gen_cmake.py")
    w("# 配置: platform=%s arch=%s mode=%s" % (PLATFORM, ARCH, MODE))
    w("")
    w("cmake_minimum_required(VERSION 3.16)")
    if EN_LIBCXX_UNSTABLE == 1:
        w("# ANGLE_USE_CUSTOM_LIBCXX=1")
        if PLATFORM == "android":
            w('set(ANDROID_STL none CACHE STRING "" FORCE)')
    if PLATFORM == "linux":
        w("# Linux 下 project() 的编译器自检也要使用 libc++，避免探测到 libstdc++")
        w('set(CMAKE_CXX_FLAGS_INIT "${CMAKE_CXX_FLAGS_INIT} -stdlib=libc++")')
    w("project(angle LANGUAGES C CXX)")
    w("")
    if PLATFORM == "linux":
        w("# Linux 构建仅支持 Clang/LLVM 工具链 + llvm libc++")
        w('if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR NOT CMAKE_C_COMPILER_ID MATCHES "Clang")')
        w('  message(FATAL_ERROR "Linux ANGLE 构建仅支持 Clang/LLVM + llvm libc++；'
          '请传入 -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++。")')
        w("endif()")
        if EN_LIBCXX_UNSTABLE != 1:
            w('add_compile_options("$<$<COMPILE_LANGUAGE:CXX>:-stdlib=libc++>")')
            w("add_link_options(-stdlib=libc++)")
            w("include(CheckCXXSourceCompiles)")
            w('set(CMAKE_REQUIRED_FLAGS "-stdlib=libc++")')
            w("check_cxx_source_compiles(")
            w('  "#include <version>\n#if !defined(_LIBCPP_VERSION)\n#error not libc++\n#endif\nint main(){return 0;}"')
            w("  ANGLE_LIBCXX_IN_USE)")
            w("if(NOT ANGLE_LIBCXX_IN_USE)")
            w('  message(FATAL_ERROR "需要 llvm libc++ (-stdlib=libc++)，请安装 libc++-dev / libc++abi-dev")')
            w("endif()")
    w("if(APPLE)")
    w("  enable_language(OBJC)")
    w("  enable_language(OBJCXX)")
    w("endif()")
    w("")
    w("find_package(Python3 COMPONENTS Interpreter REQUIRED)")
    w("set(PYTHON_EXE ${Python3_EXECUTABLE})")
    w("set(CMAKE_C_STANDARD 17)")
    w("set(CMAKE_CXX_STANDARD %d)" % cxxstd)
    w("set(CMAKE_CXX_STANDARD_REQUIRED ON)")
    w("set(CMAKE_POSITION_INDEPENDENT_CODE ON)")
    if LDFLAGS:
        w("# out/args.gn 的 angle_extra_ldflags 也应用于所有依赖/目标")
        w("add_link_options(" + " ".join(cmake_quote(x) for x in LDFLAGS) + ")")
    w("if(NOT CMAKE_BUILD_TYPE)")
    w("  set(CMAKE_BUILD_TYPE %s)" % build_type)
    w("endif()")
    w("")
    w("if(DEFINED ANGLE_SRC_DIR AND EXISTS \"${ANGLE_SRC_DIR}/src/common\")")
    w("  set(ANGLE_ROOT \"${ANGLE_SRC_DIR}\")")
    w("else()")
    w("  set(_angle_root \"\")")
    w("  foreach(_cand")
    w("      \"${CMAKE_CURRENT_LIST_DIR}/../angle\"")
    w("      \"${CMAKE_CURRENT_LIST_DIR}/../../angle\"")
    w("      \"${CMAKE_CURRENT_LIST_DIR}/../../../angle\"")
    w("      \"${CMAKE_CURRENT_LIST_DIR}/angle\")")
    w("    if(EXISTS \"${_cand}/src/common\")")
    w("      set(_angle_root \"${_cand}\")")
    w("      break()")
    w("    endif()")
    w("  endforeach()")
    w("  if(NOT _angle_root)")
    w("    set(_angle_root \"%s\")" % REPO_ROOT)
    w("  endif()")
    w("  set(ANGLE_ROOT \"${_angle_root}\")")
    w("endif()")
    w("if(NOT EXISTS \"${ANGLE_ROOT}/src/common\")")
    w("  message(FATAL_ERROR \"找不到 ANGLE 源码目录（尝试过 ${ANGLE_ROOT}），请用 -DANGLE_SRC_DIR=<path> 指定\")")
    w("endif()")
    w("option(PERF_TRACK \"Build libANGLE_perfTracker.so (perfetto + renderdoc, dlopen by libGLESv2)\" %s)" % ("ON" if PERF_TRACK == 1 else "OFF"))
    if PLATFORM == "linux":
        w("# src/libANGLE/features.h 会遮蔽 glibc <features.h>，仅作为 quoted include 搜索路径")
        w('add_compile_options("-iquote" "${ANGLE_ROOT}/src/libANGLE")')
    w("")
    w("set(ANGLE_GEN_DIR \"${CMAKE_CURRENT_BINARY_DIR}/gen\")")
    w("file(MAKE_DIRECTORY \"${ANGLE_GEN_DIR}\")")
    w("")
    w("set(ANGLE_VERSION_HEADER \"${ANGLE_GEN_DIR}/ANGLEShaderProgramVersion.h\")")
    w("set(ANGLE_COMMIT_HEADER \"${ANGLE_GEN_DIR}/angle_commit.h\")")
    w("set(ANGLE_PROGRAM_VERSION_RESP \"${ANGLE_GEN_DIR}/program_version.rsp\")")
    w("file(WRITE \"${ANGLE_PROGRAM_VERSION_RESP}\" \"\")")
    w("add_custom_command(")
    w("  OUTPUT \"${ANGLE_VERSION_HEADER}\"")
    w("  COMMAND ${PYTHON_EXE} \"${ANGLE_ROOT}/src/program_serialize_data_version.py\"")
    w("          \"${ANGLE_VERSION_HEADER}\" \"${ANGLE_PROGRAM_VERSION_RESP}\"")
    w("  DEPENDS \"${ANGLE_ROOT}/src/program_serialize_data_version.py\"")
    w("  COMMENT \"Generating ANGLEShaderProgramVersion.h\")")
    w("add_custom_command(")
    w("  OUTPUT \"${ANGLE_COMMIT_HEADER}\"")
    w("  COMMAND ${PYTHON_EXE} \"${ANGLE_ROOT}/src/commit_id.py\" gen \"${ANGLE_COMMIT_HEADER}\"")
    w("  WORKING_DIRECTORY \"${ANGLE_ROOT}\"")
    w("  COMMENT \"Generating angle_commit.h\")")
    w("add_custom_target(angle_generated_headers DEPENDS")
    w("  \"${ANGLE_VERSION_HEADER}\" \"${ANGLE_COMMIT_HEADER}\")")

    if EN_LIBCXX_UNSTABLE == 1:
        w("")
        w("# Chromium bundled libc++ (use_custom_libcxx + libcxx_abi_unstable)")
        w("include_directories(BEFORE SYSTEM")
        w("  \"${ANGLE_ROOT}/third_party/libc++/src/include\"")
        w("  \"${ANGLE_ROOT}/third_party/libc++abi/src/include\"")
        w("  \"${ANGLE_ROOT}/buildtools/third_party/libc++\")")
        w("add_compile_options(\"$<$<COMPILE_LANGUAGE:CXX>:-nostdinc++>\")")
        w("add_compile_definitions(")
        w("  _LIBCPP_HARDENING_MODE=_LIBCPP_HARDENING_MODE_NONE")
        w("  _LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS")
        w("  _LIBCXXABI_DISABLE_VISIBILITY_ANNOTATIONS")
        w("  _LIBCPP_INSTRUMENTED_WITH_ASAN=0)")
        if PLATFORM == "android":
            w("add_compile_definitions(_LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE)")
        w("")
        w("add_library(angle_libcxx STATIC")
        libcxx_src_root = os.path.join(REPO_ROOT, "third_party/libc++/src/src")
        libcxx_sources = [
            "algorithm", "any", "atomic", "barrier", "bind", "call_once", "charconv", "chrono",
            "condition_variable", "condition_variable_destructor", "debugging", "error_category",
            "exception", "filesystem/directory_iterator", "filesystem/filesystem_clock",
            "filesystem/filesystem_error", "filesystem/operations", "filesystem/path",
            "functional", "future", "hash", "ios", "ios.instantiations", "iostream", "locale",
            "memory", "mutex", "mutex_destructor", "new", "new_handler", "new_helpers", "optional",
            "random", "random_shuffle", "regex", "ryu/d2fixed", "ryu/d2s", "ryu/f2s",
            "shared_mutex", "stdexcept", "string", "strstream", "system_error", "thread",
            "typeinfo", "valarray", "variant", "vector", "verbose_abort",
        ]
        # 旧版 libc++（old_angle 分支）还没有 debugging.cpp，且其 CMake 源文件清单包含
        # expected/memory_resource/print/fstream/ostream/directory_entry。按实际源码适配。
        if not os.path.isfile(os.path.join(libcxx_src_root, "debugging.cpp")):
            libcxx_sources = [s for s in libcxx_sources if s != "debugging"]
            for src in (
                "expected", "memory_resource", "print", "fstream", "ostream",
                "filesystem/directory_entry",
            ):
                if src not in libcxx_sources:
                    libcxx_sources.append(src)
        elif PLATFORM == "linux":
            libcxx_sources.append("filesystem/directory_entry")
        for src in libcxx_sources:
            if os.path.isfile(os.path.join(libcxx_src_root, src + ".cpp")):
                w("  ${ANGLE_ROOT}/third_party/libc++/src/src/%s.cpp" % src)
            else:
                log("[gen_cmake] [warn] 跳过不存在的 libc++ 源文件: %s.cpp" % src, err=True)
        w(")")
        w("target_include_directories(angle_libcxx PRIVATE")
        w("  ${ANGLE_ROOT}/third_party/libc++/src/include")
        w("  ${ANGLE_ROOT}/third_party/libc++/src/src")
        w("  ${ANGLE_ROOT}/third_party/libc++abi/src/include")
        w("  ${ANGLE_ROOT}/third_party/llvm-libc/src")
        w("  ${ANGLE_ROOT}/buildtools/third_party/libc++)")
        w("target_compile_definitions(angle_libcxx PRIVATE")
        w("  _LIBCPP_BUILDING_LIBRARY")
        w("  LIBC_NAMESPACE=__llvm_libc_cr")
        if PLATFORM != "ios":
            w("  LIBCXX_BUILDING_LIBCXXABI")
            w('  "_LIBCPP_OVERRIDABLE_FUNC_VIS=__attribute__((__visibility__(\\"default\\")))"')
        w(")")
        w("target_compile_options(angle_libcxx PRIVATE -std=c++26 -fPIC -fstrict-aliasing")
        w("  -fexceptions -frtti -Wno-everything -Wno-pragma-clang-attribute -Wno-ignored-attributes)")
        if PLATFORM == "ios":
            w("target_compile_options(angle_libcxx PRIVATE -fvisibility-global-new-delete=force-hidden)")
        if PLATFORM != "ios":
            w("")
            w("add_library(angle_libcxxabi STATIC")
            for src in (
                "abort_message", "cxa_aux_runtime", "cxa_default_handlers", "cxa_exception",
                "cxa_exception_storage", "cxa_guard", "cxa_handlers", "cxa_personality",
                "cxa_thread_atexit", "cxa_vector", "cxa_virtual", "fallback_malloc",
                "private_typeinfo", "stdlib_exception", "stdlib_stdexcept", "stdlib_typeinfo",
            ):
                w("  ${ANGLE_ROOT}/third_party/libc++abi/src/src/%s.cpp" % src)
            if PLATFORM == "android":
                w("  ${ANGLE_ROOT}/buildtools/third_party/libc++abi/cxa_demangle_stub.cc")
            else:
                w("  ${ANGLE_ROOT}/third_party/libc++abi/src/src/cxa_demangle.cpp")
            w(")")
            w("target_include_directories(angle_libcxxabi PRIVATE")
            w("  ${ANGLE_ROOT}/third_party/libc++abi/src/include")
            w("  ${ANGLE_ROOT}/third_party/libc++/src/include")
            w("  ${ANGLE_ROOT}/third_party/libc++/src/src")
            w("  ${ANGLE_ROOT}/buildtools/third_party/libc++)")
            w("target_compile_definitions(angle_libcxxabi PRIVATE")
            w("  _LIBCPP_BUILDING_LIBRARY")
            w("  LIBCXXABI_SILENT_TERMINATE")
            w("  _LIBCXXABI_USE_FUTEX")
            if PLATFORM == "android":
                w("  HAVE___CXA_THREAD_ATEXIT_IMPL")
            w(")")
            w("target_compile_options(angle_libcxxabi PRIVATE -std=c++26 -fPIC -fstrict-aliasing")
            w("  -fexceptions -frtti -Wno-everything -Wno-pragma-clang-attribute -Wno-ignored-attributes)")
        if PLATFORM == "android":
            w("")
            w("enable_language(ASM)")
            w("add_library(angle_libunwind STATIC")
            for src in (
                "Unwind-EHABI.cpp", "libunwind.cpp", "Unwind-sjlj.c",
                "UnwindLevel1-gcc-ext.c", "UnwindLevel1.c",
                "UnwindRegistersRestore.S", "UnwindRegistersSave.S",
            ):
                w("  ${ANGLE_ROOT}/third_party/libunwind/src/src/%s" % src)
            w(")")
            w("target_include_directories(angle_libunwind PRIVATE")
            w("  ${ANGLE_ROOT}/third_party/libunwind/src/include")
            w("  ${ANGLE_ROOT}/third_party/libc++/src/include")
            w("  ${ANGLE_ROOT}/third_party/libc++/src/src")
            w("  ${ANGLE_ROOT}/buildtools/third_party/libc++)")
            w("target_compile_definitions(angle_libunwind PRIVATE")
            w("  _LIBUNWIND_IS_NATIVE_ONLY")
            w("  _LIBUNWIND_DISABLE_VISIBILITY_ANNOTATIONS)")
            w("target_compile_options(angle_libunwind PRIVATE -fPIC -fstrict-aliasing")
            w("  -funwind-tables -Wno-everything)")
        if PLATFORM == "ios":
            libcxx_link_targets = " angle_libcxx c++abi"
        elif PLATFORM == "android":
            libcxx_link_targets = " -Wl,--start-group angle_libcxx angle_libcxxabi angle_libunwind -Wl,--end-group"
        else:
            libcxx_link_targets = " -Wl,--start-group angle_libcxx angle_libcxxabi -Wl,--end-group"

    w("")
    w("add_library(angle_compression STATIC")
    w("  ${ANGLE_ROOT}/third_party/zlib/google/compression_utils_portable.cc)")
    w("target_include_directories(angle_compression PRIVATE")
    w("  ${ANGLE_ROOT}/third_party/zlib/google")
    w("  ${ANGLE_ROOT}/third_party/zlib)")
    w("target_compile_definitions(angle_compression PRIVATE")
    w("  _LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE)")
    w("target_compile_options(angle_compression PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics -Wno-everything)")
    w("")
    w("add_library(angle_zlib STATIC")
    zlib_srcs = ["adler32.c", "compress.c", "cpu_features.c", "crc32.c", "deflate.c",
                 "gzclose.c", "gzlib.c", "gzread.c", "gzwrite.c", "infback.c",
                 "inffast.c", "inflate.c", "inftrees.c", "trees.c", "uncompr.c", "zutil.c"]
    for idx, src in enumerate(zlib_srcs):
        suffix = ")" if idx == len(zlib_srcs) - 1 else ""
        w("  ${ANGLE_ROOT}/third_party/zlib/%s%s" % (src, suffix))
    w("target_include_directories(angle_zlib PRIVATE ${ANGLE_ROOT}/third_party/zlib)")
    w("target_compile_definitions(angle_zlib PRIVATE ZLIB_IMPLEMENTATION CPU_NO_SIMD)")

    if NEED_VULKAN_DEPS == 1:
        w("")
        w("add_library(angle_volk STATIC")
        # old ANGLE keeps volk at src/third_party/volk/volk.c; newer trees nest it under src/.
        volk_dir = "src/third_party/volk/src" if os.path.isdir(os.path.join(REPO_ROOT, "src/third_party/volk/src")) else "src/third_party/volk"
        w("  ${ANGLE_ROOT}/%s/volk.c)" % volk_dir)
        w("target_include_directories(angle_volk PRIVATE")
        w("  ${ANGLE_ROOT}/%s" % volk_dir)
        w("  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include)")
        if PLATFORM == "ios":
            w("target_compile_definitions(angle_volk PRIVATE VK_USE_PLATFORM_METAL_EXT=1)")
        elif PLATFORM == "android":
            w("target_compile_definitions(angle_volk PRIVATE VK_USE_PLATFORM_ANDROID_KHR=1)")
        w("")
        w("add_library(angle_vma STATIC")
        w("  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/src/VmaUsage.cpp)")
        w("target_include_directories(angle_vma PRIVATE")
        w("  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/include")
        w("  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/src")
        w("  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include)")
        w("")
        w("set(SPIRV_SKIP_TESTS ON CACHE BOOL \"\" FORCE)")
        w("set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL \"\" FORCE)")
        w("set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL \"\" FORCE)")
        w("set(SPIRV_WERROR OFF CACHE BOOL \"\" FORCE)")
        w("set(SPIRV_ALLOW_TIMERS OFF CACHE BOOL \"\" FORCE)")
        w("set(SKIP_SPIRV_TOOLS_INSTALL ON CACHE BOOL \"\" FORCE)")
        w("set(ENABLE_SPIRV_TOOLS_TESTS OFF CACHE BOOL \"\" FORCE)")
        w("set(TARGET_CPU \"$(TARGET_CPU)\" CACHE STRING \"\" FORCE)")
        w("if(NOT EXISTS ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers)")
        w("  file(CREATE_LINK ${ANGLE_ROOT}/third_party/spirv-headers/src")
        w("               ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers")
        w("               SYMBOLIC)")
        w("endif()")
        w("if(NOT EXISTS ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers/include/spirv/unified1)")
        w("  message(FATAL_ERROR \"spirv-headers 缺失，请先运行 python3 scripts/gen_cmake.py 拉取依赖\")")
        w("endif()")
        w("add_subdirectory(${ANGLE_ROOT}/third_party/spirv-tools/src")
        w("  ${CMAKE_BINARY_DIR}/spirv-tools EXCLUDE_FROM_ALL)")

    # 依赖库（libc++/zlib/compression/volk/vma/spirv-tools）也应用平台宏与
    # GN 默认编译参数；否则依赖库仍按 NDK 默认值编译，与 GN 产物不一致。
    dep_defines = [
        "__STDC_CONSTANT_MACROS",
        "__STDC_FORMAT_MACROS",
        "_GNU_SOURCE",
        "NVALGRIND",
        "DYNAMIC_ANNOTATIONS_ENABLED=0",
    ]
    if PLATFORM != "android":
        dep_defines.append("_FORTIFY_SOURCE=2")
    if PLATFORM == "android":
        dep_defines += [
            "ANDROID",
            "__ANDROID_UNAVAILABLE_SYMBOLS_ARE_WEAK__",
            "HAVE_SYS_UIO_H",
            "EGL_NO_X11",
        ]
    elif PLATFORM == "linux":
        dep_defines += ["ANGLE_IS_LINUX", "LINUX"]
    elif PLATFORM == "ios":
        dep_defines.append("EGL_NO_X11")
    if ARCH in ("arm64", "arm64e"):
        dep_defines.append("__ARM_NEON__=1")

    # 依赖库与 ANGLE 主体使用完全相同的 angle_extra_cflags / cflags_cc 参数
    # （含 out/args.gn 里的 -O3、-flto=thin、-mllvm、-D_FILE_OFFSET_BITS 等）。
    dep_targets = ["angle_compression", "angle_zlib"]
    if EN_LIBCXX_UNSTABLE == 1:
        dep_targets.append("angle_libcxx")
        if PLATFORM != "ios":
            dep_targets.append("angle_libcxxabi")
        if PLATFORM == "android":
            dep_targets.append("angle_libunwind")
    if NEED_VULKAN_DEPS == 1:
        dep_targets += ["angle_volk", "angle_vma"]
    w("")
    w("# 依赖库共用编译定义/参数")
    for tname in dep_targets:
        w("target_compile_definitions(%s PRIVATE" % tname)
        for d in dep_defines:
            w("  %s" % d)
        w(")")
        if COMPILE_OPTS:
            w("target_compile_options(%s PRIVATE" % tname)
            for o in COMPILE_OPTS:
                w("  %s" % cmake_quote(o))
            w("  -Wno-everything")
            w(")")
    if NEED_VULKAN_DEPS == 1:
        # SPIRV-Tools 在 BUILD_SHARED_LIBS=OFF 时把 SPIRV-Tools 设为 ALIAS，
        # ALIAS 目标不能调用 target_compile_definitions/options；只处理真实目标。
        w("foreach(_spirv_lib SPIRV-Tools-static)")
        w("  if(TARGET ${_spirv_lib})")
        w("    target_compile_definitions(${_spirv_lib} PRIVATE")
        # SPIRV-Tools 自己会传入 _FORTIFY_SOURCE=3，避免重复定义警告。
        for d in dep_defines:
            if d.startswith("_FORTIFY_SOURCE"):
                continue
            w("      %s" % d)
        w("    )")
        if COMPILE_OPTS:
            w("    target_compile_options(${_spirv_lib} PRIVATE")
            for o in COMPILE_OPTS:
                w("      %s" % cmake_quote(o))
            w("      -Wno-everything")
            w("    )")
        w("  endif()")
        w("endforeach()")

    w("")
    w("add_library(angle STATIC")
    for s in ANGLE_SOURCES:
        w("  ${ANGLE_ROOT}/%s" % s)
    w(")")
    w("")
    w("foreach(lib angle)")
    w("  target_include_directories(${lib} PRIVATE")
    for d in INCLUDE_DIRS:
        if PLATFORM == "linux" and d == "src/libANGLE":
            continue
        w("    ${ANGLE_ROOT}/%s" % d)
    w("  )")
    w("  target_compile_definitions(${lib} PRIVATE")
    for d in DEFINES:
        w("    %s" % d)
    w("    $<$<BOOL:${PERF_TRACK}>:ANGLE_ENABLE_PERF_TRACK=1>")
    if not any(d.startswith("ANGLE_ENABLE_PERF_COUNTER_OUTPUT") for d in DEFINES):
        w("    $<$<BOOL:${PERF_TRACK}>:ANGLE_ENABLE_PERF_COUNTER_OUTPUT=1>")
    w("  )")
    w("  target_compile_options(${lib} PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics")
    w("    -fvisibility=hidden -fvisibility-inlines-hidden")
    w("    -ffunction-sections -fdata-sections -Wno-everything -Wno-unused-function")
    if COMPILE_OPTS:
        w("  " + " ".join(cmake_quote(x) for x in COMPILE_OPTS))
    w("  )")
    w("endforeach()")
    w("target_compile_definitions(angle PRIVATE LIBANGLE_IMPLEMENTATION)")
    w("add_dependencies(angle angle_generated_headers)")
    w("target_include_directories(angle PRIVATE \"${ANGLE_GEN_DIR}\")")
    w("")
    w("target_include_directories(angle PRIVATE")
    w("  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include")
    w("  ${ANGLE_ROOT}/third_party/zlib/google")
    w("  ${ANGLE_ROOT}/third_party/zlib)")
    if NEED_VULKAN_DEPS == 1:
        w("target_include_directories(angle PRIVATE")
        w("  ${ANGLE_ROOT}/third_party/spirv-headers/src/include")
        w("  ${ANGLE_ROOT}/third_party/spirv-tools/src/include")
        w("  ${ANGLE_ROOT}/third_party/spirv-tools/src/source)")
    w("target_compile_definitions(angle PRIVATE")
    w("  ANGLE_VK_MOCK_ICD_JSON=\"/var/mobile/Media/VFL/gpu/VkICD_mock_icd.json\"")
    w("  ANGLE_VK_LAYERS_DIR=\"/var/mobile/Media/VFL/gpu\")")
    w("target_link_libraries(angle PRIVATE angle_compression)")
    if NEED_VULKAN_DEPS == 1:
        w("target_link_libraries(angle PUBLIC SPIRV-Tools SPIRV-Tools-static)")
    w("")
    w("add_library(angle_egl_shared SHARED")
    # 与 GN 的 libEGL_egl_loader 一致：libEGL 编译 EGL loader，运行时按
    # ANGLE_DISPATCH_LIBRARY 加载 libGLESv2，不能直接链接 libGLESv2。
    egl_shared_srcs = [
        "src/libEGL/libEGL_autogen.cpp",
        "src/libEGL/egl_loader_autogen.cpp",
    ]
    for idx, s in enumerate(egl_shared_srcs):
        suffix = ")" if idx == len(egl_shared_srcs) - 1 else ""
        w("  ${ANGLE_ROOT}/%s%s" % (s, suffix))
    w("add_library(angle_glesv2_shared SHARED")
    for idx, s in enumerate(GLESV2_SOURCES):
        suffix = ")" if idx == len(GLESV2_SOURCES) - 1 else ""
        w("  ${ANGLE_ROOT}/%s%s" % (s, suffix))
    w("target_link_libraries(angle_egl_shared PRIVATE angle)")
    w("target_link_libraries(angle_glesv2_shared PRIVATE angle)")
    w("foreach(lib angle_egl_shared angle_glesv2_shared)")
    w("  target_include_directories(${lib} PRIVATE")
    for d in INCLUDE_DIRS:
        if PLATFORM == "linux" and d == "src/libANGLE":
            continue
        w("    ${ANGLE_ROOT}/%s" % d)
    w("  )")
    w("  target_compile_definitions(${lib} PRIVATE")
    for d in DEFINES:
        w("    %s" % d)
    w("    $<$<BOOL:${PERF_TRACK}>:ANGLE_ENABLE_PERF_TRACK=1>")
    if not any(d.startswith("ANGLE_ENABLE_PERF_COUNTER_OUTPUT") for d in DEFINES):
        w("    $<$<BOOL:${PERF_TRACK}>:ANGLE_ENABLE_PERF_COUNTER_OUTPUT=1>")
    w("  )")
    w("  target_compile_options(${lib} PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics -Wno-everything")
    w("    -fvisibility=hidden -fvisibility-inlines-hidden")
    if COMPILE_OPTS:
        w("  " + " ".join(cmake_quote(x) for x in COMPILE_OPTS))
    w("  )")
    if PLATFORM == "ios":
        w('  target_link_options(${lib} PRIVATE "-Wl,-dead_strip")')
    else:
        w('  target_link_options(${lib} PRIVATE "-Wl,--gc-sections" "-Wl,--exclude-libs,ALL")')
    w("endforeach()")
    w('target_compile_definitions(angle_egl_shared PRIVATE LIBEGL_IMPLEMENTATION)')
    w('target_compile_definitions(angle_glesv2_shared PRIVATE LIBGLESV2_IMPLEMENTATION)')
    w('target_compile_definitions(angle_egl_shared PRIVATE ANGLE_USE_EGL_LOADER)')
    w('target_compile_definitions(angle_egl_shared PRIVATE ANGLE_DISPATCH_LIBRARY="libGLESv2%s")' % ANGLE_LIBS_SUFFIX)
    w("foreach(lib angle_egl_shared angle_glesv2_shared)")
    w("  target_compile_definitions(${lib} PRIVATE")
    w('    "ANGLE_EXPORT=__attribute__((visibility(\\"default\\")))"')
    w('    "EGLAPI=__attribute__((visibility(\\"default\\")))"')
    w('    "GL_APICALL=__attribute__((visibility(\\"default\\")))"')
    w('    "GL_API=__attribute__((visibility(\\"default\\")))"')
    # GN gl_prototypes：libEGL/libGLESv2 编译时启用 GL/EGL 原型声明。
    w('    "GL_GLES_PROTOTYPES=1"')
    w('    "EGL_EGL_PROTOTYPES=1"')
    w('    "GL_GLEXT_PROTOTYPES"')
    w('    "EGL_EGLEXT_PROTOTYPES"')
    w("  )")
    w("endforeach()")
    if PLATFORM == "linux":
        w("")
        w("# ---------------- Linux WSI（X11/XCB、Wayland）自动探测 ----------------")
        w('set(ANGLE_WSI_X11 "auto" CACHE STRING "X11/XCB WSI: auto|on|off")')
        w('set(ANGLE_WSI_WAYLAND "auto" CACHE STRING "Wayland WSI: auto|on|off")')
        w("find_package(X11 QUIET)")
        w("find_path(ANGLE_XCB_INCLUDE_DIR NAMES xcb/xcb.h)")
        w("find_library(ANGLE_XCB_LIBRARY NAMES xcb)")
        w("find_path(ANGLE_GLX_INCLUDE_DIR NAMES GL/glx.h)")
        w("set(ANGLE_HAVE_X11 FALSE)")
        w("if(X11_FOUND AND ANGLE_XCB_INCLUDE_DIR AND ANGLE_XCB_LIBRARY AND ANGLE_GLX_INCLUDE_DIR)")
        w("  set(ANGLE_HAVE_X11 TRUE)")
        w("endif()")
        w('if(ANGLE_WSI_X11 STREQUAL "off")')
        w("  set(ANGLE_HAVE_X11 FALSE)")
        w('elseif(ANGLE_WSI_X11 STREQUAL "on" AND NOT ANGLE_HAVE_X11)')
        w('  message(FATAL_ERROR "已要求启用 X11/XCB WSI，但缺少 X11/xcb/GL(glx) 开发包。")')
        w("endif()")
        w("find_path(ANGLE_WAYLAND_INCLUDE_DIR NAMES wayland-client.h)")
        w("find_library(ANGLE_WAYLAND_CLIENT_LIBRARY NAMES wayland-client)")
        w("find_library(ANGLE_WAYLAND_EGL_LIBRARY NAMES wayland-egl)")
        w("find_path(ANGLE_WAYLAND_EGL_BACKEND_INCLUDE_DIR NAMES wayland-egl-backend.h)")
        w("set(ANGLE_HAVE_WAYLAND FALSE)")
        w("if(ANGLE_WAYLAND_INCLUDE_DIR AND ANGLE_WAYLAND_CLIENT_LIBRARY AND ANGLE_WAYLAND_EGL_LIBRARY AND ANGLE_WAYLAND_EGL_BACKEND_INCLUDE_DIR)")
        w("  set(ANGLE_HAVE_WAYLAND TRUE)")
        w("endif()")
        w('if(ANGLE_WSI_WAYLAND STREQUAL "off")')
        w("  set(ANGLE_HAVE_WAYLAND FALSE)")
        w('elseif(ANGLE_WSI_WAYLAND STREQUAL "on" AND NOT ANGLE_HAVE_WAYLAND)')
        w('  message(FATAL_ERROR "已要求启用 Wayland WSI，但缺少 wayland-client/wayland-egl/wayland-egl-backend.h 开发包。")')
        w("endif()")
        w('message(STATUS "ANGLE Linux WSI: X11/XCB=${ANGLE_HAVE_X11} Wayland=${ANGLE_HAVE_WAYLAND}")')
        w("if(ANGLE_HAVE_X11)")
        w("  target_sources(angle PRIVATE")
        for src in linux_x11_sources:
            w("    ${ANGLE_ROOT}/%s" % src)
        w("  )")
        w("endif()")
        w("if(ANGLE_HAVE_WAYLAND)")
        w("  target_sources(angle PRIVATE")
        for src in linux_wayland_sources:
            w("    ${ANGLE_ROOT}/%s" % src)
        w("  )")
        w("endif()")
        w("foreach(lib angle angle_egl_shared angle_glesv2_shared)")
        w("  if(ANGLE_HAVE_X11)")
        w("    target_compile_definitions(${lib} PRIVATE ANGLE_USE_X11 VK_USE_PLATFORM_XCB_KHR)")
        w("    target_include_directories(${lib} PRIVATE ${X11_INCLUDE_DIR} ${ANGLE_XCB_INCLUDE_DIR} ${ANGLE_GLX_INCLUDE_DIR})")
        w("  else()")
        w("    target_compile_definitions(${lib} PRIVATE EGL_NO_X11)")
        w("  endif()")
        w("  if(ANGLE_HAVE_WAYLAND)")
        w("    target_compile_definitions(${lib} PRIVATE ANGLE_USE_WAYLAND VK_USE_PLATFORM_WAYLAND_KHR)")
        w("    target_include_directories(${lib} PRIVATE ${ANGLE_WAYLAND_INCLUDE_DIR} ${ANGLE_WAYLAND_EGL_BACKEND_INCLUDE_DIR})")
        w("  endif()")
        w("endforeach()")
        if NEED_VULKAN_DEPS == 1:
            w("if(TARGET angle_volk)")
            w("  if(ANGLE_HAVE_X11)")
            w("    target_compile_definitions(angle_volk PRIVATE VK_USE_PLATFORM_XCB_KHR)")
            w("  endif()")
            w("  if(ANGLE_HAVE_WAYLAND)")
            w("    target_compile_definitions(angle_volk PRIVATE VK_USE_PLATFORM_WAYLAND_KHR)")
            w("  endif()")
            w("endif()")
        w("foreach(lib angle_egl_shared angle_glesv2_shared)")
        w("  if(ANGLE_HAVE_X11)")
        w("    target_link_libraries(${lib} PRIVATE ${X11_LIBRARIES} ${ANGLE_XCB_LIBRARY})")
        w("  endif()")
        w("  if(ANGLE_HAVE_WAYLAND)")
        w("    target_link_libraries(${lib} PRIVATE ${ANGLE_WAYLAND_CLIENT_LIBRARY} ${ANGLE_WAYLAND_EGL_LIBRARY})")
        w("  endif()")
        w("endforeach()")
    for l in LIBS:
        if PLATFORM == "ios":
            w('target_link_libraries(angle_egl_shared PRIVATE "-framework %s")' % l)
            w('target_link_libraries(angle_glesv2_shared PRIVATE "-framework %s")' % l)
        else:
            w("target_link_libraries(angle_egl_shared PRIVATE %s)" % l)
            w("target_link_libraries(angle_glesv2_shared PRIVATE %s)" % l)
    vulkan_libs = " angle_volk angle_vma" if NEED_VULKAN_DEPS == 1 else ""
    w("foreach(lib angle_egl_shared angle_glesv2_shared)")
    w("  target_link_libraries(${lib} PRIVATE angle_zlib%s%s)" % (vulkan_libs, libcxx_link_targets))
    w("endforeach()")
    w("")
    w("if(PERF_TRACK)")
    w("  # PERF_TRACK: 仅在启用时尝试拉取 perfetto SDK / renderdoc header；")
    w("  # 缺失时自动退化为纯文本报告（仍输出到 ANGLE_PERF_REPORT）。")
    w("  set(ANGLE_PERFETTO_SDK_DIR \"${ANGLE_ROOT}/third_party/perfetto_sdk\")")
    w("  if(NOT EXISTS \"${ANGLE_PERFETTO_SDK_DIR}/perfetto.cc\" OR NOT EXISTS \"${ANGLE_PERFETTO_SDK_DIR}/perfetto.h\")")
    w("    file(MAKE_DIRECTORY \"${ANGLE_PERFETTO_SDK_DIR}\")")
    for name, url in PERFETTO_SDK_URLS.items():
        w("    if(NOT EXISTS \"${ANGLE_PERFETTO_SDK_DIR}/%s\")" % name)
        w("      file(DOWNLOAD \"%s\" \"${ANGLE_PERFETTO_SDK_DIR}/%s\" TLS_VERIFY ON STATUS _perfetto_dl)" % (url, name))
        w("      if(NOT _perfetto_dl MATCHES \"^0;\")")
        w("        message(WARNING \"无法下载 %s，将不启用 Perfetto trace（仍输出文本报告）\")" % name)
        w("      endif()")
        w("    endif()")
    w("  endif()")
    w("  set(ANGLE_HAVE_PERFETTO OFF)")
    w("  if(EXISTS \"${ANGLE_PERFETTO_SDK_DIR}/perfetto.cc\" AND EXISTS \"${ANGLE_PERFETTO_SDK_DIR}/perfetto.h\")")
    w("    set(ANGLE_HAVE_PERFETTO ON)")
    w("  endif()")
    w("  set(ANGLE_RENDERDOC_HEADER \"${ANGLE_ROOT}/third_party/renderdoc/src/renderdoc_app.h\")")
    w("  if(NOT EXISTS \"${ANGLE_RENDERDOC_HEADER}\")")
    w("    file(MAKE_DIRECTORY \"${ANGLE_ROOT}/third_party/renderdoc/src\")")
    w("    file(DOWNLOAD \"%s\" \"${ANGLE_RENDERDOC_HEADER}\" TLS_VERIFY ON STATUS _rd_dl)" % RENDERDOC_HEADER_URL)
    w("    if(NOT _rd_dl MATCHES \"^0;\")")
    w("      message(WARNING \"无法下载 renderdoc_app.h，将不启用 RenderDoc 捕获（仍输出文本报告）\")")
    w("    endif()")
    w("  endif()")
    w("  set(ANGLE_HAVE_RENDERDOC OFF)")
    w("  if(EXISTS \"${ANGLE_RENDERDOC_HEADER}\")")
    w("    set(ANGLE_HAVE_RENDERDOC ON)")
    w("  endif()")
    w("  add_library(angle_perf_tracker_shared SHARED \"${ANGLE_ROOT}/src/common/perf_tracker.cpp\")")
    w("  target_include_directories(angle_perf_tracker_shared PRIVATE")
    for d in INCLUDE_DIRS:
        if PLATFORM == "linux" and d == "src/libANGLE":
            continue
        w("    ${ANGLE_ROOT}/%s" % d)
    w("  )")
    w("  target_compile_definitions(angle_perf_tracker_shared PRIVATE")
    for d in DEFINES:
        w("    %s" % d)
    w("    ANGLE_ENABLE_PERF_TRACK=1")
    w("    ANGLE_ENABLE_PERF_COUNTER_OUTPUT=1")
    w("  )")
    w("  if(ANGLE_HAVE_PERFETTO)")
    w("    target_include_directories(angle_perf_tracker_shared PRIVATE \"${ANGLE_PERFETTO_SDK_DIR}\")")
    w("    target_compile_definitions(angle_perf_tracker_shared PRIVATE ANGLE_PERF_USE_PERFETTO=1)")
    w("    add_library(angle_perfetto STATIC \"${ANGLE_PERFETTO_SDK_DIR}/perfetto.cc\")")
    w("    target_include_directories(angle_perfetto PRIVATE \"${ANGLE_PERFETTO_SDK_DIR}\")")
    w("    target_compile_options(angle_perfetto PRIVATE -fPIC -Wno-everything -fno-rtti -fno-exceptions -fno-threadsafe-statics)")
    w("  endif()")
    w("  if(ANGLE_HAVE_RENDERDOC)")
    w("    target_include_directories(angle_perf_tracker_shared PRIVATE \"${ANGLE_ROOT}/third_party/renderdoc/src\")")
    w("    target_compile_definitions(angle_perf_tracker_shared PRIVATE ANGLE_PERF_USE_RENDERDOC=1)")
    w("  endif()")
    w("  target_compile_options(angle_perf_tracker_shared PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics -fPIC -Wno-everything -fvisibility=hidden -fvisibility-inlines-hidden)")
    if COMPILE_OPTS:
        w("  target_compile_options(angle_perf_tracker_shared PRIVATE " + " ".join(cmake_quote(x) for x in COMPILE_OPTS) + ")")
    platform_libs = ""
    if PLATFORM == "android":
        platform_libs = " dl log"
    elif PLATFORM == "linux":
        platform_libs = " dl pthread"
    w("  target_link_libraries(angle_perf_tracker_shared PRIVATE%s%s)" % (platform_libs, libcxx_link_targets))
    w("  if(TARGET angle_perfetto)")
    w("    target_link_libraries(angle_perf_tracker_shared PRIVATE angle_perfetto)")
    w("  endif()")
    w("  set_target_properties(angle_perf_tracker_shared PROPERTIES OUTPUT_NAME \"ANGLE_perfTracker\")")
    if strip_release:
        w("  if(CMAKE_STRIP)")
        w("    add_custom_command(TARGET angle_perf_tracker_shared POST_BUILD")
        w("      COMMAND \"${CMAKE_STRIP}\" --strip-debug \"$<TARGET_FILE:angle_perf_tracker_shared>\"")
        w("      COMMENT \"Stripping angle_perf_tracker_shared\" VERBATIM)")
        w("  endif()")
    w("endif()")
    w("")
    w('set_target_properties(angle_egl_shared PROPERTIES OUTPUT_NAME "EGL%s")' % ANGLE_LIBS_SUFFIX)
    w('set_target_properties(angle_glesv2_shared PROPERTIES OUTPUT_NAME "GLESv2%s")' % ANGLE_LIBS_SUFFIX)
    if strip_release:
        w("")
        w("# 发布构建自动 strip 共享库，减少产物体积")
        w("if(CMAKE_STRIP)")
        w("  foreach(lib angle_egl_shared angle_glesv2_shared)")
        w("    add_custom_command(TARGET ${lib} POST_BUILD")
        w("      COMMAND \"${CMAKE_STRIP}\" --strip-debug \"$<TARGET_FILE:${lib}>\"")
        w("      COMMENT \"Stripping ${lib}\"")
        w("      VERBATIM)")
        w("  endforeach()")
        w("endif()")

    out_dir = os.path.dirname(os.path.abspath(OUT))
    os.makedirs(out_dir, exist_ok=True)
    with open(OUT, "w", encoding="utf-8") as fh:
        fh.write("\n".join(out_lines) + "\n")

    log("[gen_cmake] 已生成: %s" % OUT)
    log("  platform=%s arch=%s mode=%s" % (PLATFORM, ARCH, MODE))
    log("  sources: %d  includes: %d  defines: %d" % (len(ANGLE_SOURCES), len(INCLUDE_DIRS), len(DEFINES)))
    log("  compile opts: %d  link opts: %d" % (len(COMPILE_OPTS), len(LDFLAGS)))


def main():
    os.chdir(REPO_ROOT)
    gen_cmake(sys.argv[1:])


if __name__ == "__main__":
    main()
