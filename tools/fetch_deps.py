#!/usr/bin/env python3
"""ANGLE 依赖拉取器 —— 替代 gclient。

gclient 会把 chromium 全家桶（src、buildtools、tools/*、dawn、swiftshader、
mesa、CL-CTS……）统统拉下来，其中绝大部分当前配置根本用不到，而且 googlesource
在部分网络环境下不可达。

本脚本只做三件事：
  1. 解析 .gitmodules，按 gclient-condition 过滤出当前构建真正需要的子模块；
  2. 把 googlesource URL 映射到 GitHub 镜像（同一套 commit SHA，可直接复用
     submodule 里 pinned 的 revision，无需重新对齐版本）；
  3. 按 pinned SHA 做浅克隆，只取需要的那一层。

用法：
    python3 tools/fetch_deps.py                 # 按默认配置拉取
    python3 tools/fetch_deps.py --list          # 只列出将要拉取的内容
    python3 tools/fetch_deps.py --force          # 已存在的也重新对齐 SHA
"""

import argparse
import configparser
import os
import re
import subprocess
import sys
import urllib.parse

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
GITMODULES = os.path.join(REPO_ROOT, ".gitmodules")

# ---------------------------------------------------------------------------
# googlesource -> GitHub 映射
#
# chromium.googlesource.com/external/github.com/<org>/<repo> 就是 <org>/<repo>
# 在 GitHub 上的镜像，两者 commit SHA 完全一致，所以 submodule 里 pinned 的
# revision 可以直接复用，不需要重新对齐版本。
# ---------------------------------------------------------------------------
EXTERNAL_GITHUB_RE = re.compile(
    r"^https://chromium\.googlesource\.com/external/github\.com/(?P<path>.+?)(?:\.git)?$"
)

# chromium 自有的 fork 没有直接的 GitHub 镜像，但 chromium-full-mirror 组织
# 里有一整套逐仓镜像：
#   chromium.googlesource.com/chromium/src/third_party/abseil-cpp
#     -> github.com/chromium-full-mirror/chromium_src_third_party_abseil-cpp
#   chromium.googlesource.com/chromium/src/build
#     -> github.com/chromium-full-mirror/chromium_src_build
# 该组织镜像保留原始 commit SHA，可直接复用 submodule 里 pinned 的 revision。
CHROMIUM_FULL_MIRROR = "https://github.com/chromium-full-mirror/"


def _chromium_full_mirror_url(path):
    """chromium/src/<path> -> chromium-full-mirror/chromium_src_<path with _>."""
    flat = path.replace("/", "_")
    return f"{CHROMIUM_FULL_MIRROR}chromium_src_{flat}.git"


# swiftshader / dawn / vulkan-deps 等独立 googlesource 仓库的 GitHub 对应
GITHUB_HOST_REPOS = {
    "https://swiftshader.googlesource.com/SwiftShader": "https://github.com/google/swiftshader.git",
    "https://dawn.googlesource.com/dawn": "https://github.com/google/dawn.git",
    "https://chromium.googlesource.com/vulkan-deps": "https://github.com/google/vulkan-deps.git",
    "https://chromium.googlesource.com/catapult": "https://github.com/google/catapult.git",
}

