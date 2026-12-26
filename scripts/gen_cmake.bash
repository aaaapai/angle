#!/usr/bin/env bash
# 兼容入口：生成器已重写为 Python 实现（scripts/gen_cmake.py）。
# 保留此文件仅用于兼容旧的调用方式。
set -e
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
exec python3 "$SCRIPT_DIR/gen_cmake.py" "$@"
