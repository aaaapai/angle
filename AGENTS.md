# AGENTS.md

本文件面向在本仓库工作的 AI 智能体。先读本文件，再动手；和用户当前明确指令冲突时，以用户指令为准。

## 1. 项目概览

- **项目**：ANGLE（Almost Native Graphics Layer Engine）定制 fork
- **主要用途**：在 Android/Linux/iOS 上为 Minecraft/启动器场景提供 Vulkan/GL/Metal 后端兼容性与性能优化。
- **语言/工具链**：C++23（部分脚本 Python 3 / Bash 3.2 兼容），Clang（Android NDK / LLVM libc++ / 系统 libc++ 均可能用到）。
- **构建体系**：已从 gclient + GN 迁移为 CMake，生成器为 `scripts/gen_cmake.py`（从 GN 定义与 `args.gn` 属性生成 `CMakeLists.txt`）。
- **分支模型（因兼容改动而分叉）**：`main` 已包含 CMake 构建链路；兼容性改动集中在 `feat/vulkan_caps_compat` 分支，另有 `feat/vulkan_submission`、`feat/gl_hotpath`、`feat/perf_tracker`、`feat/frontend_compat` 等专题分支，各自独立演进，不要跨分支乱 cherry-pick 或混改。
- **工作区可能停留在任意分支**：改 compat 前先确认当前分支；若不在 `feat/vulkan_caps_compat`，临时切过去完成提交后切回原分支，不要动其它分支上的提交或未跟踪文件。
- **兼容性归属（不要当 bug 改回去或随意跨分支扩散）**：
  - 兼容补丁（caps/CanSupport 对 Vulkan 1.1 设备放宽 + 通用模拟、Mesa desktop GL 深度纹理完整性行为、sampler border/point 兜底、multisample 兜底等）属于 `feat/vulkan_caps_compat`，其它分支不应混入或回滚；确需移植先与用户确认。
  - perf_tracker / ReleaseBenchmark 性能追踪在 `feat/perf_tracker` 专题分支开发，`main` / `feat/vulkan_caps_compat` 基线已移除相关代码（`ba429e8031`），不要误加回。
- **兼容策略（硬性要求，device-agnostic）**：
  - **禁止按设备型号做 quirk**：不要写 `vendorID`/`deviceID` 硬编码分支（如 Adreno 619 `0x5143/0x6010901` 阴影 workaround）。用户明确要求能力全模拟，设备型号限制会让模拟失去意义。
  - **按能力检测 + 对所有设备统一的模拟路径**：用 Vulkan feature bit、`Renderer::hasImageFormatFeatureBits()` 的 format feature、Vulkan core 内置能力来做 fallback，所有设备走同一套代码。
  - 只有 Vulkan 规范硬限制（如 `robustBufferAccess`、`vertexPipelineStoresAndAtomics`）在无合法替代路径时才保留 capability gate；这属于统一规范约束，不是设备限制，优先补真模拟而非一刀切放行。
  - 当前已确立的具体行为：depth/stencil 完整性遵循 Mesa desktop GL（`_mesa_is_texture_complete` / GL 4.6 §8.17），仅 stencil 采样保留 point-only 限制；`CLAMP_TO_BORDER` 用 core 内置 border color 模拟，仅任意颜色回退 `CLAMP_TO_EDGE`；空 SPIR-V 让 program 初始化失败，不伪造空 shader module。

## 2. 构建与验证命令（优先靠前使用）

### 2.1 本地构建

```bash
./local_build.bash                              # 交互式
./local_build.bash android arm64 release        # 参数式：平台 架构 模式
./local_build.bash linux x86_64 release
./local_build.bash ios arm64 release            # 需 macOS + Xcode
```

- 产物输出到仓库上级目录：`../build/<platform>-<arch>[-<mode>]`。
- 构建模式：`release` / `debug` / `fastdebug`（仅 android-arm64）。
- 依赖由 `scripts/gen_cmake.py` 从 GitHub 镜像按需拉取；默认 `ANGLE_LIBCXX_UNSTABLE=false`，开启用环境变量 `ANGLE_LIBCXX_UNSTABLE=true`。
- 仅生成构建文件：
  ```bash
  python3 scripts/gen_cmake.py --platform android --arch arm64 --mode release --out build/CMakeLists.txt
  ```
- NDK 默认路径：`/usr/local/lib/android/sdk/ndk`（可用 `NDK_ROOT` 覆盖）。本地默认 `JOBS=nproc+2`。

### 2.2 快速语法检查（本地无完整构建环境时）

优先只编译受影响文件，不做全量构建：

```bash
clang++ -std=gnu++23 -fsyntax-only -Weverything -fno-rtti -fno-exceptions \
  -DLIBANGLE_IMPLEMENTATION -DANGLE_ENABLE_VULKAN=1 -DANGLE_ENABLE_GLSL=1 \
  -DANGLE_ENABLE_ESSL=1 -DANGLE_VULKAN_ENABLED=1 -DANGLE_ENABLE_OPENGL=1 \
  -DUSE_ANGLE=1 -DANGLE_STATIC=0 \
  -I include -I src -I src/common/base \
  -I third_party/vulkan-headers/src/include -I third_party/spirv-headers/src/include \
  -I third_party/volk/src -I third_party/zlib -I third_party/vulkan_memory_allocator/include \
  -I src/third_party/volk/src -I src/common/third_party/xxhash/src \
  -DANGLE_VK_LAYERS_DIR=\"\" -DANGLE_VK_MOCK_ICD_JSON=\"\" \
  src/libANGLE/renderer/vulkan/CommandQueue.cpp
```

