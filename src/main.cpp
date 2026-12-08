#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

#include "dda_renderer/api.hpp"

namespace {

std::string utf8FromWide(const std::wstring& w) {
  if (w.empty()) return {};
  const int need = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
  if (need <= 0) return {};
  std::string out(static_cast<size_t>(need), '\0');
  WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), need, nullptr, nullptr);
  return out;
}

void printUsage() {
  std::cout << "tuff_dda_render - Standalone Schematic DDA Renderer (GPU Vulkan Compute + Pure CPU)\n\n"
            << "Usage:\n"
            << "  tuff_dda_render <file.litematic|.schem|.nbt> -o <out.png> [options]\n"
            << "  tuff_dda_render <file.litematic|.schem|.nbt> --4corners <prefix> [options]\n\n"
            << "Options:\n"
            << "  -o, --out <out.png>           Single PNG output path\n"
            << "  --2corners, --se-nw <prefix>  Render SE & NW corners (_SE.png, _NW.png) in one load\n"
            << "  --4corners <prefix>           Render 4 bird's-eye corners (_NE/_NW/_SW/_SE.png)\n"
            << "  --jar <client.jar>            Minecraft client JAR (textures & models; auto-detected if omitted)\n"
            << "  --backend <gpu|cpu>           Render engine: gpu (default, Vulkan Compute) or cpu (0 MB VRAM)\n"
            << "  --size <WxH>                  Output resolution (e.g. 3840x2160, 15360x8640; default: 3840x2160)\n"
            << "  -q, --quality <fast|balanced|ultra>\n"
            << "                                Quality preset (default: balanced):\n"
            << "                                  fast     = 4 spp (2x2 RGSS)\n"
            << "                                  balanced = Adaptive 4 -> 16 -> 64 spp (Sobol+Tent)\n"
            << "                                  ultra    = Adaptive 16 -> 64 -> 256 spp (Sobol+Tent)\n"
            << "  --ssaa <1|2|4|8|16>           Manual fixed SSAA override (disables adaptive unless --adaptive is also set)\n"
            << "  --adaptive                    GPU 2-pass adaptive SSAA (4->16->64, or 16->64->256 with --ssaa 16)\n"
            << "  --smaa                        Lightweight 3-pass Depth+Color SMAA post-process (~1-2 ms, ideal for --ssaa 1)\n"
            << "  --fov <deg>                   Vertical FOV in degrees 1..140 (default: 28.0)\n"
            << "  --pitch <deg>                 Camera pitch in degrees -85..85 (default: -27.5)\n"
            << "  --yaw <deg>                   Single-view azimuth in degrees (default: 45.0 = NE)\n"
            << "  --ortho                       Orthographic parallel projection (zero perspective distortion)\n"
            << "  --slice <minY:maxY|Y>         Y-layer slice clipping\n"
            << "  --shadow                      Enable ray-traced sun shadows (default: OFF)\n"
            << "  --volumetric                  Beer-Lambert homogeneous translucent medium (default: vanilla surface)\n"
            << "  --camera <x,y,z,yaw,pitch>    Manual camera override (yaw/pitch in radians)\n"
            << "  --time <0..1>                 Time of day (0.25=noon, 0.48=sunset, 0.75=night)\n"
            << "  --pathtrace, --pt             Enable GPU Monte Carlo Path Tracing (GI + PBR + shadows)\n"
            << "  --spp <N>                     Path tracing samples per pixel (default: 48)\n"
            << "  --bounces <1..8>              Path tracing max indirect bounces (default: 4)\n"
            << "  --exposure <F>                Path tracing ACES exposure multiplier (default: 1.0)\n"
            << "  --sun <azDeg,elDeg>           Custom sun azimuth & elevation degrees (e.g. 135,28)\n"
            << "  --denoiser <oidn|svgf|none>   Path tracing denoiser (default: oidn neural GPU/CPU)\n"
            << "  --no-denoise                  Disable denoiser (alias for --denoiser none)\n"
            << "  --dump-aovs <prefix>          Export pre-denoise HDR (.exr/.png), Albedo, Normal, Depth (.exr/.png)\n"
            << "  --max-ram <MB>                Memory budget in MB (default: 4096 = 4 GB, 0 = unlimited)\n"
            << "  -h, --help                    Show this help\n";
}

