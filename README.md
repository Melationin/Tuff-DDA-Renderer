# Tuff-DDA-Renderer

[![Release](https://img.shields.io/github/v/release/Melationin/Tuff-DDA-Renderer)](https://github.com/Melationin/Tuff-DDA-Renderer/releases)
[![License: MIT](https://img.shields.io/badge/License-MIT-blue.svg)](LICENSE)
[![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)]()
[![Vulkan 1.3](https://img.shields.io/badge/Vulkan-1.3%20Compute-red.svg)]()

高性能独立 Minecraft 投影（`.litematic` / `.schem` / `.nbt`）离线渲染器，基于 **Vulkan 1.3 Compute DDA + 8× MSAA 硬件实例化实体/告示牌管线**，同时内置**零显存纯 CPU 后端**与**蒙特卡洛路径追踪（GI + PBR + SVGF / Intel OIDN）**。

---

## 核心特性

- **极速流式投影加载**
  - 支持 `.litematic`（含多段拼接 RFC 1952 Gzip 流，可流式跳过数 GB NBT 负载）、`.schem`、`.nbt`。
  - 基于静态链接 `zlib-ng`（AVX2/SSE4.2）的内存原生 PNG 解码与 Y-Section 并行区域切分，加载大型投影无需解包到磁盘。
- **Vulkan 1.3 分层 DDA 光线步进（4K / 8K / 16K+ 低显存流式直出）**
  - 64×64×64 粗粒度掩码 + 16×16×16 区块砖块 + 4×4×4 位图跳过，支持分带（row-band）流式编码 PNG，16K 分辨率下也能保持极低显存与内存占用。
  - **三档默认画质预设**：`fast`（4 spp）、`balanced`（自适应 `4 → 16 → 64 spp` Sobol+Tent）、`ultra`（自适应 `16 → 64 → 256 spp` 8-bit Sobol+Tent），另支持 `--ssaa 1 --smaa`（3-Pass Depth+Color 解析式 SMAA）。
- **全量原版实体与高清告示牌**
  - 内置 124 种 Minecraft 1.20.1 原版实体网格模型与 8× MSAA + Alpha-to-Coverage + 16× 各向异性过滤硬件实例化渲染管线。
  - 告示牌支持高清点阵字体（含中文 CJK 与 ASCII 字形）。
- **GPU 蒙特卡洛路径追踪（`--pathtrace` / `--pt`）**
  - 支持全局光照（GI）、PBR 材质、混合局部/全局光源重要性采样（RIS + MIS）、太阳软阴影与 ACES Filmic 色调映射。
  - 支持 **Intel OIDN 2.5**（CUDA/CPU 神经网络降噪）、内置 **GPU SVGF A-Trous 小波降噪** 与无降噪原始输出（`--denoiser oidn|svgf|none`），并可导出线性 HDR / Albedo / Normal / Depth AOV（`.exr` / `.png`）。
- **纯 CPU 零显存后端（`--cpu`）**
  - 延迟加载 `vulkan-1.dll` 与 `OpenImageDenoise.dll`，在无独立显卡或未安装 Vulkan 驱动的环境中加 `--cpu` 即可运行。
- **单文件便携分发**
  - 全部 9 个 SPIR-V 着色器直接内嵌于 `tuff_dda_render.exe` 资源段中，无需额外 `shaders/` 目录。

---

## 快速开始（使用 Release 二进制）

1. 前往 [Releases](https://github.com/Melationin/Tuff-DDA-Renderer/releases) 下载 `Tuff-DDA-Renderer-v1.0.0-win64.zip` 并解压。
2. 准备任意版本的原版 Minecraft 客户端 `.jar`（本仓库与 Release **不包含** Mojang 原版资源文件）：
   - 将原版 `.jar` 放到 `tuff_dda_render.exe` 同目录，或通过 `--jar <client.jar>` 指定，或保持 `%APPDATA%\.minecraft` 中存在默认版本目录即可自动识别。
3. **拖放渲染**：直接将 `.litematic` / `.schem` / `.nbt` 文件拖到对应的 `.bat` 脚本上（默认输出东南 `_SE.png` 与西北 `_NW.png` 两个视角）：
   - 4K：`极速_东南西北.bat` / `平衡_东南西北.bat` / `极致_东南西北.bat`
   - 16K：`极速_东南西北_16K.bat` / `平衡_东南西北_16K.bat` / `极致_东南西北_16K.bat`

> **关于 OIDN 神经网络降噪**：仅在使用 `--pathtrace --denoiser oidn` 时需要将 Intel OIDN 2.5 运行库放在 `exe` 同目录或 `oidn/` 子目录中；若缺失则自动无缝回退至内置 GPU SVGF 降噪，不影响 DDA、CPU 与路径追踪的正常使用。

---

## 命令行常用示例

```bat
:: 1. 默认平衡档输出单张 4K（自动识别同目录或 .minecraft 中的 .jar）
tuff_dda_render.exe "建筑.litematic" -o "out.png"

:: 2. 单次加载同时输出东南 (_SE) 与西北 (_NW) 两张图
tuff_dda_render.exe "建筑.litematic" --2corners "out_dir\建筑"

:: 3. 单次加载输出四角 (_NE/_NW/_SW/_SE)
tuff_dda_render.exe "建筑.litematic" --4corners "out_dir\建筑"

:: 4. 指定画质档位 / 1 spp + SMAA
tuff_dda_render.exe "建筑.litematic" -q fast -o "fast.png"
tuff_dda_render.exe "建筑.litematic" -q ultra -o "ultra.png"
tuff_dda_render.exe "建筑.litematic" --ssaa 1 --smaa -o "smaa.png"

:: 5. 正交投影 + 世界 Y 剖面裁切 + 太阳阴影
tuff_dda_render.exe "红石.litematic" --ortho --slice 0:30 --shadow -o "slice.png"

:: 6. 纯 CPU 零显存渲染
tuff_dda_render.exe "建筑.litematic" --cpu --size 1920x1080 -o "cpu.png"

:: 7. 蒙特卡洛路径追踪（黄昏光照 + 64 spp）
tuff_dda_render.exe "建筑.litematic" --pt --spp 64 --time 0.48 -o "pt_sunset.png"
```

---

## 全部命令行参数

| 分类 | 参数 | 说明 |
|---|---|---|
| **输入输出** | `<file>` | 投影文件（`.litematic` / `.schem` / `.nbt`） |
| | `-o`, `--out <out.png>` | 单视角输出 PNG（省略时默认 `<输入同名>.png`） |
| | `--2corners`, `--se-nw <prefix>` | 单次加载输出东南 `_SE.png` + 西北 `_NW.png` |
| | `--4corners <prefix>` | 单次加载输出四角 `_NE/_NW/_SW/_SE.png` |
| | `--jar <client.jar>` | 指定原版资源 JAR（省略时自动探测 exe 目录、当前目录、`%APPDATA%\.minecraft`） |
| **引擎与尺寸** | `--backend <gpu\|cpu>` / `--cpu` | 渲染后端，默认 `gpu`（Vulkan 1.3） |
| | `--size <WxH>` / `--width` / `--height` | 输出分辨率 `64..65536`，默认 `3840x2160` |
| | `--max-ram <MB>` | 内存预算上限（默认 `4096` MB，`0` 为不限制） |
| **画质与抗锯齿** | `-q`, `--quality <fast\|balanced\|ultra>` | 三档预设，默认 `balanced`（`4→16→64 spp`） |
| | `--ssaa <1\|2\|4\|8\|16>` | 手动固定超采样倍数（不加 `--adaptive` 时关闭自适应） |
| | `--adaptive` | 手动开启 GPU 2-Pass 自适应超采样 |
| | `--smaa` | 开启轻量 3-Pass Depth+Color 解析式 SMAA（适合配 `--ssaa 1`） |
| **相机与裁切** | `--fov <1..140>` | 垂直视场角（默认 `28.0`°） |
| | `--pitch <-85..85>` | 俯仰角（默认 `-27.5`°） |
| | `--yaw <deg>` | 单视角方位角（默认 `45.0`° = NE；`SE=-45`，`NW=135`，`SW=-135`） |
| | `--ortho` | 平行正交投影（零透视畸变） |
| | `--slice <minY:maxY\|Y>` | 世界 Y 坐标剖面裁切 |
| | `--camera <x,y,z,yaw,pitch>` | 手动覆盖相机位姿（`yaw,pitch` 单位为弧度） |
| **光照与介质** | `--shadow` | DDA 模式太阳光硬阴影（默认关） |
| | `--volumetric` | 水/玻璃 Beer-Lambert 均匀体积吸收 |
| | `--time <0..1>` | 昼夜时间（`0.25` 正午，`0.48` 黄昏，`0.75` 夜晚） |
| | `--sun <azDeg,elDeg>` | 自定义太阳方位角与仰角（度） |
| **路径追踪** | `--pathtrace`, `--pt` | 开启 GPU 蒙特卡洛路径追踪（GI + PBR + 软阴影） |
| | `--spp <N>` / `--bounces <1..8>` / `--exposure <F>` | 采样数（默认 `48`）、反弹次数（默认 `4`）、曝光（默认 `1.0`） |
| | `--denoiser <oidn\|svgf\|none>` / `--no-denoise` | 降噪器（默认 `oidn`，缺失 OIDN 运行库时自动回退 `svgf`） |
| | `--dump-aovs <prefix>` | 导出降噪前 HDR / Albedo / Normal / Depth（`.exr`/`.png`） |

---

## 从源码编译（Windows）

### 依赖环境
- **OS / 编译器**：Windows 10/11 + Visual Studio 2022（MSVC，支持 C++20）
- **构建工具**：CMake ≥ 3.20
- **Vulkan SDK**：1.3+（需设置 `VULKAN_SDK` 环境变量，提供 Vulkan 头文件/库、GLM、VMA 与 `glslc`）
- **压缩库**：`zlib-ng`（推荐，x64 静态库）或标准 `ZLIB`
- **可选神经网络降噪**：[Intel Open Image Denoise (OIDN) 2.x](https://www.openimagedenoise.org/)（通过 `-DOIDN_ROOT=<path>` 指定）

### 编译步骤

```bat
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
:: 如需启用 OIDN：
:: cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release -DOIDN_ROOT="C:\path\to\oidn-2.x.x64.windows"

cmake --build build -j
```

编译产物位于 `build/tuff_dda_render.exe`（与静态库 `dda_renderer_lib`，接口头文件见 [include/dda_renderer/api.hpp](include/dda_renderer/api.hpp)）。

---

## 项目结构

```text
.
├── CMakeLists.txt
├── LICENSE
├── README.md
├── include/dda_renderer/   # 对外 C++ API 头文件
├── shaders/                # Vulkan 1.3 Compute / Graphics GLSL 着色器（编译为 SPIR-V 并内嵌 exe）
└── src/                    # 流式投影解析、贴图/模型烘焙、实体网格化、GPU/CPU 渲染后端与 CLI
```

---

## 开源协议与声明

- 本项目源码基于 [MIT License](LICENSE) 开源。
- **Minecraft 资源声明**：本仓库不包含任何 Mojang / Microsoft 版权的 Minecraft 游戏资源（方块贴图、模型等），渲染时需由用户自行提供合法的原版客户端 `.jar`。