- **坑**：不要随手加 `-I src/libANGLE`、`-I src/common` 等子目录，否则其中的 `features.h` 会遮蔽系统 `<features.h>` 导致 glibc 头文件报错；只保留 `-I include -I src -I src/common/base` 和第三方路径即可。
- Android 专属代码可用 NDK clang 做 `-fsyntax-only`；无完整 NDK/CMake 环境时在总结里明确说明验证范围。
- **警告要修**：使用 `-Weverything` 检查，本次改动引入或触及的编译警告必须修复（优先改代码，不靠 `-Wno-*` 压制、不遗留），并在提交总结中说明处理结果。
- 生成文件（`*_autogen.cpp`、静态 builtin 表等）不要手改，使用对应生成脚本（如 `scripts/run_code_generation.py`、`gen_builtin_symbols.py`）。

## 3. 工作方式（硬性要求）

1. **抓主要矛盾，最小改动量**：只改与问题直接相关的文件，不做无关重构、不顺手格式化大段代码。
2. **先定位再动手**：优先使用专用搜索/读文件工具；查历史提交只用 `git show <hash> -- <path>` 看相关 hunk，避免全量 diff 和全量编译。
3. **速度与省上下文并重**：能 3 分钟内完成就压缩流程；为提速做的取舍要在回复里说明，做不到则说明原因。
4. **改完才检测，然后提交**：先完成修改 → 用 `-Weverything` 做语法/静态检查并修掉本次涉及的警告 → 提交（不要每改一行都编译）。
5. **每次交付必须总结**：
   - 改了什么、为什么；
   - 涉及哪些文件；
   - 如何验证、是否有报错；
   - 自查未决问题/风险，并尽量当场解决。
6. **提交规范**：`type(scope): 简述`，例如 `fix(vulkan): ...`、`fix(cmake): ...`、`feat(translator): ...`、`chore: ...`；一次提交只做一件事。不要提交构建产物、临时文件或未跟踪目录（如 `third_party/perfetto_sdk/`）。

## 4. 关键目录

- `src/libANGLE/renderer/vulkan/`：Vulkan 后端（提交队列、render pass 预算、缓存、perf 相关）。
- `src/libANGLE/renderer/gl/`、`metal/`：GL/Metal 后端。
- `src/compiler/translator/`：GLSL/ESSL 前端与 SPIR-V/MSL 生成。
- `src/libANGLE/`：前端状态、校验、FBO/纹理/governance。
- `src/common/`、`src/common/base/`：公共工具、平台适配、libvulkan loader、perf_tracker。
- `scripts/gen_cmake.py`、`local_build.bash`、`out/args.gn.in`、`.github/workflows/build-cmake.yml`：CMake 构建链路。
- `src/libANGLE/renderer/vulkan/ContextVk.{h,cpp}`、`vk_renderer.{h,cpp}`：性能/兼容改动高频区。

## 5. 已验证的常见坑

- **声明与实现同步**：跨分支 cherry-pick/合并后要检查头文件常量名与成员声明。曾出现 `CommandQueue.cpp` 仍用旧常量名、`ContextVk.h` 丢掉 `mRenderPassBatchBudget` 导致编译失败。
- **限额语义**：`CommandQueue` 使用 `kDefaultInFlightCommandsLimit` / `kDefaultMaxFinishedCommandsLimit`；自适应预算从 1 开始翻倍至 `kMaxRenderPassBatchBudget`（4），改动前先看头文件定义。
- **CMake 改动联动**：改 `gen_cmake.py` 参数或模式时同步 `local_build.bash` 和 `.github/workflows/build-cmake.yml` 的输入/分支逻辑。
- **兼容改动按分支隔离**：兼容性问题/补丁属于 `feat/vulkan_caps_compat`，在 `main` 等其它分支不要自行引入、回滚或扩大成全局放宽；性能改动避免一次混改多个变量。
- **错误 cherry-pick 会带入不存在的符号**：从其它分支 cherry-pick  compat 提交时曾带入 `mDualSourceBlendingActive`、`DIRTY_BIT_DUAL_SOURCE_BLEND`、`GetDualSourceBlendState`、5 参数 `InitShaderModule` 等当前分支不存在的符号，并误删 `setupDraw` 的早提交逻辑；compat 回退/重做后必须跑语法检查（`-fsyntax-only`）。
- **`angle::Result` 的失败值是 `Stop` 不是 `Error`**：本 fork 中 `angle::Result` 只有 `Continue` / `Stop`，写失败返回时用 `angle::Result::Stop`。
- **上游合并**：合并 google/angle 时保留本地兼容补丁与 CMake 构建链路，冲突解决后必须跑语法检查并记录取舍。

## 6. 边界

- ✅ **必须做**：先确认当前分支与工作区状态；保留用户已有未提交改动；改后检查语法并提交；回复中给出改动总结与风险说明。
- ⚠️ **先询问**：改变默认后端优先级/公共 ABI、大规模重构、revert 用户已有提交、`git push` 或改写历史。
- 🚫 **绝对禁止**：提交密钥/token/凭据文件（如 `github_token.txt`）；删除 `.git` 或用户未跟踪文件；在未确认时执行 `git reset --hard` / `git clean -fd` / force push。
