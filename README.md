# TuffMC Standalone DDA Renderer (`tuff_dda_render.exe`)

高性能独立 Minecraft 投影（`.litematic` / `.schem` / `.nbt`）离线渲染器，基于 **Vulkan 1.3 Compute DDA + 8× MSAA 实例化实体/告示牌管线**（同时内置零显存纯 CPU 后端与蒙特卡洛路径追踪模式）。

---

## 目录说明

```text
dist/
├── tuff_dda_render.exe      # 约 2.55 MB 极简单文件可执行程序（已内嵌全部 9 个 SPIR-V 着色器）
├── 26.2优化.jar             # Minecraft 原版客户端资源 JAR（方块贴图与模型，自动识别）
├── 极速_东南西北.bat        # 4K 拖放脚本（极速档 4 spp，输出 _SE.png + _NW.png）
├── 平衡_东南西北.bat        # 4K 拖放脚本（平衡档 4→16→64 spp，输出 _SE.png + _NW.png）
├── 极致_东南西北.bat        # 4K 拖放脚本（极致档 16→64→256 spp，输出 _SE.png + _NW.png）
├── 极速_东南西北_16K.bat    # 16K 拖放脚本（极速档 4 spp，输出 _16K_SE.png + _16K_NW.png）
├── 平衡_东南西北_16K.bat    # 16K 拖放脚本（平衡档 4→16→64 spp，输出 _16K_SE.png + _16K_NW.png）
├── 极致_东南西北_16K.bat    # 16K 拖放脚本（极致档 16→64→256 spp，输出 _16K_SE.png + _16K_NW.png）
├── README.md                # 本说明文档
└── oidn/                    # 【可选】Intel OIDN 2.5 神经网络降噪 DLL（仅 --pathtrace 需要）
```

> **单文件便携性**：
> - `tuff_dda_render.exe` **本身就是完整的单文件程序**（仅依赖 Windows 系统自带 DLL，已静态链接 CRT 与 `zlib-ng`，内嵌全部着色器，**无需 `shaders/` 文件夹**）。
> - 如果不需要路径追踪的 OIDN 神经网络降噪，删掉整个 `oidn/` 文件夹依然可以正常运行全部 DDA 渲染、纯 CPU 渲染以及路径追踪（自动无缝回退到内置 GPU SVGF 降噪）。
> - 如需在无独立显卡/未装 Vulkan 驱动的机器上运行，加 `--cpu` 即可使用纯 CPU 后端，不会弹窗报缺 `vulkan-1.dll`。

---

## 一、最简用法：拖放渲染（东南 + 西北）

1. 确保 `26.2优化.jar`（或任意其他版本的 Minecraft 原版 `.jar`）放在本目录中。
2. 按所需画质与分辨率，直接把一个或多个 `.litematic` / `.schem` / `.nbt` 文件拖动到对应脚本图标上：
   - **4K（`3840×2160`）**：`极速_东南西北.bat` / `平衡_东南西北.bat` / `极致_东南西北.bat`
   - **16K（`15360×8640`）**：`极速_东南西北_16K.bat` / `平衡_东南西北_16K.bat` / `极致_东南西北_16K.bat`
3. 会在原投影同目录自动输出两张图（16K 版本自动带 `_16K` 后缀，不会覆盖 4K 成图）：
   - `<原文件名>_SE.png` / `<原文件名>_16K_SE.png`（东南视角，`yaw = -45°`）
   - `<原文件名>_NW.png` / `<原文件名>_16K_NW.png`（西北视角，`yaw = 135°`）

---

## 二、三个默认画质档位（`-q` / `--quality`）

| 档位 | 命令参数（支持别名） | 采样方案 | 适用场景 | 4K 故宫参考（RTX 4060） |
|---|---|---|---|---|
| **极速档** | `-q fast`（`low`/`1`/`4`） | 固定 `4 spp`（`2×2` RGSS） | 快速批量预览 | ~`0.34 s` / `36.9 dB` |
| **平衡档（默认）** | `-q balanced`（`medium`/`high`/`2`/`64`） | 自适应 `4 → 16 → 64 spp`（Sobol+Tent） | 日常主力高清出图，消除屋顶摩尔纹 | ~`3.46 s` / `51.0 dB` |
| **极致档** | `-q ultra`（`max`/`3`/`256`） | 自适应 `16 → 64 → 256 spp`（8-bit Sobol+Tent） | 极清归档 / 超精细建筑与栏杆 | ~`13.3 s` / `57.4 dB` |

> 若追求极限速度（~`60 ms` 出 4K 图），可手动指定 `--ssaa 1 --smaa`（1 spp + 轻量 3-Pass Depth+Color SMAA 后处理）。

---

## 三、命令行常用示例