# 默认不拉的子模块：当前配置用不上的后端与工具链。
# 与 .github/workflows/build.yml + out/args.gn.in 的默认后端集合保持一致：
#   Vulkan / GL / GLSL / ESSL 开；Metal / D3D11 / Null / WebGPU / OpenCL /
#   SwiftShader 关。
DEFAULT_EXCLUDES = {
    # WebGPU 后端
    "third_party/dawn",
    "third_party/perfetto",
    # OpenCL 后端
    "third_party/OpenCL-CTS/src",
    "third_party/OpenCL-Docs/src",
    "third_party/OpenCL-ICD-Loader/src",
    "third_party/clspv/src",
    # SwiftShader（仅测试/Null 后端用）
    "third_party/SwiftShader",
    # Mesa / Linux 图形栈（ANGLE 走 Vulkan，不依赖）
    "third_party/mesa/src",
    "third_party/meson",
    "third_party/libdrm/src",
    "third_party/llvm/src",
    # Chromium 工具链与测试设施
    "tools/clang",
    "tools/mb",
    "tools/md_browser",
    "tools/memory",
    "tools/perf",
    "tools/protoc_wrapper",
    "tools/valgrind",
    "tools/win",
    "tools/python",
    "tools/rust",
    "tools/android",
    "testing",
    "third_party/android_build_tools",
    "third_party/android_deps",
    "third_party/android_platform",
    "third_party/android_sdk",
    "third_party/ijar",
    "third_party/flatbuffers/src",
    "third_party/requests/src",
    "third_party/cpu_features/src",
    "third_party/libpng/src",
    "third_party/colorama/src",
    # NDK 自带 libc++/libc++abi/libunwind，不必用 chromium 的
    "third_party/libc++/src",
    "third_party/libc++abi/src",
    "third_party/libunwind/src",
    "third_party/llvm-libc/src",
    # Rust 运行时：ANGLE 核心不需要（.gn 里 enable_rust 只影响 Dawn/PartitionAlloc）
    "third_party/rust",
    # PartitionAlloc：ANGLE 默认用 ska::flat_hash_map，不强制启用
    "third_party/partition_alloc",
    # 格式化工具，编译不需要
    "third_party/clang-format/script",
    # 测试设施（dEQP / CTS）
    "third_party/VK-GL-CTS/src",
    "third_party/gles1_conform",
    "third_party/googletest/src",
    # Vulkan 调试/验证工具，运行时不需要
    "third_party/vulkan-tools/src",
    "third_party/vulkan-validation-layers/src",
    "third_party/lunarg-vulkantools/src",
    # 可选依赖：拉取成本高（大仓库 / 完整历史），当前构建不需要。
    #   - OpenGL-Registry：GL 扩展头，ANGLE 自带 include/GLES2/gl2ext_angle.h 已够用
    #   - VulkanMemoryAllocator：可选的 VMA 分配器，ANGLE 有内置分配器
    #   - vulkan-validation-layers / vulkan-tools：调试用
    "third_party/OpenGL-Registry/src",
    # 注意：vulkan_memory_allocator 不能排除 —— Vulkan 后端的
    # vk_mem_alloc_wrapper.cpp 无条件 include <vk_mem_alloc.h>。

    # X11 / Wayland（Android 构建不需要）
    "third_party/wayland/src",
    "third_party/wayland-protocols/src",
    # 平台无关的小工具
    "third_party/cherry",
    "third_party/Python-Markdown",
    "third_party/jinja2",
    "third_party/markupsafe",
    "third_party/jsoncpp",
    "third_party/catapult",
    "third_party/gles1_conform",
    "third_party/depot_tools",
    "third_party/vulkan-deps",
}


def parse_gitmodules(path):
    """解析 .gitmodules，返回 {submodule_path: {url, gclient-condition}}。"""
    if not os.path.exists(path):
        sys.exit(f"[fetch] 找不到 {path}")
    parser = configparser.ConfigParser()
    # .gitmodules 的 section 名含 '/', configparser 默认不允许
    parser = configparser.ConfigParser()
    with open(path, encoding="utf-8") as fh:
        parser.read_string(fh.read())
    mods = {}
    for section in parser.sections():
        if not section.startswith("submodule "):
            continue
        name = section[len("submodule ") :]
        # configparser 会保留 section 名里的引号
        name = name.strip().strip("\"'")
        mods[name] = {
            "url": parser.get(section, "url", fallback=""),
            "condition": parser.get(section, "gclient-condition", fallback=""),
        }
    return mods


# googlesource 的 external/github.com/llvm/llvm-project/<subdir> 在 GitHub 上是
# llvm-project monorepo 的子目录，不是独立仓库。这类路径无法直接 clone，
# 只能整仓 clone 后 sparse-checkout 对应子目录，且 commit SHA 属于 monorepo
# 的历史。见 LLVM_MONOREPO_SUBPATHS。
LLVM_MONOREPO_SUBPATHS = {
    "llvm/llvm-project/clang/tools/clang-format": "clang/tools/clang-format",
    "llvm/llvm-project/libcxx": "libcxx",
    "llvm/llvm-project/libcxxabi": "libcxxabi",
    "llvm/llvm-project/libc": "libc",
    "llvm/llvm-project/libunwind": "libunwind",
}

