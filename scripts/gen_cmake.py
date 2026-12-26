#!/usr/bin/env python3
"""ANGLE CMakeLists.txt 生成器。

ANGLE 的构建定义写在 GN 里（BUILD.gn / *.gni）。本脚本不重新实现 GN，而是用
一个够用的 GN 子集解释器把「源文件清单 + 编译宏 + include 路径」抽出来，
然后生成等价的 CMakeLists.txt。

目标：
  * 只构建当前配置用得上的东西（后端可裁剪，不生成测试/samples/benchmark）；
  * 不依赖 gclient 与 chromium 的 build/ 配置；
  * 生成的 CMakeLists.txt 可直接用 NDK 的 clang 工具链编译。

用法：
    python3 scripts/gen_cmake.py --platform android --arch arm64 --mode release \
        --out /home/aaaapai/项目/angle/build/CMakeLists.txt
"""

import argparse
import os
import re
import shutil
import subprocess
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

# ---------------------------------------------------------------------------
# GN 表达式子集解释器
#
# 支持：字符串/列表字面量、变量引用、+ 拼接、if/else、import（忽略）、
#       foreach（跳过）、函数调用（内建白名单）。
# ---------------------------------------------------------------------------

_TOKEN_RE = re.compile(
    r"""
    (?P<string>"(?:[^"\\]|\\.)*")      # 双引号字符串
  | (?P<blockcomment>/\*.*?\*/)       # 块注释
  | (?P<comment>\#[^\n]*)             # 行注释
  | (?P<lparen>\()
  | (?P<rparen>\))
  | (?P<lbracket>\[)
  | (?P<rbracket>\])
  | (?P<lbrace>\{)
  | (?P<rbrace>\})
  | (?P<comma>,)
  | (?P<op>[+\-=!<>]+)
  | (?P<ident>[A-Za-z_][A-Za-z0-9_:.]*)
  | (?P<space>\s+)
""",
    re.VERBOSE | re.DOTALL,
)


class ArgsGn:
    """out/args.gn.in 经 scripts/gen_args.sh 合并后的属性。"""

    def __init__(self, values):
        self.values = values

    def get(self, key, default=None):
        return self.values.get(key, default)

    def bool(self, key, default=False):
        v = self.values.get(key, default)
        if isinstance(v, bool):
            return v
        if isinstance(v, str):
            return v.lower() in ("true", "1", "yes", "on")
        return bool(v)

    def list_of(self, key):
        v = self.values.get(key, [])
        if isinstance(v, list):
            return [str(x) for x in v]
        if isinstance(v, str) and v:
            return [v]
        return []


def _strip_gn_comment(line):
    out = []
    in_str = False
    esc = False
    for ch in line:
        if in_str:
            out.append(ch)
            if esc:
                esc = False
            elif ch == "\\":
                esc = True
            elif ch == '"':
                in_str = False
            continue
        if ch == '"':
            in_str = True
            out.append(ch)
        elif ch == '#':
            break
        else:
            out.append(ch)
    return "".join(out).rstrip()


def parse_args_gn(text):
    values = {}
    lines = text.splitlines()
    i = 0
    while i < len(lines):
        line = _strip_gn_comment(lines[i]).strip()
        i += 1
        if not line or "=" not in line:
            continue
        key, val = line.split("=", 1)
        key = key.strip()
        val = val.strip()
        if val.startswith("["):
            buf = val
            while "]" not in buf and i < len(lines):
                buf += "\n" + _strip_gn_comment(lines[i]).strip()
                i += 1
            end = buf.rfind("]")
            block = buf[:end + 1] if end >= 0 else buf
            items = []
            for m in re.finditer(r'"((?:[^"\\]|\\.)*)"', block):
                items.append(m.group(1).replace('\\"', '"').replace("\\\\", "\\"))
            values[key] = items
        elif val in ("true", "false"):
            values[key] = (val == "true")
        elif val.startswith('"') and val.endswith('"'):
            values[key] = val[1:-1]
        else:
            values[key] = val
    return values


def load_properties(platform, arch, mode):
    """调用 scripts/gen_args.sh 生成并读取 out/args.gn.in 合并后的属性。"""
    script = os.path.join(REPO_ROOT, "scripts", "gen_args.sh")
    out_name = f"_cmake_props_{platform}_{arch}_{mode}_{os.getpid()}"
    try:
        subprocess.run(["bash", script, platform, arch, mode, out_name],
                       cwd=REPO_ROOT, check=True, stdout=subprocess.DEVNULL)
        path = os.path.join(REPO_ROOT, "out", out_name, "args.gn")
        with open(path, encoding="utf-8") as fh:
            props = ArgsGn(parse_args_gn(fh.read()))
        return props
    finally:
        d = os.path.join(REPO_ROOT, "out", out_name)
        try:
            os.remove(os.path.join(d, "args.gn"))
            os.rmdir(d)
        except OSError:
            pass


def tokenize(text):
    tokens = []
    for m in _TOKEN_RE.finditer(text):
        kind = m.lastgroup
        if kind in ("comment", "blockcomment", "space"):
            continue
        tokens.append((kind, m.group()))
    return tokens