```bat
:: 1. 默认平衡档输出单张 4K（自动识别同目录 .jar）
tuff_dda_render.exe "建筑.litematic" -o "out.png"

:: 2. 单次加载同时输出东南(_SE)与西北(_NW)两张图
tuff_dda_render.exe "建筑.litematic" --2corners "out_dir\建筑"

:: 3. 单次加载输出四角（_NE/_NW/_SW/_SE）
tuff_dda_render.exe "建筑.litematic" --4corners "out_dir\建筑"

:: 4. 极速档 / 极致档 / 1 spp + SMAA
tuff_dda_render.exe "建筑.litematic" -q fast -o "fast.png"
tuff_dda_render.exe "建筑.litematic" -q ultra -o "ultra.png"
tuff_dda_render.exe "建筑.litematic" --ssaa 1 --smaa -o "smaa.png"

:: 5. 正交投影 + 剖面裁切 + 太阳阴影
tuff_dda_render.exe "红石.litematic" --ortho --slice 0:30 --shadow -o "slice.png"

:: 6. 纯 CPU 零显存渲染
tuff_dda_render.exe "建筑.litematic" --cpu --size 1920x1080 -o "cpu.png"

:: 7. 蒙特卡洛路径追踪（黄昏光照 + OIDN 神经网络降噪，需保留 oidn/ 文件夹）
tuff_dda_render.exe "建筑.litematic" --pt --spp 64 --time 0.48 -o "pt_sunset.png"
```

---

## 四、全部命令行参数一览

| 分类 | 参数 | 说明 |
|---|---|---|
| **输入输出** | `<file>` | 投影文件（`.litematic` / `.schem` / `.nbt`） |
| | `-o`, `--out <out.png>` | 单视角输出 PNG（省略时默认 `<输入同名>.png`） |
| | `--2corners`, `--se-nw <prefix>` | 单次加载输出东南 `_SE.png` + 西北 `_NW.png` |
| | `--4corners <prefix>` | 单次加载输出四角 `_NE/_NW/_SW/_SE.png` |
| | `--jar <client.jar>` | 指定原版资源 JAR（省略时依次查找 exe 同目录、当前目录、`%APPDATA%\.minecraft`） |
| **引擎与尺寸** | `--backend <gpu\|cpu>` / `--cpu` | 渲染后端，默认 `gpu`（Vulkan 1.3） |
| | `--size <WxH>` / `--width` / `--height` | 输出分辨率 `64..65536`，默认 `3840x2160` |
| | `--max-ram <MB>` | 内存预算上限（默认 `4096` MB，`0` 为不限制） |
| **画质与抗锯齿** | `-q`, `--quality <fast\|balanced\|ultra>` | 三档默认预设，默认 `balanced`（`4→16→64`） |
| | `--ssaa <1\|2\|4\|8\|16>` | 手动固定超采样倍数（不加 `--adaptive` 时关闭自适应） |
| | `--adaptive` | 手动开启自适应超采样（配合 `--ssaa 4/8/16`） |
| | `--smaa` | 开启轻量 3-Pass Depth+Color 解析式 SMAA（适合配 `--ssaa 1`） |
| **相机与裁切** | `--fov <1..140>` | 垂直视场角（默认 `28.0`°） |
| | `--pitch <-85..85>` | 俯仰角（默认 `-27.5`°） |
| | `--yaw <deg>` | 单视角方位角（默认 `45.0`° = NE；`SE=-45`，`NW=135`，`SW=-135`） |
| | `--ortho` | 平行正交投影（零透视畸变） |
| | `--slice <minY:maxY\|Y>` | 世界 Y 坐标剖面裁切 |
| | `--camera <x,y,z,yaw,pitch>` | 手动覆盖相机（`yaw,pitch` 单位为弧度） |
| **光照与介质** | `--shadow` | DDA 模式太阳光硬阴影（默认关） |
| | `--volumetric` | 水/玻璃 Beer-Lambert 均匀体积吸收 |
| | `--time <0..1>` | 昼夜时间（`0.25` 正午，`0.48` 黄昏，`0.75` 夜晚） |
| | `--sun <azDeg,elDeg>` | 自定义太阳方位角与仰角（度） |
| **路径追踪** | `--pathtrace`, `--pt` | 开启 GPU 蒙特卡洛路径追踪（GI + PBR + 软阴影） |
| | `--spp <1..4096>` / `--bounces <1..8>` / `--exposure <F>` | 采样数（默认 `48`）、反弹次数（默认 `4`）、曝光（默认 `1.0`） |
| | `--denoiser <oidn\|svgf\|none>` / `--no-denoise` | 降噪器（默认 `oidn`，缺失 `oidn/` 时自动回退 `svgf`） |
| | `--dump-aovs <prefix>` | 导出降噪前 HDR / Albedo / Normal / Depth（`.exr`/`.png`） |

---

## 五、关于 `oidn/` 可选组件

- `oidn/` 目录包含 Intel Open Image Denoise 2.5.1 运行库（支持 NVIDIA CUDA GPU 加速与 CPU 回退），**仅在使用 `--pathtrace` 且 `--denoiser oidn` 时加载**。
- 程序会自动在 `tuff_dda_render.exe` 同目录及 `oidn/` 子目录中搜索 `OpenImageDenoise.dll`。
- 若只分发纯 DDA 渲染工具，可直接删除 `oidn/` 目录，只保留 `tuff_dda_render.exe`（2.55 MB）、`.jar` 和 `.bat` 脚本即可。