LLVM_MONOREPO_URL = "https://github.com/llvm/llvm-project.git"


def googlesource_mirror_url(url):
    """GitHub URL → chromium 的 external/github.com 镜像（GitHub 缺 commit 时用）。"""
    m = re.match(r"https://github\.com/([^/]+)/([^/]+?)(?:\.git)?$", url.strip())
    if not m:
        return None
    return (f"https://chromium.googlesource.com/external/github.com/"
            f"{m.group(1)}/{m.group(2)}")


def map_url_to_github(url):
    """把 googlesource URL 映射到 GitHub。返回 (github_url, is_github)。"""
    url = url.strip()
    m = EXTERNAL_GITHUB_RE.match(url)
    if m:
        path = m.group("path")
        if path.endswith(".git"):
            path = path[:-4]
        # llvm-project 是 monorepo，子目录不是独立仓库
        if path.startswith("llvm/llvm-project/"):
            return LLVM_MONOREPO_URL, True
        return f"https://github.com/{path}.git", True

    # chromium/src/<path> -> chromium-full-mirror 逐仓镜像
    if url.startswith("https://chromium.googlesource.com/chromium/src/"):
        path = url[len("https://chromium.googlesource.com/chromium/src/") :]
        if path.endswith(".git"):
            path = path[:-4]
        return _chromium_full_mirror_url(path), True

    # chromium/tools/<path>
    if url.startswith("https://chromium.googlesource.com/chromium/tools/"):
        path = url[len("https://chromium.googlesource.com/chromium/tools/") :]
        if path.endswith(".git"):
            path = path[:-4]
        return f"{CHROMIUM_FULL_MIRROR}chromium_tools_{path.replace('/', '_')}.git", True

    # 独立 googlesource 仓库
    for host, gh in GITHUB_HOST_REPOS.items():
        if url.startswith(host):
            return gh, True

    return url, False


def evaluate_condition(condition, platform, arch, mode):
    """极简 gclient-condition 求值。

    只处理 .gitmodules 里实际出现的几种形式，不追求完备；无法判定时返回 True
    （宁可多拉也不要漏）。
    """
    cond = condition.strip()
    if not cond:
        return True
    for clause in cond.split(" and "):
        clause = clause.strip()
        negate = clause.startswith("not ")
        if negate:
            clause = clause[4:].strip()
        if clause == "build_with_chromium":
            val = False
        elif clause == "checkout_android":
            val = platform == "android"
        elif clause == "checkout_linux":
            val = platform == "linux"
        elif clause == "checkout_mac":
            val = platform == "mac"
        elif clause == "checkout_win":
            val = platform == "win"
        elif clause == "checkout_ios":
            val = platform == "ios"
        elif clause == "checkout_angle_dawn_deps":
            val = False
        elif clause == "checkout_angle_cl_deps":
            val = False
        elif clause == "checkout_angle_mesa":
            val = False
        elif clause == "checkout_angle_partition_alloc":
            val = False
        elif clause.startswith("host_os == "):
            val = clause.split("==")[1].strip().strip("\"") == "linux"
        else:
            # 未知条件：保守处理，带 not 的按 False（多拉无害），其他按 True
            val = not negate
            if negate:
                continue
            continue
        if negate:
            val = not val
        if not val:
            return False
    return True


def pinned_sha(submodule_path):
    """从主仓库索引里取 submodule pinned 的 commit SHA。"""
    try:
        out = subprocess.check_output(
            ["git", "ls-tree", "HEAD", "--", submodule_path],
            cwd=REPO_ROOT,
            text=True,
            stderr=subprocess.DEVNULL,
        ).strip()
    except subprocess.CalledProcessError:
        return None
    if not out:
        return None
    # 形如: "160000 commit <sha>\t<path>"
    line = out.splitlines()[0]
    parts = line.split()
    if len(parts) >= 3 and parts[0] == "160000":
        return parts[2]
    return None