bool parseSize(const std::string& s, uint32_t& outW, uint32_t& outH) {
  const size_t xPos = s.find_first_of("xX");
  if (xPos == std::string::npos) return false;
  try {
    const int w = std::stoi(s.substr(0, xPos));
    const int h = std::stoi(s.substr(xPos + 1));
    if (w < 64 || h < 64 || w > 65536 || h > 65536) return false;
    outW = static_cast<uint32_t>(w);
    outH = static_cast<uint32_t>(h);
    return true;
  } catch (...) {
    return false;
  }
}

bool parseSlice(const std::string& s, int32_t& outMin, int32_t& outMax) {
  const size_t sep = s.find(':');
  try {
    if (sep == std::string::npos) {
      const int v = std::stoi(s);
      outMin = v;
      outMax = v;
      return true;
    }
    const int a = std::stoi(s.substr(0, sep));
    const int b = std::stoi(s.substr(sep + 1));
    outMin = std::min(a, b);
    outMax = std::max(a, b);
    return true;
  } catch (...) {
    return false;
  }
}

bool parseArgs(dda::RenderOptions& opts, bool& showHelp, std::string& err) {
  int wargc = 0;
  LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
  if (!wargv) {
    err = "Failed to parse Windows command line.";
    return false;
  }
  auto freeArgs = [&]() { LocalFree(wargv); };

  bool ssaaExplicit = false;
  bool adaptiveExplicit = false;
  bool qualityExplicit = false;
  for (int i = 1; i < wargc; ++i) {
    const std::wstring warg(wargv[i]);
    const std::string arg = utf8FromWide(warg);
    auto nextWide = [&](std::wstring& out) -> bool {
      if (i + 1 >= wargc) {
        err = "Missing value for option: " + arg;
        return false;
      }
      out = std::wstring(wargv[++i]);
      return true;
    };

    if (arg == "-h" || arg == "--help") {
      showHelp = true;
      freeArgs();
      return true;
    } else if (arg == "-o" || arg == "--out" || arg == "--snapshot") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.outputPath = std::filesystem::path(v);
    } else if (arg == "--2corners" || arg == "--se-nw") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.twoCornersPrefix = std::filesystem::path(v);
    } else if (arg == "--4corners" || arg == "--snapshot-4corners") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.fourCornersPrefix = std::filesystem::path(v);
    } else if (arg == "--jar" || arg == "--client-jar") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.clientJarPath = std::filesystem::path(v);
    } else if (arg == "--backend") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      std::string s = utf8FromWide(v);
      for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (s == "gpu" || s == "vulkan") opts.backend = dda::Backend::Gpu;
      else if (s == "cpu") opts.backend = dda::Backend::Cpu;
      else { err = "Invalid --backend (expected gpu|cpu): " + s; freeArgs(); return false; }
    } else if (arg == "--cpu") {
      opts.backend = dda::Backend::Cpu;
    } else if (arg == "--size") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      if (!parseSize(utf8FromWide(v), opts.width, opts.height)) {
        err = "Invalid --size (expected WxH, e.g. 3840x2160): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
    } else if (arg == "--width") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.width = static_cast<uint32_t>(std::clamp(std::stoi(utf8FromWide(v)), 64, 65536));
    } else if (arg == "--height") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.height = static_cast<uint32_t>(std::clamp(std::stoi(utf8FromWide(v)), 64, 65536));
    } else if (arg == "-q" || arg == "--quality") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      std::string s = utf8FromWide(v);
      for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (s == "fast" || s == "low" || s == "1" || s == "4") {
        opts.adaptiveAa = false;
        opts.ssaa = 2u;
      } else if (s == "balanced" || s == "medium" || s == "med" || s == "high" || s == "2" || s == "64") {
        opts.adaptiveAa = true;
        opts.ssaa = 8u;
      } else if (s == "ultra" || s == "max" || s == "extreme" || s == "3" || s == "256") {
        opts.adaptiveAa = true;
        opts.ssaa = 16u;
      } else {
        err = "Invalid --quality (expected fast|balanced|ultra): " + s;
        freeArgs();
        return false;
      }
      qualityExplicit = true;
    } else if (arg == "--ssaa") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const int s = std::stoi(utf8FromWide(v));
      if (s != 1 && s != 2 && s != 4 && s != 8 && s != 16) {
        err = "Invalid --ssaa (expected 1, 2, 4, 8, or 16): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.ssaa = static_cast<uint32_t>(s);
      if (!adaptiveExplicit) {
        opts.adaptiveAa = false;
      }
      ssaaExplicit = true;
    } else if (arg == "--adaptive" || arg == "--adaptive-ssaa") {
      opts.adaptiveAa = true;
      adaptiveExplicit = true;
      if (!ssaaExplicit && opts.ssaa < 4u) {
        opts.ssaa = 8u;
      }
    } else if (arg == "--smaa") {
      opts.smaa = true;
    } else if (arg == "--fov") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const float f = std::stof(utf8FromWide(v));
      if (!(f >= 1.0f && f <= 140.0f)) {
        err = "Invalid --fov (expected 1..140): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.fovDeg = f;
    } else if (arg == "--pitch") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const float p = std::stof(utf8FromWide(v));
      if (!(p >= -85.0f && p <= 85.0f)) {
        err = "Invalid --pitch (expected -85..85): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.pitchDeg = p;
    } else if (arg == "--yaw") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.yawDeg = std::stof(utf8FromWide(v));
    } else if (arg == "--ortho") {
      opts.orthographic = true;
    } else if (arg == "--shadow") {
      opts.sunShadow = true;
    } else if (arg == "--volumetric") {
      opts.volumetricTranslucent = true;
    } else if (arg == "--slice") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      if (!parseSlice(utf8FromWide(v), opts.sliceMinY, opts.sliceMaxY)) {
        err = "Invalid --slice (expected minY:maxY or single Y): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.sliceEnabled = true;
    } else if (arg == "--time") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.timeOfDay = std::fmod(std::max(0.0f, std::stof(utf8FromWide(v))), 1.0f);
    } else if (arg == "--pathtrace" || arg == "--pt") {
      opts.pathTrace = true;
      opts.backend = dda::Backend::Gpu;
    } else if (arg == "--spp") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.ptSpp = static_cast<uint32_t>(std::clamp(std::stoi(utf8FromWide(v)), 1, 4096));
    } else if (arg == "--bounces") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.ptBounces = static_cast<uint32_t>(std::clamp(std::stoi(utf8FromWide(v)), 1, 8));
    } else if (arg == "--exposure") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.ptExposure = std::clamp(std::stof(utf8FromWide(v)), 0.05f, 16.0f);
    } else if (arg == "--denoiser") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      std::string s = utf8FromWide(v);
      for (char& ch : s) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
      if (s == "oidn" || s == "ai" || s == "neural") {
        opts.ptDenoise = true;
        opts.ptDenoiser = dda::PtDenoiser::Oidn;
      } else if (s == "svgf" || s == "atrous" || s == "a-trous") {
        opts.ptDenoise = true;
        opts.ptDenoiser = dda::PtDenoiser::Svgf;
      } else if (s == "none" || s == "off" || s == "raw") {
        opts.ptDenoise = false;
        opts.ptDenoiser = dda::PtDenoiser::None;
      } else {
        err = "Invalid --denoiser (expected oidn|svgf|none): " + s;
        freeArgs();
        return false;
      }
    } else if (arg == "--no-denoise") {
      opts.ptDenoise = false;
      opts.ptDenoiser = dda::PtDenoiser::None;
    } else if (arg == "--dump-aovs" || arg == "--aovs") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      opts.dumpAovsPrefix = std::filesystem::path(v);
    } else if (arg == "--sun") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const std::string s = utf8FromWide(v);
      const size_t comma = s.find(',');
      if (comma == std::string::npos) {
        err = "Invalid --sun (expected azDeg,elDeg, e.g. 135,28): " + s;
        freeArgs();
        return false;
      }
      opts.sunAzimuthDeg = std::stof(s.substr(0, comma));
      opts.sunElevationDeg = std::clamp(std::stof(s.substr(comma + 1)), -20.0f, 89.0f);
      opts.customSun = true;
    } else if (arg == "--max-ram" || arg == "--memory-limit") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const long long mb = std::stoll(utf8FromWide(v));
      if (mb < 0) {
        err = "Invalid --max-ram (expected >= 0 MB): " + utf8FromWide(v);
        freeArgs();
        return false;
      }
      opts.memoryLimitMB = static_cast<size_t>(mb);
    } else if (arg == "--camera") {
      std::wstring v;
      if (!nextWide(v)) { freeArgs(); return false; }
      const std::string s = utf8FromWide(v);
      std::vector<double> nums;
      size_t start = 0;
      while (start <= s.size()) {
        const size_t comma = s.find(',', start);
        const std::string tok = (comma == std::string::npos) ? s.substr(start) : s.substr(start, comma - start);
        try {
          nums.push_back(std::stod(tok));
        } catch (...) {
          err = "Invalid --camera (expected x,y,z,yaw,pitch): " + s;
          freeArgs();
          return false;
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
      }
      if (nums.size() != 5) {
        err = "Invalid --camera (expected 5 numbers x,y,z,yaw,pitch): " + s;
        freeArgs();
        return false;
      }
      opts.cameraOverride = dda::CameraOverride{
          nums[0], nums[1], nums[2], static_cast<float>(nums[3]), static_cast<float>(nums[4])};
    } else if (!arg.empty() && arg[0] != '-' && opts.schematicPath.empty()) {
      opts.schematicPath = std::filesystem::path(warg);
    } else {
      err = "Unknown argument: " + arg;
      freeArgs();
      return false;
    }
  }
  freeArgs();

  if (opts.schematicPath.empty()) {
    showHelp = true;
    return true;
  }
  if (opts.backend == dda::Backend::Cpu && !ssaaExplicit && !qualityExplicit) {
    opts.adaptiveAa = false;
    opts.ssaa = 2u;
  }
  if (opts.outputPath.empty() && opts.fourCornersPrefix.empty() && opts.twoCornersPrefix.empty()) {
    opts.outputPath = opts.schematicPath;
    opts.outputPath.replace_extension(L".png");
  }
  return true;
}

} // namespace