class GniParser:
    """解析单个 .gni / .gn 文件，抽取顶层变量赋值。"""

    def __init__(self, path):
        self.path = path
        with open(path, encoding="utf-8") as fh:
            self.text = fh.read()
        self.tokens = tokenize(self.text)
        self.pos = 0
        self.vars = {}

    # -- token helpers ------------------------------------------------------
    def peek(self, offset=0):
        idx = self.pos + offset
        return self.tokens[idx] if idx < len(self.tokens) else (None, None)

    def next(self):
        tok = self.peek()
        self.pos += 1
        return tok

    def expect(self, value):
        kind, tok = self.next()
        if tok != value:
            raise SyntaxError(f"{self.path}: 期望 {value!r}，实际 {tok!r}")

    # -- 解析 ---------------------------------------------------------------
    def parse(self):
        """扫描顶层 `name = expr` / `name += expr`，跳过其余语句。"""
        while self.pos < len(self.tokens):
            kind, tok = self.peek()
            if kind == "ident":
                name = tok
                nxt_kind, nxt = self.peek(1)
                if nxt in ("=", "+="):
                    self.next()
                    self.next()
                    try:
                        value = self.parse_expr()
                    except (SyntaxError, ValueError):
                        value = []
                    if nxt == "+=":
                        prev = self.vars.get(name, [])
                        if not isinstance(prev, list):
                            prev = []
                        self.vars[name] = prev + list(value or [])
                    else:
                        self.vars[name] = value
                    continue
            self.skip_statement()
        return self.vars

    def skip_statement(self):
        """跳过一个语句：直到下一个顶层 `ident =` / `ident {` 之前。"""
        while self.pos < len(self.tokens):
            kind, tok = self.peek()
            if kind == "ident":
                # if / else / foreach / while 等控制流关键字
                if tok in ("if", "else", "elif", "foreach", "while", "import",
                           "assert", "config", "declare_args", "template",
                           "group", "source_set", "action", "exec_script",
                           "not_needed", "set_defaults", "public", "print"):
                    nxt_kind, nxt = self.peek(1)
                    # 先看下一个 token：'(' 表示条件表达式，'{' 表示块
                    if nxt == "(":
                        self.next()          # 消费关键字
                        self.skip_parens()   # 消费 '(' 及其配对 ')'
                        if self.peek()[1] == "{":
                            self.skip_block()
                        continue
                    if nxt == "{":
                        self.next()
                        self.skip_block()
                        continue
                    self.next()
                    continue
                nxt_kind, nxt = self.peek(1)
                if nxt in ("=", "+="):
                    return
                if nxt == "{":
                    self.next()
                    self.skip_block()
                    continue
            self.next()

    def skip_parens(self):
        """跳过 '(' 及其配对 ')'（'(' 尚未消费）。"""
        kind, tok = self.peek()
        if tok != "(":
            return
        self.next()
        depth = 1
        while self.pos < len(self.tokens) and depth:
            kind, tok = self.next()
            if kind == "lparen":
                depth += 1
            elif kind == "rparen":
                depth -= 1

    def skip_block(self):
        """跳过 '{ ... }' 块（'{' 尚未消费）。"""
        kind, tok = self.peek()
        if tok != "{":
            return
        self.next()
        depth = 1
        while self.pos < len(self.tokens) and depth:
            kind, tok = self.next()
            if kind == "lbrace":
                depth += 1
            elif kind == "rbrace":
                depth -= 1

    def parse_expr(self):
        """解析一个 GN 表达式：字符串 / 列表 / 变量引用 / + 拼接。"""
        kind, tok = self.peek()
        if tok is None:
            return []
        if kind == "string":
            self.next()
            return tok[1:-1].replace("\\\"", '"').replace("\\\\", "\\")
        if kind == "lbracket":
            self.next()
            items = []
            while True:
                kind, tok = self.peek()
                if tok is None:
                    break
                if kind == "rbracket":
                    self.next()
                    break
                if kind == "comma":
                    self.next()
                    continue
                items.append(self.parse_expr())
            return items
        if kind == "ident":
            self.next()
            name = tok
            # 函数调用：跳过参数
            nxt_kind, nxt = self.peek()
            if nxt == "(":
                self.skip_call_args()
                return []
            # 变量引用（支持 a.b.c 形式）
            value = self.lookup(name)
            return value if value is not None else []
        if kind == "op":
            self.next()
            if tok == "+":
                left = self.parse_expr()
                right = self.parse_expr()
                return self.concat(left, right)
            if tok == "-":
                left = self.parse_expr()
                right = self.parse_expr()
                if isinstance(left, list) and isinstance(right, list):
                    return [x for x in left if x not in right]
                return []
            if tok == "!":
                self.parse_expr()
                return []
        if kind in ("lparen",):
            self.next()
            value = self.parse_expr()
            self.expect(")")
            return value
        self.next()
        return []

    def skip_call_args(self):
        self.expect("(")
        depth = 1
        while self.pos < len(self.tokens) and depth:
            kind, tok = self.next()
            if kind == "lparen":
                depth += 1
            elif kind == "rparen":
                depth -= 1

    @staticmethod
    def concat(left, right):
        if isinstance(left, str):
            left = [left]
        if isinstance(right, str):
            right = [right]
        if not isinstance(left, list):
            left = []
        if not isinstance(right, list):
            right = []
        return list(left) + list(right)

    def lookup(self, name):
        """变量引用：先查本文件，再查全局。"""
        if name in self.vars:
            return self.vars[name]
        return None


class GnContext:
    """跨文件共享的变量表。"""

    def __init__(self):
        self.vars = {}

    def load(self, path, extra_vars=None):
        parser = GniParser(path)
        # 预注入全局变量，让本文件的引用能解析
        parser.lookup = self._make_lookup(parser)
        if extra_vars:
            self.vars.update(extra_vars)
        result = parser.parse()
        self.vars.update(result)
        return result

    def _make_lookup(self, parser):
        outer = self

        def lookup(name):
            if name in parser.vars:
                return parser.vars[name]
            if name in outer.vars:
                return outer.vars[name]
            return None

        return lookup

    def get(self, name, default=None):
        return self.vars.get(name, default)

    def list_of(self, name):
        v = self.vars.get(name, [])
        if isinstance(v, str):
            return [v]
        if not isinstance(v, list):
            return []
        return [x for x in v if isinstance(x, str)]


# ---------------------------------------------------------------------------
# ANGLE 源文件收集
# ---------------------------------------------------------------------------