def already_ok(submodule_path, sha):
    """判断 submodule 是否已检出到正确 SHA。

    注意：目录存在不等于 submodule 已初始化。git submodule 的工作目录里
    会有一个 .git 文件（指向 .git/modules/...）；只有普通目录（比如之前
    手动往里塞过文件）说明没初始化过。
    """
    full = os.path.join(REPO_ROOT, submodule_path)
    git_path = os.path.join(full, ".git")
    if not os.path.exists(git_path):
        return False
    try:
        cur = subprocess.check_output(
            ["git", "rev-parse", "HEAD"], cwd=full, text=True, stderr=subprocess.DEVNULL
        ).strip()
    except subprocess.CalledProcessError:
        return False
    return cur == sha


def clone_submodule(submodule_path, url, sha, force):
    """用 git submodule 原生命令拉取。

    比手工 git init + remote add 可靠：
      * 自动复用 .git/modules 里的缓存（增量更新）；
      * 自动处理 submodule 的 .git 文件（指向 .git/modules/...）；
      * 自动对齐到索引里 pinned 的 SHA。

    URL 通过改写 .gitmodules 换成 GitHub 镜像。
    """
    env = dict(os.environ)
    env.setdefault("GIT_TERMINAL_PROMPT", "0")

    full = os.path.join(REPO_ROOT, submodule_path)

    # 1) 已经就位且 SHA 正确 —— 跳过
    if already_ok(submodule_path, sha):
        print(f"[skip] {submodule_path} 已是 {sha[:10]}")
        return True

    # 2) 目录存在但不是有效 submodule（手动塞过文件 / 空目录）—— 清理
    if os.path.exists(full):
        if not os.path.exists(os.path.join(full, ".git")):
            print(f"[clean] {submodule_path}: 目录不是有效 submodule，重置")
            subprocess.run(["rm", "-rf", full], check=True)
        elif force:
            print(f"[reset] {submodule_path}")
            subprocess.run(["rm", "-rf", full], check=True)

    # 3) 让 submodule 的 origin 指向 GitHub 镜像
    r = subprocess.run(
        ["git", "config", "--file", ".gitmodules",
         f"submodule.{submodule_path}.url", url],
        cwd=REPO_ROOT, env=env, capture_output=True, text=True,
    )
    if r.returncode != 0:
        print(f"[warn] {submodule_path}: 改写 URL 失败 {r.stderr.strip()[:120]}")
        return False

    # 4) 初始化并检出到 pinned SHA
    #    git submodule update --depth 1 拿不到「任意 SHA」（服务器要 allow-reachable
    #    SHA 才能 fetch），所以这里手工做：复用 .git/modules 缓存 -> fetch 特定 SHA
    #    -> checkout。
    print(f"[fetch] {submodule_path} <- {url} @ {sha[:10]}")
    mod_dir = os.path.join(REPO_ROOT, ".git", "modules", submodule_path)

    # 4a. 准备 submodule 的 git 目录（优先复用缓存）
    if not os.path.exists(mod_dir):
        os.makedirs(mod_dir, exist_ok=True)
        subprocess.run(["git", "init", "-q", "--bare", mod_dir], check=True,
                       env=env, capture_output=True)
    subprocess.run(["git", "-C", mod_dir, "remote", "add", "origin", url],
                   env=env, capture_output=True)
    subprocess.run(["git", "-C", mod_dir, "config", "remote.origin.url", url],
                   env=env, capture_output=True)

    # 4b. fetch 特定 SHA（失败则浅克隆全部）
    #     清理上次中断留下的 lock 文件
    for lock in ("shallow.lock", "index.lock", "HEAD.lock"):
        lp = os.path.join(mod_dir, lock)
        if os.path.exists(lp):
            os.remove(lp)
    got = subprocess.run(
        ["git", "-C", mod_dir, "fetch", "--depth", "1", "origin", sha],
        env=env, capture_output=True, text=True,
    )
    if got.returncode != 0:
        got = subprocess.run(
            ["git", "-C", mod_dir, "fetch", "--depth", "50", "origin"],
            env=env, capture_output=True, text=True,
        )
        if got.returncode != 0:
            print(f"[fail] {submodule_path}: {got.stderr.strip()[:200]}")
            return False

    # 4c. 在工作目录里 checkout 到目标 SHA
    # 复用缓存：把工作目录的 gitdir 指向 .git/modules/<path>
    # （注意：.git 必须写成「文件」，不能是目录 —— git init 会自动创建目录，
    #  所以顺序是：先删掉 .git 目录，再写 .git 文件）
    dotgit = os.path.join(full, ".git")
    if os.path.isdir(dotgit):
        subprocess.run(["rm", "-rf", dotgit], check=True)
    os.makedirs(full, exist_ok=True)
    with open(dotgit, "w") as fh:
        fh.write(f"gitdir: {os.path.relpath(mod_dir, full)}\n")
    # 裸仓库（core.bare=true）不能直接当 worktree 用；改成非 bare 并绑定工作目录。
    subprocess.run(["git", "-C", mod_dir, "config", "core.bare", "false"],
                   env=env, capture_output=True)
    subprocess.run(["git", "-C", mod_dir, "config", "core.worktree",
                    os.path.relpath(full, mod_dir)],
                   env=env, capture_output=True)
    co = subprocess.run(["git", "-C", full, "checkout", "-q", "-f", sha],
                        env=env, capture_output=True, text=True)
    if co.returncode != 0:
        print(f"[fail] {submodule_path}: checkout 失败 {co.stderr.strip()[:200]}")
        return False
    if not already_ok(submodule_path, sha):
        cur = subprocess.run(["git", "-C", full, "rev-parse", "HEAD"], env=env,
                              capture_output=True, text=True).stdout.strip()
        print(f"[fail] {submodule_path}: 期望 {sha[:10]}，实际 {cur[:10]}")
        return False

    if not already_ok(submodule_path, sha):
        print(f"[warn] {submodule_path}: SHA 不匹配（需 {sha[:10]}），沿用当前版本")
        return True
    print(f"[ok] {submodule_path} @ {sha[:10]}")
    return True
