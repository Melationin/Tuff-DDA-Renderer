# TuffMC Standalone DDA Schematic Renderer (`dda_renderer`)

独立的 **纯 DDA 原理图离线渲染器**（C++20 静态库 + 极简 CLI），彻底剥离了光栅化管线、窗口/Swapchain、ImGui、LOD、在线世界生成与 MCA 存档读取，只保留：
- **流式并行投影加载**：`.litematic`（`zlib-ng` AVX2/SIMD 流式 GZip 解压 + 多线程并行解码、直出调色板位压缩稀疏砖块，无整包 3GB NBT 缓冲与重复打包）、`.schem`、`.nbt`
- **内存上限控制**：默认 **`4096 MB`（4 GB）** 内存预算（`--max-ram <MB>` / `RenderOptions::memoryLimitMB`，背压限流 + 实时预算保护）
- **原版资源**：直接读取 Minecraft 客户端 `.jar` 贴图、Mipmap 与精确 3D `BakedQuad` 模型（红石元件/斜插火把/原版玻璃同色剔除）
- **双后端 DDA + GPU 蒙特卡洛路径追踪（`feat/path-tracing`）**：
  - `--backend gpu`（默认）：无窗口 Vulkan 1.3 Compute DDA（1080 行条带流式输出，支持 4K/8K/16K/32K/64K）
  - `--backend cpu`：纯 CPU 多线程 DDA（`0 MB` 显存、不初始化 Vulkan）
  - `--pathtrace`（`--pt`）：物理 PBR 材质 + 自发光全局光照 + 彩色玻璃透射阴影 + 水面微浪 Fresnel 反射 + 边缘保持 À-Trous 降噪 + ACES Filmic 色调映射

## 命令行示例

```powershell
# 1. 最简：渲染单张 4K（默认 GPU DDA, FOV=28°, Pitch=-27.5°, 2x2 SSAA, 内存上限 4096 MB）
tuff_dda_render.exe "建筑.litematic" -o "out.png" --jar "26.2优化.jar"

# 2. 四角鸟瞰图（输出 _NE/_NW/_SW/_SE.png）
tuff_dda_render.exe "建筑.litematic" --4corners "out\view" --jar "26.2优化.jar"

# 3. 纯 CPU 模式（0 显存，无 Vulkan）并指定内存上限为 2048 MB
tuff_dda_render.exe "建筑.litematic" -o "out_cpu.png" --backend cpu --max-ram 2048 --jar "26.2优化.jar"

# 4. 16K 正交平行投影
tuff_dda_render.exe "建筑.litematic" -o "out_16k.png" --size 15360x8640 --ortho --jar "26.2优化.jar"

# 5. GPU 蒙特卡洛路径追踪（黄金时段斜阳 32 spp, 4 次弹射, 自动 À-Trous 降噪）
tuff_dda_render.exe "故宫.litematic" -o "pt_golden_4k.png" --pathtrace --spp 32 --bounces 4 --sun 135,24 --exposure 0.85 --jar "26.2优化.jar"

# 6. GPU 夜景自发光全局光照（海晶灯/信标/火把/熔岩真实点亮场景）
tuff_dda_render.exe "空间站.litematic" -o "pt_night_4k.png" --pathtrace --spp 48 --bounces 4 --time 0.78 --exposure 1.45 --jar "26.2优化.jar"
```

## C++ 库接口（`include/dda_renderer/api.hpp`）

```cpp
#include "dda_renderer/api.hpp"

dda::RenderOptions opts{};
opts.schematicPath = L"C:\\path\\to\\build.litematic";
opts.clientJarPath = L"D:\\path\\to\\26.2.jar";
opts.outputPath    = L"out.png";
opts.backend       = dda::Backend::Gpu; // 或 dda::Backend::Cpu
opts.memoryLimitMB = 4096;              // 默认 4 GB 内存限制（0 表示不限）

dda::RenderResult res{};
std::string err;
if (!dda::renderSchematic(opts, res, err)) {
  // handle err
}
```