def collect_angle_sources(ctx, platform, arch, mode, enable_frame_capture=False,
                          enable_cl=False, props=None):
    """按当前平台/后端收集 ANGLE 需要的源文件。

    返回 dict: target -> list[str]（相对 REPO_ROOT 的路径）
    """
    targets = {}

    # 1) 核心：src/libGLESv2.gni 定义了 libangle_sources 等
    ctx.load(os.path.join(REPO_ROOT, "src/libGLESv2.gni"))
    # program serialize version 的输入清单（影响 shader cache 版本号）
    ctx.load(os.path.join(REPO_ROOT, "src/angle_program_serialize_data_version.gni"))
    program_version_inputs = ctx.list_of("angle_code_affecting_program_serialize")

    common = ctx.list_of("libangle_common_headers")
    includes = ctx.list_of("libangle_includes")
    sources = ctx.list_of("libangle_sources")
    headers = ctx.list_of("libangle_headers")
    common_sources = ctx.list_of("libangle_common_sources")
    common_shader_state = ctx.list_of("libangle_common_shader_state_sources")
    egl_sources = ctx.list_of("libegl_sources")
    glesv2_sources = ctx.list_of("libglesv2_sources")
    glesv2_entry = ctx.list_of("libglesv2_entry_point_sources")
    gpu_info = ctx.list_of("libangle_gpu_info_util_sources")
    image_util = ctx.list_of("libangle_image_util_sources")
    version_info = ctx.list_of("libangle_version_info_sources")

    def pbool(key, default):
        return props.bool(key, default) if props is not None else default

    enable_vulkan = pbool("angle_enable_vulkan", platform in ("android", "linux"))
    enable_metal = pbool("angle_enable_metal", platform == "ios")
    enable_msl = pbool("angle_enable_msl", platform == "ios")
    enable_gl = pbool("angle_enable_gl", platform != "ios")
    enable_glsl = pbool("angle_enable_glsl", True)
    enable_essl = pbool("angle_enable_essl", True)
    if enable_cl is False and props is not None:
        enable_cl = props.bool("angle_enable_cl", False)

    # 2) 后端：按 args.gn 属性选择（D3D11 不支持）
    vulkan_sources = []
    vulkan_headers = []
    metal_sources = []
    metal_headers = []
    gl_sources = []
    gl_headers = []
    if enable_vulkan:
        ctx.load(os.path.join(REPO_ROOT, "src/libANGLE/renderer/vulkan/BUILD.gn"))
        vulkan_sources = ctx.list_of("vulkan_backend_sources")
        vulkan_headers = ctx.list_of("vulkan_backend_headers")
    if enable_metal or enable_msl:
        ctx.load(os.path.join(REPO_ROOT, "src/libANGLE/renderer/metal/BUILD.gn"))
        metal_sources = ctx.list_of("metal_backend_sources")
        metal_headers = ctx.list_of("metal_backend_headers")
    if enable_gl:
        ctx.load(os.path.join(REPO_ROOT, "src/libANGLE/renderer/gl/BUILD.gn"))
        gl_sources = ctx.list_of("gl_backend_sources")
        gl_headers = ctx.list_of("gl_backend_headers")

    # 3) translator / compiler（ESSL -> SPIR-V）
    ctx.load(os.path.join(REPO_ROOT, "src/compiler.gni"))
    translator_sources = list(ctx.list_of("angle_translator_sources"))
    # GN 的 translator 目标由多个列表拼成（BUILD.gn 的 translator target）。
    # 按启用的后端补齐：essl / glsl / (apple) / spirv(vulkan) / msl(metal)。
    if enable_essl:
        translator_sources += ctx.list_of("angle_translator_essl_symbol_table_sources")
        translator_sources += ctx.list_of("angle_translator_essl_sources")
    if enable_glsl:
        translator_sources += ctx.list_of("angle_translator_glsl_sources")
    if platform in ("ios", "mac") and (enable_glsl or enable_msl):
        translator_sources += ctx.list_of("angle_translator_glsl_apple_sources")
    if enable_vulkan:
        translator_sources += ctx.list_of("angle_translator_lib_spirv_sources")
        translator_sources += ctx.list_of("angle_translator_glsl_and_vulkan_base_sources")
    if enable_metal or enable_msl:
        translator_sources += ctx.list_of("angle_translator_lib_msl_sources")
    translator_sources += ctx.list_of("angle_translator_glsl_base_sources")
    # 预处理器（angle::pp::*）单独一个 GN target，这里并入 translator。
    translator_sources += ctx.list_of("angle_preprocessor_sources")
    compiler_sources = ctx.list_of("angle_compiler_sources")

    # 4) common 目录下的通用源码（按目录收集 .cpp）
    #    注意：目录遍历会把 GN 清单里受 angle_enable_cl / angle_enable_wgpu
    #    等开关控制的文件也收进来，必须按后端开关过滤。
    def is_backend_excluded(fname, relpath):
        base = os.path.basename(relpath)
        # Android/Linux 专用源文件（android/dlext.h 等），Apple 平台不能编译。
        if platform in ("ios", "mac") and (
                base in ("driver_helper.cpp", "vulkan_display_selection.cpp") or
                "/serializer/" in "/" + relpath or
                "/capture/" in "/" + relpath):
            return True
        # iOS 不需要 OpenCL 后端，排除所有 CL 开头文件。
        if platform in ("ios", "mac") and (
                base.startswith("CL") or base.startswith("cl_") or
                base.startswith("clspv") or base.startswith("vk_cl_") or
                base.endswith("CL.cpp") or base.endswith("CL.h")):
            return True
        if enable_cl:
            return False
        # OpenCL 后端
        if base.startswith("CL") and base.endswith(".cpp"):
            return True
        if base.startswith("cl_") and base.endswith(".cpp"):
            return True
        if "/renderer/cl/" in "/" + relpath:
            return True
        if "clspv" in base:
            return True
        if base.startswith("vk_cl_") or base.startswith("cl_"):
            return True
        if "PackedCLEnums" in base:
            return True
        # OpenCL 相关的捕获头
        if "capture_cl_autogen" in base:
            return True
        return False

    def collect_sources_in(dirpath, skip_dirs, extra_exts=()):
        """收集目录下的 .cpp（以及指定的额外扩展名）。"""
        out = []
        for dp, dns, fns in os.walk(dirpath):
            dns[:] = [d for d in dns
                      if d not in skip_dirs and not d.endswith("_test")]
            for fn in sorted(fns):
                stem = os.path.splitext(fn)[0]
                if stem.endswith("_unittest") or stem.endswith("_test"):
                    continue
                is_cpp = fn.endswith(".cpp")
                is_extra = any(fn.endswith(e) for e in extra_exts)
                if not (is_cpp or is_extra):
                    continue
                rel = os.path.relpath(os.path.join(dp, fn), REPO_ROOT)
                if is_backend_excluded(fn, rel):
                    continue
                out.append(rel)
        return out

    # Apple 平台排除非本平台源码目录
    skip_common = ("tests", "unittests", "third_party", "apple", "eglcontext_test")
    if platform in ("ios", "mac"):
        skip_common += ("android", "linux", "win", "vulkan", "gl", "wgpu")
    common_dir = os.path.join(REPO_ROOT, "src/common")
    common_cpp = collect_sources_in(
        common_dir, skip_common, extra_exts=(".mm",) if platform == "ios" else ())

    # libANGLE 目录下的通用源码
    libangle_dir = os.path.join(REPO_ROOT, "src/libANGLE")
    libangle_cpp = collect_sources_in(
        libangle_dir, ("capture", "renderer", "tests", "unittests"),
        extra_exts=(".mm",) if platform == "ios" else ())

    # Vulkan 后端下的通用源码（renderer/vulkan 顶层，不含子目录）
    vulkan_dir = os.path.join(REPO_ROOT, "src/libANGLE/renderer/vulkan")
    vulkan_extra = []
    if enable_vulkan and os.path.isdir(vulkan_dir):
        vulkan_extra = collect_sources_in(
            vulkan_dir, (), extra_exts=(".mm",) if platform == "ios" else ())
        # 顶层 = src/libANGLE/renderer/vulkan/<file>（4 个斜杠）；
        # 平台子目录只保留本平台需要的（GN 的 if (is_apple) 等块解释器不解析）。
        keep_subdirs = {
            "ios": ("mac/",),
            "mac": ("mac/",),
            "android": ("android/",),
            "linux": ("linux/",),
        }.get(platform, ())
        # android/vk_android_utils.cpp 在 GN 基础列表里（内部有
        # #if ANGLE_PLATFORM_ANDROID 守卫），非 Android 平台也要编。
        vulkan_extra = [
            f for f in vulkan_extra
            if f.count("/") == 4
            or any(f"/renderer/vulkan/{sub}" in f for sub in keep_subdirs)
            or f.endswith("renderer/vulkan/android/vk_android_utils.cpp")
        ]

    # Metal 后端（仅 iOS）
    metal_extra = []
    if enable_metal or enable_msl:
        metal_dir = os.path.join(REPO_ROOT, "src/libANGLE/renderer/metal")
        if os.path.isdir(metal_dir):
            metal_extra = collect_sources_in(metal_dir, (), extra_exts=(".mm",))

    def dedup(items):
        seen = set()
        out = []
        for it in items:
            if it in seen:
                continue
            seen.add(it)
            out.append(it)
        return out

    libangle = dedup(
        common_sources
        + common_shader_state
        + common_cpp
        + libangle_cpp
        + sources
        + headers
        + vulkan_sources
        + vulkan_headers
        + vulkan_extra
        + metal_sources
        + metal_headers
        + metal_extra
        + gl_sources
        + gl_headers
        + translator_sources
        + compiler_sources
        + gpu_info
        + image_util
        + version_info
    )
    if not enable_vulkan:
        libangle = [f for f in libangle if "/renderer/vulkan/" not in "/" + f]
    if not enable_gl:
        libangle = [f for f in libangle if "/renderer/gl/" not in "/" + f]
    if not (enable_metal or enable_msl):
        libangle = [f for f in libangle if "/renderer/metal/" not in "/" + f]
    # frame capture 需要 chromium 的 zlib/compression_utils，与 ANGLE_HAS_FRAME_CAPTURE
    # 开关联动。默认关闭（与 out/args.gn.in 的 base 段一致）。
    if not enable_frame_capture:
        libangle = [
            f for f in libangle
            if "frame_capture_binary_data" not in f
            and "frame_capture_utils" not in f
            and "frame_capture_shared" not in f
        ]
        # capture 关闭时用 mock 实现（GN 的 angle_frame_capture_mock）
        libangle = list(libangle) + [
            "src/libANGLE/capture/FrameCapture_mock.cpp",
            "src/libANGLE/capture/serialize_mock.cpp",
        ]
    # xxhash 只有头文件在 include path 里，.c 必须显式编进来（XXH3_* 符号）。
    libangle = list(libangle) + ["src/common/third_party/xxhash/src/xxhash.c"]
    # astc encoder 关闭（angle_standalone=false）时用 NoOp 实现。
    libangle.append("src/image_util/AstcDecompressorNoOp.cpp")
    # Vulkan 系统信息（gpu_info_util）—— vk_renderer 会调用 Parse*VulkanDriverVersion。
    libangle += [
        "src/gpu_info_util/SystemInfo_vulkan.cpp",
        "src/common/vulkan/libvulkan_loader.cpp",
        "src/common/vulkan/vulkan_icd.cpp",
        # anglebase SHA1（blob cache 用；GN 里是独立 source_set）
        "src/common/base/anglebase/sha1.cc",
    ]
    libangle = filter_by_platform(libangle, platform)
    targets["angle"] = libangle

    libegl = dedup(egl_sources)
    targets["angle_egl"] = libegl

    libglesv2 = dedup(glesv2_sources + glesv2_entry)
    targets["angle_glesv2"] = libglesv2

    return targets, {"includes": includes, "common_headers": common,
                     "program_version_inputs": program_version_inputs}