def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--platform", default="android", choices=["android", "linux", "ios"])
    ap.add_argument("--arch", default="arm64", choices=["arm64", "arm64e", "arm32", "x86", "x86_64"])
    ap.add_argument("--mode", default="release", choices=["release", "debug", "fastdebug"])
    ap.add_argument("--force", action="store_true", help="已存在的 submodule 也强制重置")
    ap.add_argument("--list", action="store_true", help="只列出计划，不执行")
    ap.add_argument("--include", default="", help="逗号分隔，额外强制包含的 submodule")
    args = ap.parse_args()

    mods = parse_gitmodules(GITMODULES)
    extra = {p.strip() for p in args.include.split(",") if p.strip()}

    selected = []
    for path, info in sorted(mods.items()):
        if path in DEFAULT_EXCLUDES and path not in extra:
            continue
        if not evaluate_condition(info["condition"], args.platform, args.arch, args.mode):
            continue
        sha = pinned_sha(path)
        if sha is None:
            print(f"[skip] {path}: 索引中无 pinned SHA")
            continue
        url, is_gh = map_url_to_github(info["url"])
        selected.append((path, url, sha, is_gh))

    print(f"=== 计划拉取 {len(selected)} 个 submodule "
          f"(platform={args.platform} arch={args.arch} mode={args.mode}) ===")
    for path, url, sha, is_gh in selected:
        tag = "github" if is_gh else "gs   "
        print(f"  [{tag}] {path:44s} {sha[:10]}  {url}")

    if args.list:
        return 0

    ok = failed = skipped = 0
    for path, url, sha, is_gh in selected:
        if clone_submodule(path, url, sha, args.force):
            ok += 1
            continue
        # GitHub 上找不到该 pinned SHA 时，回退到 chromium 的 external/github.com 镜像
        mirror = googlesource_mirror_url(url)
        if mirror and clone_submodule(path, mirror, sha, args.force):
            print(f"[mirror] {path}: GitHub 缺该 commit，改用 chromium 镜像")
            ok += 1
        else:
            failed += 1
    print(f"\n=== 完成: 成功 {ok}, 失败 {failed} ===")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