int main() {
  SetConsoleOutputCP(CP_UTF8);
  dda::RenderOptions opts{};
  bool showHelp = false;
  std::string err;
  if (!parseArgs(opts, showHelp, err)) {
    std::cerr << "[dda_render] Error: " << err << "\n";
    printUsage();
    return 1;
  }
  if (showHelp) {
    printUsage();
    return 0;
  }

  dda::RenderResult res{};
  if (!dda::renderSchematic(opts, res, err)) {
    std::cerr << "[dda_render] Failed: " << err << "\n";
    return 1;
  }

  std::cout << "\n=== TuffMC Standalone DDA Render Report ===\n"
            << std::fixed << std::setprecision(2)
            << "Schematic   : " << res.schematicName << " (" << res.sizeX << "x" << res.sizeY << "x" << res.sizeZ
            << ", " << res.regionCount << " regions, " << res.nonAirBlocks << " non-air blocks)\n"
            << "Backend     : " << res.deviceName
            << (opts.pathTrace ? (" [PathTrace " + std::to_string(opts.ptSpp) + " spp, " +
                                  std::to_string(opts.ptBounces) + " bounces" +
                                  ((!opts.ptDenoise || opts.ptDenoiser == dda::PtDenoiser::None)
                                       ? ", raw]"
                                       : ((opts.ptDenoiser == dda::PtDenoiser::Oidn) ? ", OIDN+RIS]" : ", SVGF+RIS]")))
                               : "")
            << "\n"
            << "Output      : " << res.width << "x" << res.height
            << (opts.pathTrace ? (" (" + std::to_string(opts.ptSpp) + " spp, ")
                               : (opts.adaptiveAa
                                      ? (std::string(" (Adaptive ") + ((opts.ssaa >= 16u) ? "16->" : "4->") +
                                         std::to_string(opts.ssaa * opts.ssaa) + " spp" + (opts.smaa ? "+SMAA, " : ", "))
                                      : (" (" + std::to_string(opts.ssaa) + "x" + std::to_string(opts.ssaa) + " SSAA" + (opts.smaa ? "+SMAA, " : ", "))))
            << res.viewCount << " views)\n"
            << "Projection  : "
            << (opts.orthographic ? "Orthographic" : "Perspective")
            << " (FOV=" << std::setprecision(1) << opts.fovDeg << " deg, Pitch=" << opts.pitchDeg << " deg)\n"
            << std::setprecision(2)
            << "Load / Pack : " << res.loadMs << " ms load, " << res.packMs << " ms pack ("
            << res.gridMB << " MB, " << res.brickCount << " bricks)\n";
  if (opts.backend == dda::Backend::Gpu) {
    std::cout << "GPU Upload  : " << res.uploadMs << " ms\n"
              << "GPU Render  : " << res.renderMs << " ms\n"
              << "VRAM Used   : " << res.vramMB << " MB\n";
  } else {
    std::cout << "CPU Render  : " << res.renderMs << " ms\n"
              << "VRAM Used   : 0.00 MB\n";
  }
  std::cout << "PNG Save    : " << res.saveMs << " ms\n"
            << "Process RAM : " << res.ramRenderMB << " MB (Peak: " << res.peakRamMB
            << " MB, After free: " << res.ramAfterFreeMB << " MB, Limit: "
            << (opts.memoryLimitMB > 0 ? std::to_string(opts.memoryLimitMB) + " MB" : "unlimited") << ")\n"
            << "Total Wall  : " << res.totalMs << " ms\n"
            << "===========================================\n";
  return 0;
}