# ---------------------------------------------------------------------------
# CMakeLists.txt 生成
# ---------------------------------------------------------------------------


def filter_by_platform(files, platform):
    """剔除与目标平台无关的源文件。

    ANGLE 的源清单里混着各平台的实现（ios / mac / win / android / linux），
    GN 靠条件编译挑选，CMake 侧直接按文件名的平台后缀过滤。
    """
    # 文件名/路径里的平台标记 -> 归属平台集合
    markers = {
        "_ios": {"ios", "mac"},
        "_mac": {"ios", "mac"},
        "_apple": {"ios", "mac"},
        "_win": {"win"},
        "_windows": {"win"},
        "_win32": {"win"},
        "_d3d": {"win"},
        "_dxgi": {"win"},
        "_fuchsia": {"fuchsia"},
        "_chromeos": {"chromeos"},
        "_android": {"android"},
        "_linux": {"linux", "android"},
        "_x11": {"linux"},
        "_wayland": {"linux"},
        "_egl_x11": {"linux"},
        "_egl_wayland": {"linux"},
        "_egl_platform": {"all"},
    }
    # 目录级排除：只保留目标平台相关的子目录
    vulkan_subdirs = {
        "android": {"android"},
        "linux": {"linux", "x11", "wayland"},
        "ios": {"mac"},
        "mac": {"mac"},
        "win": {"win32"},
    }
    keep_dirs = vulkan_subdirs.get(platform, set())

    # 目录级排除：某些子目录整体只属于特定平台。
    dir_excludes = {
        "android": ["src/common/gl/cgl/",
                    "src/common/vulkan/vulkan_icd.",
                    "src/libANGLE/renderer/vulkan/linux/",
                    "src/libANGLE/renderer/vulkan/mac/",
                    "src/libANGLE/renderer/vulkan/win32/",
                    "src/libANGLE/renderer/vulkan/fuchsia/",
                    "src/libANGLE/renderer/vulkan/null/",
                    "src/libANGLE/renderer/metal/",
                    "src/libANGLE/renderer/d3d/"],
        "linux": ["src/common/gl/cgl/",
                  "src/common/vulkan/vulkan_icd.",
                  "src/libANGLE/renderer/vulkan/android/",
                  "src/libANGLE/renderer/vulkan/mac/",
                  "src/libANGLE/renderer/vulkan/win32/",
                  "src/libANGLE/renderer/vulkan/fuchsia/",
                  "src/libANGLE/renderer/vulkan/null/",
                  "src/libANGLE/renderer/metal/",
                  "src/libANGLE/renderer/d3d/"],
        "ios": ["src/common/gl/cgl/",
                "src/libANGLE/renderer/vulkan/linux/",
                "src/libANGLE/renderer/vulkan/win32/",
                "src/libANGLE/renderer/vulkan/fuchsia/",
                "src/libANGLE/renderer/vulkan/null/",
                "src/libANGLE/renderer/d3d/",
                "src/libANGLE/renderer/null/",
                "src/libANGLE/renderer/gl/"],
    }
    excludes = dir_excludes.get(platform, [])

    out = []
    for f in files:
        norm = f.replace("\\", "/")
        # 目录级排除
        if any(norm.startswith(p) or ("/" + p) in norm for p in excludes):
            continue
        # renderer/<backend>/<platform_subdir>/... 这类路径
        parts = norm.split("/")
        if len(parts) >= 4 and parts[0] == "src" and parts[1] == "libANGLE" \
                and parts[2] == "renderer":
            sub = parts[3]
            if sub in ("android", "linux", "mac", "win32", "fuchsia", "null",
                       "x11", "wayland", "apple"):
                if platform != "ios" and platform != "mac" and sub not in keep_dirs:
                    continue
        base = os.path.basename(norm)
        # vk_android_utils.cpp 在 GN 基础列表里（有平台守卫），文件名含 _android
        # 但不属于 Android 专属，不能按文件名标记过滤掉。
        if base == "vk_android_utils.cpp":
            out.append(f)
            continue
        drop = False
        for marker, owners in markers.items():
            if marker in base:
                if owners == {"all"}:
                    continue
                if platform not in owners:
                    drop = True
                    break
        if not drop:
            out.append(f)
    return out


def collect_include_dirs():
    """ANGLE 需要的 include 目录。"""
    dirs = [
        "include",
        "src",
        "src/common",
        "src/libANGLE",
        "src/libANGLE/renderer",
        "src/libANGLE/renderer/vulkan",
        "src/libANGLE/renderer/gl",
        "src/libANGLE/renderer/storage",
        "src/compiler",
        "src/compiler/translator",
        "src/compiler/translator/ir",
        "src/compiler/translator/essl",
        "src/compiler/translator/glsl",
        "src/compiler/translator/spirv",
        "src/compiler/translator/glsl",
        "src/libEGL",
        "src/libGLESv2",
        "src/gpu_info_util",
        "src/image_util",
        "src/common/base",
        "src/common/bit",
        "src/common/math",
        "src/common/system",
        "src/common/third_party/xxhash/src",
        "src/third_party/ffx_spd",
        "src/third_party/libxnvctrl",
        "src/third_party/volk",
        "src/third_party/etc_decoder",
        "third_party/rapidjson/src/include",
        "third_party/re2/src",
        "third_party/vulkan_memory_allocator/include",
    ]
    return [d for d in dirs if os.path.isdir(os.path.join(REPO_ROOT, d))]


def collect_defines(platform, arch, mode, props=None, frame_capture=False):
    """按平台/架构/模式/args.gn 属性生成编译宏。"""
    def pbool(key, default=False):
        return props.bool(key, default) if props is not None else default

    enable_vulkan = pbool("angle_enable_vulkan", platform in ("android", "linux"))
    enable_metal = pbool("angle_enable_metal", platform == "ios")
    enable_msl = pbool("angle_enable_msl", platform == "ios")
    enable_gl = pbool("angle_enable_gl", platform != "ios")
    enable_glsl = pbool("angle_enable_glsl", True)
    enable_essl = pbool("angle_enable_essl", True)
    enable_cl = pbool("angle_enable_cl", False)
    enable_wgpu = pbool("angle_enable_wgpu", False)
    enable_trace = pbool("angle_enable_trace", mode != "release")
    enable_perf = pbool("angle_enable_perf_counter_output", mode != "release")
    assert_always = pbool("angle_assert_always_on", mode != "release")
    dcheck = pbool("dcheck_always_on", mode != "release")

    def flag(v):
        return "1" if v else "0"

    defines = [
        f"ANGLE_ENABLE_ASSERTS={flag(assert_always)}",
        "ANGLE_STATIC=0",
        "ANGLE_EXPORT=",
        "ANGLE_UTIL_EXPORT=",
        "EGLAPI=",
        "GL_APICALL=",
        "GL_API=",
        "ANGLE_EGL_LIBRARY_NAME=\"libEGL\"",
        "ANGLE_GLESV2_LIBRARY_NAME=\"libGLESv2\"",
        "ANGLE_VULKAN_SECONDARIES_EGL_LIBRARY_NAME=\"libEGL_vulkan_secondaries\"",
        "ANGLE_VULKAN_SECONDARIES_GLESV2_LIBRARY_NAME=\"libGLESv2_vulkan_secondaries\"",
        "USE_ANGLE=1",
        f"ANGLE_VULKAN_ENABLED={flag(enable_vulkan)}",
        f"ANGLE_ENABLE_VULKAN={flag(enable_vulkan)}",
        f"ANGLE_ENABLE_GL={flag(enable_gl)}",
        f"ANGLE_ENABLE_GLSL={flag(enable_glsl)}",
        f"ANGLE_ENABLE_ESSL={flag(enable_essl)}",
        f"ANGLE_ENABLE_METAL={flag(enable_metal)}",
        f"ANGLE_ENABLE_MSL={flag(enable_msl)}",
        f"ANGLE_ENABLE_TRACE={flag(enable_trace)}",
        f"ANGLE_ENABLE_PERF_COUNTER_OUTPUT={flag(enable_perf)}",
        f"ANGLE_HAS_FRAME_CAPTURE={flag(frame_capture)}",
        f"ANGLE_CAPTURE_ENABLED={flag(frame_capture)}",
        "TYPEDEF_OGL_EGLIMAGE_H_",
        "ANGLE_SOUND=0",
        "ANGLE_EVENT_TRACKING=0",
        "ANGLE_FEATURE_WEBGL=0",
        "ANGLE_FEATURE_WEBGL2=0",
        "ANGLE_FEATURE_WEBGL_COMPATIBILITY=0",
        f"ANGLE_FEATURE_WEBGPU={flag(enable_wgpu)}",
        f"ANGLE_FEATURE_CL={flag(enable_cl)}",
        f"ANGLE_FEATURE_OPENCL={flag(enable_cl)}",
        "ANGLE_FEATURE_PROGRAM_CACHE=0",
        "ANGLE_FEATURE_GL_ANGLE_robustness=0",
        "GL_ANGLE_no_alias_multitexture=1",
        # 注意：不要在这里定义 GL_ANGLE_translated_shader_source，
        # 它是 gl2ext.h 里的条件编译开关，预定义会让整个扩展宏块被跳过。
    ]
    if dcheck:
        defines.append("DCHECK_ALWAYS_ON=1")
    if pbool("angle_enable_vulkan_validation_layers", False):
        defines.append("ANGLE_ENABLE_VULKAN_VALIDATION_LAYERS=1")
    if pbool("angle_enable_vulkan_api_dump_layer", False):
        defines.append("ANGLE_ENABLE_VULKAN_API_DUMP_LAYER=1")
    if pbool("angle_always_log_info", False):
        defines.append("ANGLE_ALWAYS_LOG_INFO=1")
    if pbool("angle_use_android_tls_slot", False):
        defines.append("ANGLE_USE_ANDROID_TLS_SLOT=1")
    if platform == "android":
        defines += [
            "PLATFORM_ANDROID=1",
            "__ANDROID__=1",
            "ANDROID=1",
            "ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1",
            "ANGLE_ENABLE_COMPRESSED_TEXTURE_STREAMING=1",
            # NDK 自带的 libc++ 需要显式开启 Android 的 rune table
            "_LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE",
            # 引入 vulkan_android.h（VK_ANDROID_external_memory_android_hardware_buffer
            # 等扩展的函数指针类型依赖它）
            "VK_USE_PLATFORM_ANDROID_KHR=1",
        ]
        if arch in ("arm64", "arm64e"):
            defines.append("__aarch64__=1")
        elif arch == "arm32":
            defines += ["__arm__=1", "ARM_NEON=1"]
        elif arch == "x86":
            defines.append("__i386__=1")
        elif arch == "x86_64":
            defines.append("__x86_64__=1")
    elif platform == "linux":
        defines += ["PLATFORM_LINUX=1", "LINUX=1", "ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1"]
    elif platform == "ios":
        defines += [
            "PLATFORM_IOS=1",
            "TARGET_OS_IPHONE=1",
            "IOS=1",
            "ANGLE_FEATURE_ANGLE_PACKED_DEPTH_STENCIL=1",
            # Vulkan 头文件默认不暴露 Metal surface 扩展（VK_EXT_metal_surface）。
            "VK_USE_PLATFORM_METAL_EXT=1",
        ]

    is_debug = pbool("is_debug", mode != "release")
    if is_debug:
        defines.append("NDEBUG=0")
    else:
        defines.append("NDEBUG=1")
    if assert_always and "ANGLE_ENABLE_ASSERTS=1" not in defines:
        defines.append("ANGLE_ENABLE_ASSERTS=1")
    return defines


def collect_link_libraries(platform, arch, props=None):
    """需要链接的第三方库（按属性裁剪）。"""
    def pbool(key, default=False):
        return props.bool(key, default) if props is not None else default
    libs = []
    if platform == "android":
        libs += ["log", "android", "z", "EGL", "GLESv2"]
    elif platform == "ios":
        # Metal 后端需要 Metal/MetalKit/QuartzCore，Vulkan(MoltenVK) 走动态加载
        if pbool("angle_enable_metal", True) or pbool("angle_enable_msl", True):
            libs += ["Metal", "MetalKit", "QuartzCore"]
        libs += ["CoreGraphics", "IOSurface", "Foundation", "CoreFoundation"]
    else:
        libs += ["z", "pthread", "dl"]
    return libs


def _cmake_quote(opt):
    return '"' + opt.replace('\\', '\\\\').replace('"', '\\"') + '"'


def write_cmake(path, targets, includes, defines, libs, platform, arch, mode,
                program_version_inputs=None, compile_options=None,
                link_options=None, use_cxx23=False):
    out = []
    A = out.append
    compile_options = list(compile_options or [])
    link_options = list(link_options or [])

    def emit_compile_options(indent="  "):
        if compile_options:
            A(indent + " ".join(_cmake_quote(o) for o in compile_options))

    A("# 自动生成，请勿手工修改。")
    A("# 生成器: scripts/gen_cmake.py")
    A(f"# 配置: platform={platform} arch={arch} mode={mode}")
    A("")
    A("cmake_minimum_required(VERSION 3.16)")
    A("project(angle LANGUAGES C CXX)")
    A("")
    A("if(APPLE)")
    A("  enable_language(OBJC)")
    A("  enable_language(OBJCXX)")
    A("endif()")
    A("")
    A("find_package(Python3 COMPONENTS Interpreter REQUIRED)")
    A("set(PYTHON_EXE ${Python3_EXECUTABLE})")
    A("set(CMAKE_C_STANDARD 17)")
    A(f"set(CMAKE_CXX_STANDARD {'23' if use_cxx23 else '20'})")
    A("set(CMAKE_CXX_STANDARD_REQUIRED ON)")
    A("set(CMAKE_POSITION_INDEPENDENT_CODE ON)")
    A("if(NOT CMAKE_BUILD_TYPE)")
    A(f"  set(CMAKE_BUILD_TYPE {'Release' if mode == 'release' else 'Debug'})")
    A("endif()")
    A("")
    A("# ---- ANGLE ----")
    A("# ANGLE_ROOT 指向 ANGLE 源码目录。优先级：")
    A("#   1) -DANGLE_SRC_DIR=<path>（显式指定）")
    A("#   2) 相对当前 CMakeLists 的常见位置（build/、build/<cfg>/ 等）")
    A("#   3) 生成时记录的绝对路径")
    A("if(DEFINED ANGLE_SRC_DIR AND EXISTS \"${ANGLE_SRC_DIR}/src/common\")")
    A("  set(ANGLE_ROOT \"${ANGLE_SRC_DIR}\")")
    A("else()")
    A("  set(_angle_root \"\")")
    A("  foreach(_cand")
    A("      \"${CMAKE_CURRENT_LIST_DIR}/../angle\"")
    A("      \"${CMAKE_CURRENT_LIST_DIR}/../../angle\"")
    A("      \"${CMAKE_CURRENT_LIST_DIR}/../../../angle\"")
    A("      \"${CMAKE_CURRENT_LIST_DIR}/angle\")")
    A("    if(EXISTS \"${_cand}/src/common\")")
    A("      set(_angle_root \"${_cand}\")")
    A("      break()")
    A("    endif()")
    A("  endforeach()")
    A("  if(NOT _angle_root)")
    A("    set(_angle_root \"%s\")" % REPO_ROOT)
    A("  endif()")
    A("  set(ANGLE_ROOT \"${_angle_root}\")")
    A("endif()")
    A("if(NOT EXISTS \"${ANGLE_ROOT}/src/common\")")
    A("  message(FATAL_ERROR \"找不到 ANGLE 源码目录（尝试过 ${ANGLE_ROOT}），\"")
    A("    \"请用 -DANGLE_SRC_DIR=<path> 指定\")")
    A("endif()")
    A("")
    A("set(ANGLE_GEN_DIR \"${CMAKE_CURRENT_BINARY_DIR}/gen\")")
    A("file(MAKE_DIRECTORY \"${ANGLE_GEN_DIR}\")")
    A("")
    A("# ---- 构建时生成的头文件 ----")
    A("# ANGLE 用 GN action 生成这两个头文件，CMake 侧用 add_custom_command 等价实现。")
    A("set(ANGLE_VERSION_HEADER \"${ANGLE_GEN_DIR}/ANGLEShaderProgramVersion.h\")")
    A("set(ANGLE_COMMIT_HEADER \"${ANGLE_GEN_DIR}/angle_commit.h\")")
    A("set(ANGLE_PROGRAM_VERSION_RESP \"${ANGLE_GEN_DIR}/program_version.rsp\")")
    A("")
    A("file(WRITE \"${ANGLE_PROGRAM_VERSION_RESP}\" \"\")")
    A("set(ANGLE_PROGRAM_VERSION_INPUTS \"\")")
    for f in (program_version_inputs or []):
        A(f"list(APPEND ANGLE_PROGRAM_VERSION_INPUTS \"{f}\")")
    A("foreach(f IN LISTS ANGLE_PROGRAM_VERSION_INPUTS)")
    A("  file(APPEND \"${ANGLE_PROGRAM_VERSION_RESP}\" \"${ANGLE_ROOT}/${f}\\n\")")
    A("endforeach()")
    A("")
    A("add_custom_command(")
    A("  OUTPUT \"${ANGLE_VERSION_HEADER}\"")
    A("  COMMAND ${PYTHON_EXE} \"${ANGLE_ROOT}/src/program_serialize_data_version.py\"")
    A("          \"${ANGLE_VERSION_HEADER}\" \"${ANGLE_PROGRAM_VERSION_RESP}\"")
    A("  DEPENDS \"${ANGLE_ROOT}/src/program_serialize_data_version.py\"")
    A("  COMMENT \"Generating ANGLEShaderProgramVersion.h\"")
    A(")")
    A("")
    A("add_custom_command(")
    A("  OUTPUT \"${ANGLE_COMMIT_HEADER}\"")
    A("  COMMAND ${PYTHON_EXE} \"${ANGLE_ROOT}/src/commit_id.py\" gen")
    A("          \"${ANGLE_COMMIT_HEADER}\"")
    A("  WORKING_DIRECTORY \"${ANGLE_ROOT}\"")
    A("  COMMENT \"Generating angle_commit.h\"")
    A(")")
    A("")
    A("add_custom_target(angle_generated_headers DEPENDS")
    A("  \"${ANGLE_VERSION_HEADER}\" \"${ANGLE_COMMIT_HEADER}\")")
    A("")
    A("# ---- chromium zlib 的 compression_utils ----")
    A("# ANGLE 的 frame_capture / 纹理压缩用 chromium zlib 的 compression_utils，")
    A("# 它在 ANGLE 仓库外（third_party/zlib/google/），这里单独编成静态库。")
    A("add_library(angle_compression STATIC")
    A("  ${ANGLE_ROOT}/third_party/zlib/google/compression_utils_portable.cc")
    A(")")
    A("target_include_directories(angle_compression PRIVATE")
    A("  ${ANGLE_ROOT}/third_party/zlib/google")
    A("  ${ANGLE_ROOT}/third_party/zlib")
    A("  ${ANGLE_ROOT}/third_party/rapidjson/src/include")
    A("  ${ANGLE_ROOT}/third_party/re2/src")
    A(")")
    A("target_compile_definitions(angle_compression PRIVATE")
    A("  _LIBCPP_PROVIDES_DEFAULT_RUNE_TABLE")
    A(")")
    A("target_compile_options(angle_compression PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics -Wno-everything)")
    A("")
    # chromium zlib 本体（Cr_z_ 前缀来自 third_party/zlib/chromeconf.h）。
    # 按 BUILD.gn 的 no-SIMD 配置（CPU_NO_SIMD + inflate.c）。
    A("# ---- chromium zlib ----")
    A("add_library(angle_zlib STATIC")
    for zf in ("adler32.c", "compress.c", "cpu_features.c", "crc32.c",
               "deflate.c", "gzclose.c", "gzlib.c", "gzread.c", "gzwrite.c",
               "infback.c", "inffast.c", "inflate.c", "inftrees.c", "trees.c",
               "uncompr.c", "zutil.c"):
        A(f"  ${{ANGLE_ROOT}}/third_party/zlib/{zf}")
    A(")")
    A("target_include_directories(angle_zlib PRIVATE")
    A("  ${ANGLE_ROOT}/third_party/zlib")
    A(")")
    A("target_compile_definitions(angle_zlib PRIVATE ZLIB_IMPLEMENTATION CPU_NO_SIMD)")
    A("")
    # volk：Vulkan 入口点加载器（vk* 符号由它提供）。
    A("# ---- volk ----")
    A("add_library(angle_volk STATIC")
    A("  ${ANGLE_ROOT}/src/third_party/volk/src/volk.c")
    A(")")
    A("target_include_directories(angle_volk PRIVATE")
    A("  ${ANGLE_ROOT}/src/third_party/volk/src")
    A("  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include")
    A(")")
    if platform in ("ios", "mac"):
        # volk 也需要这个宏，否则 vkCreateMetalSurfaceEXT 不会导出。
        A("target_compile_definitions(angle_volk PRIVATE VK_USE_PLATFORM_METAL_EXT=1)")
    A("")
    # VulkanMemoryAllocator：VMA_IMPLEMENTATION 在 VmaUsage.cpp 里。
    A("# ---- VulkanMemoryAllocator ----")
    A("add_library(angle_vma STATIC")
    A("  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/src/VmaUsage.cpp")
    A(")")
    A("target_include_directories(angle_vma PRIVATE")
    A("  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/include")
    A("  ${ANGLE_ROOT}/third_party/vulkan_memory_allocator/src")
    A("  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include")
    A(")")
    A("")
    A("# ---- 第三方库 ----")
    A("# SPIRV-Tools / glslang 用它们自带的 CMake 构建，关掉测试与可执行文件，")
    A("# 只保留 ANGLE 需要的静态库。")
    A("set(SPIRV_SKIP_TESTS ON CACHE BOOL \"\" FORCE)")
    A("set(SPIRV_SKIP_EXECUTABLES ON CACHE BOOL \"\" FORCE)")
    A("set(SPIRV_TOOLS_BUILD_STATIC ON CACHE BOOL \"\" FORCE)")
    A("set(SPIRV_WERROR OFF CACHE BOOL \"\" FORCE)")
    A("set(SPIRV_ALLOW_TIMERS OFF CACHE BOOL \"\" FORCE)")
    A("set(SKIP_SPIRV_TOOLS_INSTALL ON CACHE BOOL \"\" FORCE)")
    A("set(ENABLE_SPIRV_TOOLS_TESTS OFF CACHE BOOL \"\" FORCE)")
    A("set(TARGET_CPU \"$(TARGET_CPU)\" CACHE STRING \"\" FORCE)")
    A("# SPIRV-Tools 期望 spirv-headers 在 external/ 下，ANGLE 把两者分开存放，")
    A("# 这里用软链接接上（不复制，省磁盘）。")
    A("if(NOT EXISTS ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers)")
    A("  file(CREATE_LINK ${ANGLE_ROOT}/third_party/spirv-headers/src")
    A("               ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers")
    A("               SYMBOLIC)")
    A("endif()")
    A("if(NOT EXISTS ${ANGLE_ROOT}/third_party/spirv-tools/src/external/spirv-headers/include/spirv/unified1)")
    A("  message(FATAL_ERROR \"spirv-headers 缺失，请先运行 tools/fetch_deps.py\")")
    A("endif()")
    A("add_subdirectory(${ANGLE_ROOT}/third_party/spirv-tools/src")
    A("  ${CMAKE_BINARY_DIR}/spirv-tools EXCLUDE_FROM_ALL)")
    A("")
    A("set(GLSLANG_TESTS OFF CACHE BOOL \"\" FORCE)")
    A("set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL \"\" FORCE)")
    A("set(ENABLE_GLSLANG_BINARIES OFF CACHE BOOL \"\" FORCE)")
    A("set(ENABLE_HLSL OFF CACHE BOOL \"\" FORCE)")
    A("set(BUILD_EXTERNAL OFF CACHE BOOL \"\" FORCE)")
    A("set(ALLOW_EXTERNAL_SPIRV_TOOLS OFF CACHE BOOL \"\" FORCE)")
    A("set(GLSLANG_ENABLE_INSTALL OFF CACHE BOOL \"\" FORCE)")
    A("add_subdirectory(${ANGLE_ROOT}/third_party/glslang/src")
    A("  ${CMAKE_BINARY_DIR}/glslang EXCLUDE_FROM_ALL)")
    A("")
    A("add_library(angle STATIC")
    for f in targets.get("angle", []):
        A(f"  ${{ANGLE_ROOT}}/{f}")
    A(")")
    A("")
    A("add_library(angle_egl STATIC")
    for f in targets.get("angle_egl", []):
        A(f"  ${{ANGLE_ROOT}}/{f}")
    A(")")
    A("")
    A("add_library(angle_glesv2 STATIC")
    for f in targets.get("angle_glesv2", []):
        A(f"  ${{ANGLE_ROOT}}/{f}")
    A(")")
    A("")

    for lib in ("angle", "angle_egl", "angle_glesv2"):
        A(f"target_include_directories({lib} PRIVATE")
        for d in includes:
            A(f"  ${{ANGLE_ROOT}}/{d}")
        A(")")
        A(f"target_compile_definitions({lib} PRIVATE")
        for d in defines:
            A(f"  {d}")
        A(")")
        A(f"target_compile_options({lib} PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics")
        A("  -ffunction-sections -fdata-sections -Wno-everything -Wno-unused-function")
        emit_compile_options()
        A(")")
        A("")
    A("add_dependencies(angle angle_generated_headers)")
    A("target_include_directories(angle PRIVATE \"${ANGLE_GEN_DIR}\")")
    A("")
    A("# ---- SPIRV-Tools / glslang 的头文件与库 ----")
    A("target_include_directories(angle PRIVATE")
    A("  ${ANGLE_ROOT}/third_party/spirv-headers/src/include")
    A("  ${ANGLE_ROOT}/third_party/spirv-tools/src/include")
    A("  ${ANGLE_ROOT}/third_party/spirv-tools/src/source")
    A("  ${ANGLE_ROOT}/third_party/glslang/src")
    A("  ${ANGLE_ROOT}/third_party/vulkan-headers/src/include")
    A("  ${ANGLE_ROOT}/third_party/zlib/google")
    A("  ${ANGLE_ROOT}/third_party/zlib")
    A("  ${ANGLE_ROOT}/third_party/rapidjson/src/include")
    A("  ${ANGLE_ROOT}/third_party/re2/src")
    A(")")
    # vulkan_icd.cpp 需要这些宏（GN 的 angle_vulkan_icd target 单独定义）。
    # iOS 用不到 Mock ICD，给占位路径即可编译通过。
    A('target_compile_definitions(angle PRIVATE')
    A('  ANGLE_VK_MOCK_ICD_JSON=\"/var/mobile/Media/VFL/gpu/VkICD_mock_icd.json\"')
    A('  ANGLE_VK_LAYERS_DIR=\"/var/mobile/Media/VFL/gpu\"')
    A(')')
    A("target_link_libraries(angle PUBLIC SPIRV-Tools SPIRV-Tools-static glslang)")
    A("target_link_libraries(angle PRIVATE angle_compression)")
    A("")

    # 共享库。target 名加 angle_ 前缀，避免与 CMake 变量名冲突。
    A("add_library(angle_egl_shared SHARED")
    # egl_loader_autogen.cpp 只是 loader（转发到 ANGLE_EGL_LIBRARY_NAME），
    # 不导出 EGL 符号；libEGL_autogen.cpp 才是真正的 EGL 入口点实现。
    A("  ${ANGLE_ROOT}/src/libEGL/libEGL_autogen.cpp")
    A(")")
    A("add_library(angle_glesv2_shared SHARED")
    # 所有 EGL + GL entry points 直接编进同一个 dylib，避免 libEGL/libGLESv2
    # 各自链接静态库导致全局状态（TLS/context）分裂。
    for srcfile in ("libGLESv2_autogen.cpp", "entry_points_egl_autogen.cpp",
                    "entry_points_egl_ext_autogen.cpp", "entry_points_gles_1_0_autogen.cpp",
                    "entry_points_gles_2_0_autogen.cpp", "entry_points_gles_3_0_autogen.cpp",
                    "entry_points_gles_3_1_autogen.cpp", "entry_points_gles_3_2_autogen.cpp",
                    "entry_points_gles_ext_autogen.cpp", "global_state.cpp",
                    "egl_stubs.cpp", "egl_ext_stubs.cpp"):
        A(f"  ${{ANGLE_ROOT}}/src/libGLESv2/{srcfile}")
    A(")")
    A("target_link_libraries(angle_egl_shared PRIVATE angle angle_egl angle_glesv2)")
    A("target_link_libraries(angle_glesv2_shared PRIVATE angle angle_glesv2)")
    for lib in ("angle_egl_shared", "angle_glesv2_shared"):
        A(f"target_include_directories({lib} PRIVATE")
        for d in includes:
            A(f"  ${{ANGLE_ROOT}}/{d}")
        A(")")
        A(f"target_compile_definitions({lib} PRIVATE")
        for d in defines:
            A(f"  {d}")
        A(")")
        A(f"target_compile_options({lib} PRIVATE -fno-rtti -fno-exceptions -fno-threadsafe-statics -Wno-everything")
        emit_compile_options()
        A(")")
        # Apple ld64 不支持 GNU 的 --gc-sections / --exclude-libs
        if platform in ("ios", "mac"):
            opts = ["-Wl,-dead_strip"] + link_options
        else:
            opts = ["-Wl,--gc-sections", "-Wl,--exclude-libs,ALL"] + link_options
        A(f"target_link_options({lib} PRIVATE " + " ".join(_cmake_quote(o) for o in opts) + ")")
        A("")
    for l in libs:
        # Apple 的 Metal/Foundation 等是 framework，必须 -framework 形式；
        # -lMetal 在 iOS SDK 里找不到 libMetal.tbd。
        if platform in ("ios", "mac"):
            A(f'target_link_libraries(angle_egl_shared PRIVATE "-framework {l}")')
            A(f'target_link_libraries(angle_glesv2_shared PRIVATE "-framework {l}")')
        else:
            A(f"target_link_libraries(angle_egl_shared PRIVATE {l})")
            A(f"target_link_libraries(angle_glesv2_shared PRIVATE {l})")
    A("")
    for l in ("angle_egl_shared", "angle_glesv2_shared"):
        A(f"target_link_libraries({l} PRIVATE angle_zlib angle_volk angle_vma)")
    A("set_target_properties(angle_egl_shared PROPERTIES OUTPUT_NAME EGL)")
    A("set_target_properties(angle_glesv2_shared PROPERTIES OUTPUT_NAME GLESv2)")
    A("")

    with open(path, "w", encoding="utf-8") as fh:
        fh.write("\n".join(out))
    return len(out)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--platform", default="android", choices=["android", "linux", "ios"])
    ap.add_argument("--arch", default="arm64", choices=["arm64", "arm64e", "arm32", "x86", "x86_64"])
    ap.add_argument("--mode", default="release", choices=["release", "debug", "fastdebug"])
    ap.add_argument("--out", default=os.path.join(REPO_ROOT, "build", "CMakeLists.txt"))
    ap.add_argument("--enable-cl", action="store_true",
                    help="启用 OpenCL 后端（默认关闭）")
    ap.add_argument("--frame-capture", action="store_true",
                    help="启用 frame capture（需要 chromium 的 zlib/compression_utils）")
    ap.add_argument("--dump", action="store_true", help="打印各 target 的源文件统计")
    args = ap.parse_args()

    props = load_properties(args.platform, args.arch, args.mode)
    ctx = GnContext()
    targets, extra = collect_angle_sources(ctx, args.platform, args.arch, args.mode,
                                           enable_frame_capture=args.frame_capture,
                                           enable_cl=args.enable_cl or props.bool("angle_enable_cl", False),
                                           props=props)
    includes = collect_include_dirs()
    defines = collect_defines(args.platform, args.arch, args.mode, props=props,
                              frame_capture=args.frame_capture)
    libs = collect_link_libraries(args.platform, args.arch, props=props)

    compile_options = props.list_of("angle_extra_cflags") + props.list_of("angle_extra_cflags_cc")
    link_options = props.list_of("angle_extra_ldflags")
    if args.platform in ("ios", "mac"):
        # ld64 不认 GNU ld / lld 专用参数
        link_options = [o for o in link_options
                        if not o.startswith("-fuse-ld=")
                        and not o.startswith("-Wl,--")]
    elif args.platform == "linux" and not shutil.which("ld.lld"):
        link_options = [o for o in link_options
                        if o != "-fuse-ld=lld" and o != "-flto=thin"
                        and not o.startswith("-Wl,--lto")]

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    lines = write_cmake(args.out, targets, includes, defines, libs,
                        args.platform, args.arch, args.mode,
                        program_version_inputs=extra.get("program_version_inputs"),
                        compile_options=compile_options,
                        link_options=link_options,
                        use_cxx23=props.bool("use_cxx23", False))

    print(f"[gen_cmake] 已生成 {args.out} ({lines} 行)")
    for name, files in targets.items():
        print(f"  {name:16s} {len(files):5d} 个源文件")
    print(f"  include 目录     {len(includes)}")
    print(f"  编译宏           {len(defines)}")
    print(f"  编译选项         {len(compile_options)}")
    print(f"  链接选项         {len(link_options)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
