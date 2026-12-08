#include "assets.hpp"
#include "json_lite.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <wincodec.h>

#include "zlib_compat.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace tuff::vkc {

namespace {

template <class T> struct ReleaseCom {
  void operator()(T* p) const {
    if (p) {
      p->Release();
    }
  }
};

template <class T> using ComPtr = std::unique_ptr<T, ReleaseCom<T>>;

struct WicSession {
  bool shouldUninit = false;
  ComPtr<IWICImagingFactory> factory;

  WicSession() {
    const HRESULT hrCo = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    if (hrCo == S_OK || hrCo == S_FALSE) {
      shouldUninit = true;
    }
    IWICImagingFactory* rawFactory = nullptr;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr,
                                   CLSCTX_INPROC_SERVER,
                                   IID_PPV_ARGS(&rawFactory)))) {
      factory.reset(rawFactory);
    }
  }

  ~WicSession() {
    factory.reset();
    if (shouldUninit) {
      CoUninitialize();
    }
  }

  WicSession(const WicSession&) = delete;
  WicSession& operator=(const WicSession&) = delete;
};

uint16_t readU16LE(const uint8_t* p) {
  return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}

uint32_t readU32LE(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) |
         (static_cast<uint32_t>(p[1]) << 8) |
         (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t readU16BE(const uint8_t* p) {
  return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}

uint32_t readU32BE(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

struct ReusableZInflater {
  ZStream zs{};
  int wbits = 0;
  bool initialized = false;

  explicit ReusableZInflater(int windowBits) : wbits(windowBits) {}
  ~ReusableZInflater() {
    if (initialized) {
      zInflateEnd(&zs);
    }
  }
  bool prepare() {
    if (!initialized) {
      zs = ZStream{};
      if (zInflateInit2(&zs, wbits) != Z_OK) {
        return false;
      }
      initialized = true;
      return true;
    }
    if (zInflateReset(&zs) != Z_OK) {
      zInflateEnd(&zs);
      zs = ZStream{};
      initialized = (zInflateInit2(&zs, wbits) == Z_OK);
      return initialized;
    }
    return true;
  }
};

inline uint8_t paethPredictor(int a, int b, int c) noexcept {
  const int p = a + b - c;
  const int pa = (p >= a) ? (p - a) : (a - p);
  const int pb = (p >= b) ? (p - b) : (b - p);
  const int pc = (p >= c) ? (p - c) : (c - p);
  if (pa <= pb && pa <= pc) return static_cast<uint8_t>(a);
  if (pb <= pc) return static_cast<uint8_t>(b);
  return static_cast<uint8_t>(c);
}

// Fast RFC 2083 in-memory PNG decoder powered directly by statically linked zlib-ng.
// Handles all non-interlaced 1/2/4/8-bit PNG color types (Gray, RGB, Indexed+PLTE, Gray+A, RGBA)
// and tRNS transparency with zero COM/WIC/Registry overhead (~500x faster than WIC on 16x16 PNGs).
// Returns false for interlaced or 16-bit PNGs so caller transparently falls back to WIC.
bool decodePngNativeFast(const uint8_t* bytes, size_t byteCount, bool cropAnimatedStrip,
                         uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba) {
  static constexpr uint8_t kPngSig[8] = {0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au};
  if (!bytes || byteCount < 33u || std::memcmp(bytes, kPngSig, 8u) != 0) {
    return false;
  }

  uint32_t w = 0, h = 0;
  uint8_t bitDepth = 0, colorType = 0;
  bool hasIhdr = false;
  bool hasPlte = false;
  uint8_t plte[256 * 3]{};
  uint32_t plteCount = 0;
  uint8_t trnsAlpha[256];
  std::memset(trnsAlpha, 255, sizeof(trnsAlpha));
  bool hasTrnsKey = false;
  uint16_t trnsKeyR = 0, trnsKeyG = 0, trnsKeyB = 0;

  const uint8_t* singleIdat = nullptr;
  size_t singleIdatLen = 0;
  bool multiIdat = false;
  std::vector<uint8_t> idatConcat;

  size_t pos = 8u;
  while (pos + 12u <= byteCount) {
    const uint32_t chunkLen = readU32BE(bytes + pos);
    const uint32_t chunkType = readU32BE(bytes + pos + 4u);
    pos += 8u;
    if (chunkLen > byteCount - pos || pos + chunkLen + 4u > byteCount) {
      return false;
    }
    const uint8_t* cdata = bytes + pos;
    pos += chunkLen + 4u; // payload + CRC32

    if (chunkType == 0x49484452u) { // 'IHDR'
      if (hasIhdr || chunkLen != 13u) return false;
      w = readU32BE(cdata + 0u);
      h = readU32BE(cdata + 4u);
      bitDepth = cdata[8u];
      colorType = cdata[9u];
      const uint8_t compression = cdata[10u];
      const uint8_t filterMethod = cdata[11u];
      const uint8_t interlace = cdata[12u];
      if (w == 0 || h == 0 || w > 4096u || h > 16384u) return false;
      if (compression != 0 || filterMethod != 0 || interlace != 0) return false;
      if (bitDepth == 16u) return false; // let WIC handle rare 16-bit PNGs
      const bool validFmt =
          (colorType == 0u && (bitDepth == 1u || bitDepth == 2u || bitDepth == 4u || bitDepth == 8u)) ||
          (colorType == 2u && bitDepth == 8u) ||
          (colorType == 3u && (bitDepth == 1u || bitDepth == 2u || bitDepth == 4u || bitDepth == 8u)) ||
          (colorType == 4u && bitDepth == 8u) ||
          (colorType == 6u && bitDepth == 8u);
      if (!validFmt) return false;
      hasIhdr = true;
    } else if (chunkType == 0x504C5445u) { // 'PLTE'
      if ((chunkLen % 3u) != 0u || chunkLen > 768u) return false;
      std::memcpy(plte, cdata, chunkLen);
      plteCount = chunkLen / 3u;
      hasPlte = true;
    } else if (chunkType == 0x74524E53u) { // 'tRNS'
      if (!hasIhdr) return false;
      if (colorType == 3u) {
        const uint32_t n = std::min<uint32_t>(chunkLen, 256u);
        std::memcpy(trnsAlpha, cdata, n);
      } else if (colorType == 0u && chunkLen == 2u) {
        trnsKeyR = readU16BE(cdata);
        hasTrnsKey = true;
      } else if (colorType == 2u && chunkLen == 6u) {
        trnsKeyR = readU16BE(cdata + 0u);
        trnsKeyG = readU16BE(cdata + 2u);
        trnsKeyB = readU16BE(cdata + 4u);
        hasTrnsKey = true;
      }
    } else if (chunkType == 0x49444154u) { // 'IDAT'
      if (!hasIhdr) return false;
      if (!multiIdat && singleIdat == nullptr) {
        singleIdat = cdata;
        singleIdatLen = chunkLen;
      } else {
        if (!multiIdat) {
          idatConcat.reserve(singleIdatLen + chunkLen);
          idatConcat.insert(idatConcat.end(), singleIdat, singleIdat + singleIdatLen);
          multiIdat = true;
        }
        idatConcat.insert(idatConcat.end(), cdata, cdata + chunkLen);
      }
    } else if (chunkType == 0x49454E44u) { // 'IEND'
      break;
    }
  }

  if (!hasIhdr || (colorType == 3u && !hasPlte)) return false;
  const uint8_t* idatPtr = multiIdat ? idatConcat.data() : singleIdat;
  const size_t idatLen = multiIdat ? idatConcat.size() : singleIdatLen;
  if (!idatPtr || idatLen == 0) return false;

  uint32_t channels = 1u;
  if (colorType == 2u) channels = 3u;
  else if (colorType == 4u) channels = 2u;
  else if (colorType == 6u) channels = 4u;

  const size_t bitsPerPixel = static_cast<size_t>(channels) * bitDepth;
  const size_t rowBytes = (static_cast<size_t>(w) * bitsPerPixel + 7u) / 8u;
  const size_t bpp = std::max<size_t>(1u, (bitsPerPixel + 7u) / 8u);
  const size_t stride = 1u + rowBytes;

  const uint32_t srcH = (cropAnimatedStrip && h > w && (h % w == 0u)) ? w : h;
  const size_t needBytes = static_cast<size_t>(srcH) * stride;

  thread_local std::vector<uint8_t> rawBuf;
  rawBuf.resize(needBytes);

  thread_local ReusableZInflater tlPngInf(MAX_WBITS);
  if (!tlPngInf.prepare()) return false;
  ZStream& zs = tlPngInf.zs;
  zs.next_in = zInPtr(idatPtr);
  zs.avail_in = static_cast<ZAvail>(idatLen);
  zs.next_out = zOutPtr(rawBuf.data());
  zs.avail_out = static_cast<ZAvail>(needBytes);

  const int zret = zInflate(&zs, (srcH == h) ? Z_FINISH : Z_NO_FLUSH);
  const size_t produced = static_cast<size_t>(needBytes - zs.avail_out);
  if (produced < needBytes) {
    return false;
  }
  if (zret != Z_STREAM_END && zret != Z_OK && zret != Z_BUF_ERROR) {
    return false;
  }

  // Unfilter scanlines in-place (RFC 2083 filter types 0..4)
  for (uint32_t y = 0; y < srcH; ++y) {
    uint8_t* row = rawBuf.data() + static_cast<size_t>(y) * stride;
    const uint8_t filter = row[0];
    uint8_t* cur = row + 1u;
    const uint8_t* prev = (y > 0) ? (cur - stride) : nullptr;
    switch (filter) {
    case 0u: // None
      break;
    case 1u: // Sub
      for (size_t i = bpp; i < rowBytes; ++i) {
        cur[i] = static_cast<uint8_t>(cur[i] + cur[i - bpp]);
      }
      break;
    case 2u: // Up
      if (prev) {
        for (size_t i = 0; i < rowBytes; ++i) {
          cur[i] = static_cast<uint8_t>(cur[i] + prev[i]);
        }
      }
      break;
    case 3u: // Average
      if (prev) {
        for (size_t i = 0; i < bpp; ++i) {
          cur[i] = static_cast<uint8_t>(cur[i] + (prev[i] >> 1));
        }
        for (size_t i = bpp; i < rowBytes; ++i) {
          cur[i] = static_cast<uint8_t>(cur[i] + ((static_cast<int>(cur[i - bpp]) + static_cast<int>(prev[i])) >> 1));
        }
      } else {
        for (size_t i = bpp; i < rowBytes; ++i) {
          cur[i] = static_cast<uint8_t>(cur[i] + (cur[i - bpp] >> 1));
        }
      }
      break;
    case 4u: // Paeth
      if (prev) {
        for (size_t i = 0; i < bpp; ++i) {
          cur[i] = static_cast<uint8_t>(cur[i] + prev[i]);
        }
        for (size_t i = bpp; i < rowBytes; ++i) {
          cur[i] = static_cast<uint8_t>(cur[i] + paethPredictor(cur[i - bpp], prev[i], prev[i - bpp]));
        }
      } else {
        for (size_t i = bpp; i < rowBytes; ++i) {
          cur[i] = static_cast<uint8_t>(cur[i] + cur[i - bpp]);
        }
      }
      break;
    default:
      return false;
    }
  }

  // Convert unfiltered scanlines directly into 32bpp RGBA
  outRgba.resize(static_cast<size_t>(w) * srcH * 4u);
  if (colorType == 6u) {
    for (uint32_t y = 0; y < srcH; ++y) {
      std::memcpy(outRgba.data() + static_cast<size_t>(y) * w * 4u,
                  rawBuf.data() + static_cast<size_t>(y) * stride + 1u,
                  static_cast<size_t>(w) * 4u);
    }
  } else if (colorType == 2u) {
    for (uint32_t y = 0; y < srcH; ++y) {
      const uint8_t* src = rawBuf.data() + static_cast<size_t>(y) * stride + 1u;
      uint8_t* dst = outRgba.data() + static_cast<size_t>(y) * w * 4u;
      if (!hasTrnsKey) {
        for (uint32_t x = 0; x < w; ++x) {
          dst[x * 4u + 0u] = src[x * 3u + 0u];
          dst[x * 4u + 1u] = src[x * 3u + 1u];
          dst[x * 4u + 2u] = src[x * 3u + 2u];
          dst[x * 4u + 3u] = 255u;
        }
      } else {
        for (uint32_t x = 0; x < w; ++x) {
          const uint8_t r = src[x * 3u + 0u];
          const uint8_t g = src[x * 3u + 1u];
          const uint8_t b = src[x * 3u + 2u];
          dst[x * 4u + 0u] = r;
          dst[x * 4u + 1u] = g;
          dst[x * 4u + 2u] = b;
          dst[x * 4u + 3u] = (r == trnsKeyR && g == trnsKeyG && b == trnsKeyB) ? 0u : 255u;
        }
      }
    }
  } else if (colorType == 3u) {
    const uint32_t mask = (1u << bitDepth) - 1u;
    for (uint32_t y = 0; y < srcH; ++y) {
      const uint8_t* src = rawBuf.data() + static_cast<size_t>(y) * stride + 1u;
      uint8_t* dst = outRgba.data() + static_cast<size_t>(y) * w * 4u;
      if (bitDepth == 8u) {
        for (uint32_t x = 0; x < w; ++x) {
          const uint32_t idx = src[x];
          if (idx < plteCount) {
            dst[x * 4u + 0u] = plte[idx * 3u + 0u];
            dst[x * 4u + 1u] = plte[idx * 3u + 1u];
            dst[x * 4u + 2u] = plte[idx * 3u + 2u];
            dst[x * 4u + 3u] = trnsAlpha[idx];
          } else {
            dst[x * 4u + 0u] = dst[x * 4u + 1u] = dst[x * 4u + 2u] = 0u;
            dst[x * 4u + 3u] = 255u;
          }
        }
      } else {
        const uint32_t perByte = 8u / bitDepth;
        for (uint32_t x = 0; x < w; ++x) {
          const uint8_t byteVal = src[x / perByte];
          const uint32_t shift = (perByte - 1u - (x % perByte)) * bitDepth;
          const uint32_t idx = (byteVal >> shift) & mask;
          if (idx < plteCount) {
            dst[x * 4u + 0u] = plte[idx * 3u + 0u];
            dst[x * 4u + 1u] = plte[idx * 3u + 1u];
            dst[x * 4u + 2u] = plte[idx * 3u + 2u];
            dst[x * 4u + 3u] = trnsAlpha[idx];
          } else {
            dst[x * 4u + 0u] = dst[x * 4u + 1u] = dst[x * 4u + 2u] = 0u;
            dst[x * 4u + 3u] = 255u;
          }
        }
      }
    }
  } else if (colorType == 4u) {
    for (uint32_t y = 0; y < srcH; ++y) {
      const uint8_t* src = rawBuf.data() + static_cast<size_t>(y) * stride + 1u;
      uint8_t* dst = outRgba.data() + static_cast<size_t>(y) * w * 4u;
      for (uint32_t x = 0; x < w; ++x) {
        const uint8_t g = src[x * 2u + 0u];
        dst[x * 4u + 0u] = g;
        dst[x * 4u + 1u] = g;
        dst[x * 4u + 2u] = g;
        dst[x * 4u + 3u] = src[x * 2u + 1u];
      }
    }
  } else { // colorType == 0 (grayscale)
    const uint32_t mask = (1u << bitDepth) - 1u;
    const uint32_t scale = 255u / mask;
    const uint32_t perByte = 8u / bitDepth;
    for (uint32_t y = 0; y < srcH; ++y) {
      const uint8_t* src = rawBuf.data() + static_cast<size_t>(y) * stride + 1u;
      uint8_t* dst = outRgba.data() + static_cast<size_t>(y) * w * 4u;
      for (uint32_t x = 0; x < w; ++x) {
        const uint32_t rawV = (bitDepth == 8u)
                                  ? src[x]
                                  : ((src[x / perByte] >> ((perByte - 1u - (x % perByte)) * bitDepth)) & mask);
        const uint8_t g = static_cast<uint8_t>(rawV * scale);
        dst[x * 4u + 0u] = g;
        dst[x * 4u + 1u] = g;
        dst[x * 4u + 2u] = g;
        dst[x * 4u + 3u] = (hasTrnsKey && rawV == trnsKeyR) ? 0u : 255u;
      }
    }
  }

  outW = w;
  outH = srcH;
  return true;
}

} // namespace

bool JarArchive::open(const std::filesystem::path& jarPath) {
  std::lock_guard<std::mutex> lock(fileMutex_);
  entries_.clear();
  jarPath_.clear();
  file_.close();
  if (jarPath.empty()) {
    return false;
  }

  std::error_code ec;
  if (!std::filesystem::is_regular_file(jarPath, ec)) {
    return false;
  }

  file_.open(jarPath, std::ios::binary | std::ios::ate);
  if (!file_.is_open()) {
    return false;
  }
  jarPath_ = jarPath;

  const std::streamoff sizeOff = file_.tellg();
  if (sizeOff < 22) {
    return false;
  }
  const uint64_t fileSize = static_cast<uint64_t>(sizeOff);

  const uint64_t tailSize = std::min<uint64_t>(fileSize, 65535u + 22u);
  std::vector<uint8_t> tail(static_cast<size_t>(tailSize));
  file_.seekg(static_cast<std::streamoff>(fileSize - tailSize), std::ios::beg);
  if (!file_.read(reinterpret_cast<char*>(tail.data()), static_cast<std::streamsize>(tailSize))) {
    return false;
  }

  size_t eocdPos = SIZE_MAX;
  for (size_t i = tail.size() - 22 + 1; i-- > 0;) {
    if (readU32LE(tail.data() + i) == 0x06054b50u) {
      const uint16_t commentLen = readU16LE(tail.data() + i + 20);
      if (i + 22u + commentLen == tail.size()) {
        eocdPos = i;
        break;
      }
    }
  }
  if (eocdPos == SIZE_MAX) {
    return false;
  }

  const uint16_t totalEntries = readU16LE(tail.data() + eocdPos + 10);
  const uint32_t cdSize = readU32LE(tail.data() + eocdPos + 12);
  const uint32_t cdOffset = readU32LE(tail.data() + eocdPos + 16);
  if (static_cast<uint64_t>(cdOffset) + cdSize > fileSize) {
    return false;
  }

  std::vector<uint8_t> cd(cdSize);
  file_.seekg(static_cast<std::streamoff>(cdOffset), std::ios::beg);
  if (!file_.read(reinterpret_cast<char*>(cd.data()), static_cast<std::streamsize>(cdSize))) {
    return false;
  }

  size_t cursor = 0;
  for (uint16_t idx = 0; idx < totalEntries && cursor + 46 <= cd.size(); ++idx) {
    const uint8_t* rec = cd.data() + cursor;
    if (readU32LE(rec) != 0x02014b50u) {
      break;
    }
    const uint16_t method = readU16LE(rec + 10);
    const uint32_t compSize = readU32LE(rec + 20);
    const uint32_t uncompSize = readU32LE(rec + 24);
    const uint16_t nameLen = readU16LE(rec + 28);
    const uint16_t extraLen = readU16LE(rec + 30);
    const uint16_t commentLen = readU16LE(rec + 32);
    const uint32_t localOffset = readU32LE(rec + 42);

    const size_t nextCursor = cursor + 46u + nameLen + extraLen + commentLen;
    if (nextCursor > cd.size()) {
      break;
    }

    const std::string_view name(reinterpret_cast<const char*>(rec + 46), nameLen);
    if (name.starts_with("assets/minecraft/textures/") ||
        name.starts_with("assets/minecraft/blockstates/") ||
        name.starts_with("assets/minecraft/models/block/") ||
        name.starts_with("assets/minecraft/lang/")) {
      entries_.emplace(std::string(name), ZipEntry{method, compSize, uncompSize, localOffset});
    }
    cursor = nextCursor;
  }

  return !entries_.empty();
}

bool JarArchive::hasEntry(const std::string& name) const {
  return entries_.find(name) != entries_.end();
}

bool JarArchive::readEntry(const std::string& name, std::vector<uint8_t>& outBytes) const {
  std::lock_guard<std::mutex> lock(fileMutex_);
  auto it = entries_.find(name);
  if (it == entries_.end() || !file_.is_open()) {
    return false;
  }
  const ZipEntry& e = it->second;

  uint8_t localHdr[30]{};
  file_.seekg(static_cast<std::streamoff>(e.localHeaderOffset), std::ios::beg);
  if (!file_.read(reinterpret_cast<char*>(localHdr), 30)) {
    return false;
  }
  if (readU32LE(localHdr) != 0x04034b50u) {
    return false;
  }
  const uint16_t localNameLen = readU16LE(localHdr + 26);
  const uint16_t localExtraLen = readU16LE(localHdr + 28);

  const std::streamoff dataOffset =
      static_cast<std::streamoff>(e.localHeaderOffset) + 30 + localNameLen + localExtraLen;
  file_.seekg(dataOffset, std::ios::beg);

  std::vector<uint8_t> comp(e.compressedSize);
  if (e.compressedSize > 0 &&
      !file_.read(reinterpret_cast<char*>(comp.data()), static_cast<std::streamsize>(e.compressedSize))) {
    return false;
  }

  if (e.method == 0) {
    outBytes = std::move(comp);
    return outBytes.size() == e.uncompressedSize;
  }
  if (e.method != 8) {
    return false;
  }

  outBytes.resize(e.uncompressedSize);
  thread_local ReusableZInflater tlZipInf(-MAX_WBITS);
  if (!tlZipInf.prepare()) {
    return false;
  }
  ZStream& zs = tlZipInf.zs;
  zs.next_in = zInPtr(comp.data());
  zs.avail_in = static_cast<ZAvail>(comp.size());
  zs.next_out = zOutPtr(outBytes.data());
  zs.avail_out = static_cast<ZAvail>(outBytes.size());

  const int ret = zInflate(&zs, Z_FINISH);
  const size_t totalOut = static_cast<size_t>(zs.total_out);
  if (ret != Z_STREAM_END || totalOut != e.uncompressedSize) {
    return false;
  }
  return true;
}

bool JarArchive::readEntryText(const std::string& name, std::string& outText) const {
  std::vector<uint8_t> bytes;
  if (!readEntry(name, bytes)) {
    return false;
  }
  outText.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
  return true;
}

namespace {

void resampleRgbaBox(const uint8_t* src, uint32_t srcW, uint32_t srcH,
                     std::vector<uint8_t>& dst, uint32_t dstW, uint32_t dstH) {
  dst.resize(static_cast<size_t>(dstW) * dstH * 4);
  if (srcW == dstW && srcH == dstH) {
    std::memcpy(dst.data(), src, dst.size());
    return;
  }
  for (uint32_t y = 0; y < dstH; ++y) {
    const float y0f = (static_cast<float>(y) * srcH) / dstH;
    const float y1f = (static_cast<float>(y + 1) * srcH) / dstH;
    const uint32_t y0 = std::min(srcH - 1, static_cast<uint32_t>(std::floor(y0f)));
    const uint32_t y1 = std::min(srcH, std::max(y0 + 1, static_cast<uint32_t>(std::ceil(y1f))));
    for (uint32_t x = 0; x < dstW; ++x) {
      const float x0f = (static_cast<float>(x) * srcW) / dstW;
      const float x1f = (static_cast<float>(x + 1) * srcW) / dstW;
      const uint32_t x0 = std::min(srcW - 1, static_cast<uint32_t>(std::floor(x0f)));
      const uint32_t x1 = std::min(srcW, std::max(x0 + 1, static_cast<uint32_t>(std::ceil(x1f))));

      uint32_t sumR = 0, sumG = 0, sumB = 0, sumA = 0, count = 0;
      for (uint32_t sy = y0; sy < y1; ++sy) {
        for (uint32_t sx = x0; sx < x1; ++sx) {
          const size_t si = (static_cast<size_t>(sy) * srcW + sx) * 4;
          sumR += src[si + 0];
          sumG += src[si + 1];
          sumB += src[si + 2];
          sumA += src[si + 3];
          ++count;
        }
      }
      const size_t di = (static_cast<size_t>(y) * dstW + x) * 4;
      dst[di + 0] = static_cast<uint8_t>((sumR + count / 2) / count);
      dst[di + 1] = static_cast<uint8_t>((sumG + count / 2) / count);
      dst[di + 2] = static_cast<uint8_t>((sumB + count / 2) / count);
      dst[di + 3] = static_cast<uint8_t>((sumA + count / 2) / count);
    }
  }
}

bool decodePngNativeWic(IWICImagingFactory* factory, const uint8_t* bytes, size_t byteCount,
                        bool cropAnimatedStrip, uint32_t& outW, uint32_t& outH,
                        std::vector<uint8_t>& outRgba) {
  if (!factory || !bytes || byteCount == 0 || byteCount > 0x7FFFFFFFu) {
    return false;
  }

  IWICStream* rawStream = nullptr;
  if (FAILED(factory->CreateStream(&rawStream))) {
    return false;
  }
  ComPtr<IWICStream> stream(rawStream);

  if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(bytes),
                                          static_cast<DWORD>(byteCount)))) {
    return false;
  }

  IWICBitmapDecoder* rawDecoder = nullptr;
  if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr,
                                              WICDecodeMetadataCacheOnLoad, &rawDecoder))) {
    return false;
  }
  ComPtr<IWICBitmapDecoder> decoder(rawDecoder);

  IWICBitmapFrameDecode* rawFrame = nullptr;
  if (FAILED(decoder->GetFrame(0, &rawFrame))) {
    return false;
  }
  ComPtr<IWICBitmapFrameDecode> frame(rawFrame);

  UINT w = 0, h = 0;
  if (FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 4096 || h > 16384) {
    return false;
  }

  IWICFormatConverter* rawConverter = nullptr;
  if (FAILED(factory->CreateFormatConverter(&rawConverter))) {
    return false;
  }
  ComPtr<IWICFormatConverter> converter(rawConverter);

  if (FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppRGBA,
                                   WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom))) {
    return false;
  }

  const UINT srcW = w;
  const UINT srcH = (cropAnimatedStrip && h > w && (h % w == 0)) ? w : h;
  outRgba.resize(static_cast<size_t>(srcW) * srcH * 4u);
  WICRect rect{0, 0, static_cast<INT>(srcW), static_cast<INT>(srcH)};
  if (FAILED(converter->CopyPixels(&rect, srcW * 4u, static_cast<UINT>(outRgba.size()),
                                   outRgba.data()))) {
    outRgba.clear();
    return false;
  }
  outW = srcW;
  outH = srcH;
  return true;
}

bool decodePngMemoryWic(IWICImagingFactory* factory, const uint8_t* bytes, size_t byteCount,
                        bool cropTopSquare, uint32_t targetW, uint32_t targetH,
                        std::vector<uint8_t>& outRgba) {
  uint32_t srcW = 0, srcH = 0;
  std::vector<uint8_t> rawPixels;
  if (!decodePngNativeWic(factory, bytes, byteCount, cropTopSquare, srcW, srcH, rawPixels)) {
    return false;
  }
  if (cropTopSquare && srcH > srcW) {
    srcH = srcW;
  }
  resampleRgbaBox(rawPixels.data(), srcW, srcH, outRgba, targetW, targetH);
  return true;
}

bool readFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& outBytes) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec)) {
    return false;
  }
  std::ifstream f(path, std::ios::binary | std::ios::ate);
  if (!f.is_open()) {
    return false;
  }
  const std::streamoff sz = f.tellg();
  if (sz <= 0) {
    return false;
  }
  outBytes.resize(static_cast<size_t>(sz));
  f.seekg(0, std::ios::beg);
  return static_cast<bool>(f.read(reinterpret_cast<char*>(outBytes.data()), sz));
}

// Deterministic fast pixel hash for crisp procedural 16x16 fallback textures.
uint32_t pixHash(uint32_t x, uint32_t y, uint32_t seed) {
  uint32_t h = seed ^ (x * 374761393u) ^ (y * 668265263u);
  h = (h ^ (h >> 13)) * 1274126177u;
  return h ^ (h >> 16);
}

void setPx(std::vector<uint8_t>& img, uint32_t x, uint32_t y,
           uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) {
  const size_t i = (static_cast<size_t>(y) * 16u + x) * 4u;
  img[i + 0] = r;
  img[i + 1] = g;
  img[i + 2] = b;
  img[i + 3] = a;
}

uint8_t clampU8(int v) {
  return static_cast<uint8_t>(std::clamp(v, 0, 255));
}

std::vector<uint8_t> makeProceduralTexture(std::string_view name) {
  std::vector<uint8_t> img(16 * 16 * 4, 255);

  auto fillNoise = [&](uint8_t r, uint8_t g, uint8_t b, int amp, uint32_t seed) {
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        const int d = static_cast<int>(pixHash(x, y, seed) % (amp * 2 + 1)) - amp;
        setPx(img, x, y, clampU8(r + d), clampU8(g + d), clampU8(b + d));
      }
    }
  };

  if (name == "stone") {
    fillNoise(125, 125, 125, 14, 1);
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 15; ++x) {
        if ((pixHash(x, y, 99) & 15u) == 0u) {
          setPx(img, x, y, 108, 108, 108);
          setPx(img, x + 1, y, 115, 115, 115);
        }
      }
    }
  } else if (name == "deepslate" || name == "deepslate_top") {
    fillNoise(78, 78, 84, 12, 2);
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        if ((y % 4 == 0) && (pixHash(x, y, 202) & 3u)) {
          setPx(img, x, y, 60, 60, 66);
        }
      }
    }
  } else if (name == "cobblestone") {
    fillNoise(118, 118, 118, 18, 3);
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        if ((y % 4 == 0) || ((x + (y / 4) * 3) % 5 == 0)) {
          setPx(img, x, y, 82, 82, 82);
        }
      }
    }
  } else if (name == "bedrock") {
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        const uint8_t v = static_cast<uint8_t>(38 + (pixHash(x, y, 4) % 72));
        setPx(img, x, y, v, v, v);
      }
    }
  } else if (name == "dirt") {
    fillNoise(134, 96, 67, 14, 5);
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        if ((pixHash(x, y, 55) & 11u) == 0u) {
          setPx(img, x, y, 104, 72, 48);
        } else if ((pixHash(x, y, 56) & 31u) == 0u) {
          setPx(img, x, y, 150, 148, 142); // pebble fleck
        }
      }
    }
  } else if (name == "grass_block_top") {
    // Grayscale for biome tinting
    fillNoise(168, 168, 168, 22, 6);
  } else if (name == "grass_block_side") {
    // Base dirt side
    fillNoise(134, 96, 67, 14, 5);
    for (uint32_t x = 0; x < 16; ++x) {
      const uint32_t edge = 2 + (pixHash(x, 0, 77) % 3);
      for (uint32_t y = 0; y < edge; ++y) {
        setPx(img, x, y, 118, 92, 62);
      }
    }
  } else if (name == "grass_block_side_overlay") {
    // Grayscale top blades + transparent dirt area
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        const uint32_t edge = 2 + (pixHash(x, 0, 77) % 3);
        if (y < edge) {
          const int v = 162 + static_cast<int>(pixHash(x, y, 78) % 36) - 18;
          const uint8_t u = clampU8(v);
          setPx(img, x, y, u, u, u, 255);
        } else {
          setPx(img, x, y, 0, 0, 0, 0);
        }
      }
    }
  } else if (name == "sand") {
    fillNoise(219, 207, 163, 10, 7);
  } else if (name == "gravel") {
    fillNoise(130, 127, 126, 20, 8);
  } else if (name == "clay") {
    fillNoise(160, 166, 179, 8, 9);
  } else if (name == "sandstone" || name == "sandstone_top" || name == "sandstone_bottom") {
    fillNoise(216, 203, 155, 8, 10);
    if (name == "sandstone") {
      for (uint32_t x = 0; x < 16; ++x) {
        setPx(img, x, 3, 198, 184, 134);
        setPx(img, x, 10, 198, 184, 134);
      }
    }
  } else if (name == "snow") {
    fillNoise(240, 247, 250, 5, 11);
  } else if (name == "oak_log" || name == "spruce_log" || name == "birch_log") {
    const bool birch = (name == "birch_log");
    const bool spruce = (name == "spruce_log");
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        if (birch) {
          const bool darkSpot = ((pixHash(x / 2, y, 12) % 9) == 0);
          if (darkSpot) {
            setPx(img, x, y, 52, 50, 48);
          } else {
            const int d = static_cast<int>(pixHash(x, y, 13) % 14) - 7;
            setPx(img, x, y, clampU8(220 + d), clampU8(216 + d), clampU8(208 + d));
          }
        } else {
          const uint8_t br = spruce ? 58 : 102;
          const uint8_t bg = spruce ? 40 : 80;
          const uint8_t bb = spruce ? 24 : 49;
          const int streak = ((x % 3) == 0) ? -12 : 6;
          const int d = static_cast<int>(pixHash(x, y / 2, 14) % 13) - 6 + streak;
          setPx(img, x, y, clampU8(br + d), clampU8(bg + d), clampU8(bb + d));
        }
      }
    }
  } else if (name == "oak_log_top" || name == "birch_log_top" || name == "spruce_log_top") {
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        const bool bark = (x == 0 || x == 15 || y == 0 || y == 15);
        if (bark) {
          if (name == "birch_log_top") {
            setPx(img, x, y, 215, 212, 204);
          } else if (name == "spruce_log_top") {
            setPx(img, x, y, 58, 40, 24);
          } else {
            setPx(img, x, y, 102, 80, 49);
          }
        } else {
          const int dist = std::max(std::abs(static_cast<int>(x) - 7),
                                    std::abs(static_cast<int>(y) - 7));
          const int ring = (dist % 2 == 0) ? 10 : -8;
          setPx(img, x, y, clampU8(184 + ring), clampU8(146 + ring), clampU8(95 + ring));
        }
      }
    }
  } else if (name == "oak_planks") {
    fillNoise(162, 130, 78, 8, 15);
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        if (y % 4 == 0 || ((y / 4) % 2 == 0 ? x == 7 : x == 15)) {
          setPx(img, x, y, 116, 90, 52);
        }
      }
    }
  } else if (name == "oak_leaves" || name == "birch_leaves" || name == "spruce_leaves") {
    // Grayscale leaves with cutout holes for biome tint
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        const uint32_t h = pixHash(x, y, name == "spruce_leaves" ? 16u : 17u);
        if ((h % 5u) == 0u) {
          setPx(img, x, y, 0, 0, 0, 0);
        } else {
          const uint8_t v = static_cast<uint8_t>(140 + (h % 70));
          setPx(img, x, y, v, v, v, 255);
        }
      }
    }
  } else if (name == "water_still") {
    // Grayscale wavy water with semi-transparent alpha
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        const int wave = static_cast<int>(std::sin((x + y * 0.7) * 0.9) * 16.0);
        const uint8_t v = clampU8(198 + wave);
        setPx(img, x, y, v, v, v, 210);
      }
    }
  } else if (name == "ice") {
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        const bool streak = ((x + y) % 7 == 0) && (x > 2 && x < 13);
        if (streak) {
          setPx(img, x, y, 220, 240, 255, 215);
        } else {
          setPx(img, x, y, 145, 195, 250, 185);
        }
      }
    }
  } else if (name == "glass") {
    for (uint32_t y = 0; y < 16; ++y) {
      for (uint32_t x = 0; x < 16; ++x) {
        const bool border = (x == 0 || x == 15 || y == 0 || y == 15);
        const bool glint = ((x == 3 && y == 3) || (x == 4 && y == 2) ||
                            (x == 11 && y == 12) || (x == 12 && y == 11));
        if (border) {
          setPx(img, x, y, 175, 210, 225, 255);
        } else if (glint) {
          setPx(img, x, y, 235, 248, 255, 255);
        } else {
          setPx(img, x, y, 0, 0, 0, 0);
        }
      }
    }
  } else if (name == "coal_ore" || name == "iron_ore" || name == "diamond_ore") {
    fillNoise(125, 125, 125, 14, 1);
    uint8_t orR = 32, orG = 32, orB = 34;
    if (name == "iron_ore") {
      orR = 216;
      orG = 175;
      orB = 147;
    } else if (name == "diamond_ore") {
      orR = 74;
      orG = 237;
      orB = 217;
    }
    for (uint32_t y = 2; y < 14; ++y) {
      for (uint32_t x = 2; x < 14; ++x) {
        if ((pixHash(x, y, 21) % 7u) == 0u) {
          setPx(img, x, y, orR, orG, orB);
          if (x + 1 < 15) {
            setPx(img, x + 1, y, orR, orG, orB);
          }
        }
      }
    }
  } else if (name == "short_grass") {
    std::fill(img.begin(), img.end(), uint8_t{0});
    for (uint32_t x = 2; x < 14; x += 2) {
      const uint32_t h = 5 + (pixHash(x, 0, 30) % 8);
      for (uint32_t y = 15; y >= 16 - h; --y) {
        const uint8_t v = static_cast<uint8_t>(160 + ((15 - y) * 6));
        setPx(img, x, y, v, v, v, 255);
        if (y < 12 && x + 1 < 15 && (pixHash(x, y, 31) & 1u)) {
          setPx(img, x + 1, y, v, v, v, 255);
        }
      }
    }
  } else if (name == "poppy" || name == "dandelion") {
    std::fill(img.begin(), img.end(), uint8_t{0});
    for (uint32_t y = 8; y < 16; ++y) {
      setPx(img, 7, y, 64, 138, 42, 255);
      setPx(img, 8, y, 52, 118, 36, 255);
    }
    setPx(img, 6, 12, 64, 138, 42, 255);
    setPx(img, 9, 11, 64, 138, 42, 255);
    const bool isPoppy = (name == "poppy");
    for (uint32_t y = 4; y <= 8; ++y) {
      for (uint32_t x = 5; x <= 10; ++x) {
        const int dx = static_cast<int>(x) - 7;
        const int dy = static_cast<int>(y) - 6;
        if (dx * dx + dy * dy <= 6) {
          if (isPoppy) {
            setPx(img, x, y, (dx == 0 && dy == 0) ? 45 : 214,
                  (dx == 0 && dy == 0) ? 20 : 34,
                  (dx == 0 && dy == 0) ? 20 : 34, 255);
          } else {
            setPx(img, x, y, 246, (dx == 0 && dy == 0) ? 185 : 220, 42, 255);
          }
        }
      }
    }
  } else {
    fillNoise(180, 180, 180, 16, 99);
  }

  return img;
}

} // namespace

bool decodePngNative(const uint8_t* bytes, size_t byteCount, bool cropAnimatedStrip,
                     uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outRgba) {
  if (decodePngNativeFast(bytes, byteCount, cropAnimatedStrip, outW, outH, outRgba)) {
    return true;
  }
  WicSession wic;
  return decodePngNativeWic(wic.factory.get(), bytes, byteCount, cropAnimatedStrip,
                            outW, outH, outRgba);
}

bool decodePngToRgba(const uint8_t* bytes, size_t byteCount, bool cropTopSquare,
                     uint32_t targetW, uint32_t targetH, std::vector<uint8_t>& outRgba) {
  uint32_t srcW = 0, srcH = 0;
  std::vector<uint8_t> rawPixels;
  if (decodePngNativeFast(bytes, byteCount, cropTopSquare, srcW, srcH, rawPixels)) {
    if (cropTopSquare && srcH > srcW) {
      srcH = srcW;
    }
    resampleRgbaBox(rawPixels.data(), srcW, srcH, outRgba, targetW, targetH);
    return true;
  }
  WicSession wic;
  return decodePngMemoryWic(wic.factory.get(), bytes, byteCount, cropTopSquare,
                            targetW, targetH, outRgba);
}

bool readBinaryFile(const std::filesystem::path& path, std::vector<uint8_t>& outBytes) {
  return readFileBytes(path, outBytes);
}

std::vector<uint8_t> makeProceduralBlockTexture(std::string_view shortName) {
  return makeProceduralTexture(shortName);
}

void buildFallbackColormaps(BiomeColormapData& out) {
  out.grassRgba.resize(256 * 256 * 4);
  out.foliageRgba.resize(256 * 256 * 4);
  for (uint32_t y = 0; y < 256; ++y) {
    for (uint32_t x = 0; x < 256; ++x) {
      const float t = 1.0f - static_cast<float>(x) / 255.0f;
      const float d = 1.0f - static_cast<float>(y) / 255.0f;
      // Approximate Minecraft grass & foliage color triangle
      const float gr = std::clamp(0.45f + 0.35f * t * (1.0f - d) - 0.15f * d, 0.2f, 0.85f);
      const float gg = std::clamp(0.55f + 0.30f * d + 0.10f * t, 0.4f, 0.90f);
      const float gb = std::clamp(0.28f + 0.25f * (1.0f - t) * (1.0f - d * 0.5f), 0.15f, 0.65f);

      const size_t i = (static_cast<size_t>(y) * 256u + x) * 4u;
      out.grassRgba[i + 0] = clampU8(static_cast<int>(gr * 255.0f));
      out.grassRgba[i + 1] = clampU8(static_cast<int>(gg * 255.0f));
      out.grassRgba[i + 2] = clampU8(static_cast<int>(gb * 255.0f));
      out.grassRgba[i + 3] = 255;

      out.foliageRgba[i + 0] = clampU8(static_cast<int>(gr * 0.88f * 255.0f));
      out.foliageRgba[i + 1] = clampU8(static_cast<int>(gg * 0.92f * 255.0f));
      out.foliageRgba[i + 2] = clampU8(static_cast<int>(gb * 0.80f * 255.0f));
      out.foliageRgba[i + 3] = 255;
    }
  }
}

void loadColormapsFromJar(const JarArchive& jar, BiomeColormapData& out) {
  buildFallbackColormaps(out);
  if (!jar.isOpen()) {
    return;
  }
  std::vector<uint8_t> pngBytes;
  if (jar.readEntry("assets/minecraft/textures/colormap/grass.png", pngBytes)) {
    std::vector<uint8_t> decoded;
    if (decodePngToRgba(pngBytes.data(), pngBytes.size(), false, 256, 256, decoded)) {
      out.grassRgba = std::move(decoded);
    }
  }
  if (jar.readEntry("assets/minecraft/textures/colormap/foliage.png", pngBytes)) {
    std::vector<uint8_t> decoded;
    if (decodePngToRgba(pngBytes.data(), pngBytes.size(), false, 256, 256, decoded)) {
      out.foliageRgba = std::move(decoded);
    }
  }
}

TextureAlphaKind classifyTextureAlpha(const std::vector<uint8_t>& rgba16) {
  bool hasZero = false;
  bool hasMid = false;
  for (size_t i = 3; i < rgba16.size(); i += 4) {
    const uint8_t a = rgba16[i];
    if (a == 0) {
      hasZero = true;
    } else if (a < 255) {
      hasMid = true;
      break;
    }
  }
  if (hasMid) {
    return TextureAlphaKind::Translucent;
  }
  if (hasZero) {
    return TextureAlphaKind::Cutout;
  }
  return TextureAlphaKind::Opaque;
}

namespace {

void alphaBleed(std::vector<uint8_t>& rgba, uint32_t w, uint32_t h) {
  std::vector<uint8_t> work = rgba;
  for (int pass = 0; pass < 8; ++pass) {
    bool changed = false;
    std::vector<uint8_t> next = work;
    for (uint32_t y = 0; y < h; ++y) {
      for (uint32_t x = 0; x < w; ++x) {
        const size_t idx = (static_cast<size_t>(y) * w + x) * 4u;
        if (work[idx + 3] >= 128) {
          continue;
        }
        uint32_t sumR = 0, sumG = 0, sumB = 0, cnt = 0;
        for (int dy = -1; dy <= 1; ++dy) {
          for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) {
              continue;
            }
            const int nx = static_cast<int>(x) + dx;
            const int ny = static_cast<int>(y) + dy;
            if (nx < 0 || ny < 0 || nx >= static_cast<int>(w) || ny >= static_cast<int>(h)) {
              continue;
            }
            const size_t nidx = (static_cast<size_t>(ny) * w + static_cast<uint32_t>(nx)) * 4u;
            if (work[nidx + 3] >= 128 || (pass > 0 && (work[nidx + 0] | work[nidx + 1] | work[nidx + 2]) != 0)) {
              sumR += work[nidx + 0];
              sumG += work[nidx + 1];
              sumB += work[nidx + 2];
              ++cnt;
            }
          }
        }
        if (cnt > 0 && (work[idx + 0] | work[idx + 1] | work[idx + 2]) == 0) {
          next[idx + 0] = static_cast<uint8_t>((sumR + cnt / 2) / cnt);
          next[idx + 1] = static_cast<uint8_t>((sumG + cnt / 2) / cnt);
          next[idx + 2] = static_cast<uint8_t>((sumB + cnt / 2) / cnt);
          changed = true;
        }
      }
    }
    work = std::move(next);
    if (!changed) {
      break;
    }
  }
  // Preserve original alpha channel, keep bled RGB.
  for (size_t i = 0; i < rgba.size(); i += 4) {
    rgba[i + 0] = work[i + 0];
    rgba[i + 1] = work[i + 1];
    rgba[i + 2] = work[i + 2];
  }
}

float computeAlphaCoverage(const std::vector<uint8_t>& rgba, float alphaScale = 1.0f) {
  const size_t total = rgba.size() / 4;
  if (total == 0) {
    return 0.0f;
  }
  size_t covered = 0;
  for (size_t i = 0; i < total; ++i) {
    const float a = std::min(255.0f, static_cast<float>(rgba[i * 4 + 3]) * alphaScale);
    if (a >= 128.0f) {
      ++covered;
    }
  }
  return static_cast<float>(covered) / static_cast<float>(total);
}

void generateLayerMips(const std::vector<uint8_t>& baseMip, uint32_t tileW, uint32_t tileH,
                       bool isCutout, uint32_t mipLevels,
                       std::vector<std::vector<uint8_t>>& outLayerMips) {
  outLayerMips.resize(mipLevels);
  outLayerMips[0] = baseMip;
  if (isCutout) {
    alphaBleed(outLayerMips[0], tileW, tileH);
  }
  const float targetCoverage = isCutout ? computeAlphaCoverage(outLayerMips[0]) : 0.0f;

  uint32_t prevW = tileW;
  uint32_t prevH = tileH;
  for (uint32_t m = 1; m < mipLevels; ++m) {
    const uint32_t dstW = std::max(1u, prevW >> 1);
    const uint32_t dstH = std::max(1u, prevH >> 1);
    const auto& src = outLayerMips[m - 1];
    auto& dst = outLayerMips[m];
    dst.resize(static_cast<size_t>(dstW) * dstH * 4u);

    for (uint32_t y = 0; y < dstH; ++y) {
      for (uint32_t x = 0; x < dstW; ++x) {
        uint32_t sumR = 0, sumG = 0, sumB = 0, sumA = 0, weightSum = 0;
        for (uint32_t oy = 0; oy < 2; ++oy) {
          for (uint32_t ox = 0; ox < 2; ++ox) {
            const uint32_t sx = std::min(prevW - 1, x * 2 + ox);
            const uint32_t sy = std::min(prevH - 1, y * 2 + oy);
            const size_t si = (static_cast<size_t>(sy) * prevW + sx) * 4u;
            const uint32_t a = src[si + 3];
            const uint32_t w = isCutout ? (a >= 128 ? a : 1u) : 1u;
            sumR += src[si + 0] * w;
            sumG += src[si + 1] * w;
            sumB += src[si + 2] * w;
            sumA += a;
            weightSum += w;
          }
        }
        const size_t di = (static_cast<size_t>(y) * dstW + x) * 4u;
        dst[di + 0] = static_cast<uint8_t>((sumR + weightSum / 2) / weightSum);
        dst[di + 1] = static_cast<uint8_t>((sumG + weightSum / 2) / weightSum);
        dst[di + 2] = static_cast<uint8_t>((sumB + weightSum / 2) / weightSum);
        dst[di + 3] = static_cast<uint8_t>((sumA + 2) / 4);
      }
    }

    if (isCutout && targetCoverage > 0.0f) {
      float lo = 0.0f;
      float hi = 8.0f;
      for (int iter = 0; iter < 24; ++iter) {
        const float mid = 0.5f * (lo + hi);
        const float cov = computeAlphaCoverage(dst, mid);
        if (cov < targetCoverage) {
          lo = mid;
        } else {
          hi = mid;
        }
      }
      const float bestScale = 0.5f * (lo + hi);
      for (size_t i = 3; i < dst.size(); i += 4) {
        dst[i] = clampU8(static_cast<int>(std::lround(static_cast<float>(dst[i]) * bestScale)));
      }
    }

    prevW = dstW;
    prevH = dstH;
  }
}

void scaleSquareTileRgba(const std::vector<uint8_t>& src, uint32_t srcTile,
                         uint32_t dstTile, std::vector<uint8_t>& dst) {
  if (srcTile == dstTile && src.size() == static_cast<size_t>(dstTile) * dstTile * 4u) {
    dst = src;
    return;
  }
  if (src.empty() || srcTile == 0) {
    dst.assign(static_cast<size_t>(dstTile) * dstTile * 4u, 255u);
    return;
  }
  if (srcTile < dstTile && (dstTile % srcTile) == 0u) {
    // Crisp integer nearest-neighbor upscale (e.g. 16x16 -> 32x32 with zero blur)
    const uint32_t scale = dstTile / srcTile;
    dst.resize(static_cast<size_t>(dstTile) * dstTile * 4u);
    for (uint32_t y = 0; y < dstTile; ++y) {
      const uint32_t sy = y / scale;
      for (uint32_t x = 0; x < dstTile; ++x) {
        const uint32_t sx = x / scale;
        const size_t si = (static_cast<size_t>(sy) * srcTile + sx) * 4u;
        const size_t di = (static_cast<size_t>(y) * dstTile + x) * 4u;
        dst[di + 0] = src[si + 0];
        dst[di + 1] = src[si + 1];
        dst[di + 2] = src[si + 2];
        dst[di + 3] = src[si + 3];
      }
    }
    return;
  }
  resampleRgbaBox(src.data(), srcTile, srcTile, dst, dstTile, dstTile);
}

} // namespace

void buildAtlasFromLayers(const std::vector<std::vector<uint8_t>>& layerBaseRgba,
                          const std::vector<bool>& layerIsCutout,
                          TextureAtlasArray& outAtlas,
                          uint32_t targetTileSize) {
  const uint32_t tile = (targetTileSize >= 32u) ? 32u : 16u;
  const uint32_t mipLevels = (tile == 32u) ? 6u : 5u;
  const uint32_t layerCount = static_cast<uint32_t>(layerBaseRgba.size());
  outAtlas.width = tile;
  outAtlas.height = tile;
  outAtlas.mipLevels = mipLevels;
  outAtlas.layerCount = layerCount;
  outAtlas.mips.resize(mipLevels);
  for (uint32_t m = 0; m < mipLevels; ++m) {
    const uint32_t mw = std::max(1u, tile >> m);
    const uint32_t mh = std::max(1u, tile >> m);
    outAtlas.mips[m].resize(static_cast<size_t>(layerCount) * mw * mh * 4u);
  }

  std::vector<std::vector<uint8_t>> perLayerMips;
  std::vector<uint8_t> tileRgba;
  for (uint32_t layer = 0; layer < layerCount; ++layer) {
    const bool isCutout = (layer < layerIsCutout.size()) ? layerIsCutout[layer] : false;
    const std::vector<uint8_t>& base = layerBaseRgba[layer];
    uint32_t srcTile = 0;
    if (base.size() == 16u * 16u * 4u) srcTile = 16u;
    else if (base.size() == 32u * 32u * 4u) srcTile = 32u;
    else if (base.size() == 64u * 64u * 4u) srcTile = 64u;
    scaleSquareTileRgba(base, srcTile, tile, tileRgba);

    generateLayerMips(tileRgba, tile, tile, isCutout, mipLevels, perLayerMips);
    for (uint32_t m = 0; m < mipLevels; ++m) {
      const uint32_t mw = std::max(1u, tile >> m);
      const uint32_t mh = std::max(1u, tile >> m);
      const size_t layerBytes = static_cast<size_t>(mw) * mh * 4u;
      std::memcpy(outAtlas.mips[m].data() + static_cast<size_t>(layer) * layerBytes,
                  perLayerMips[m].data(), layerBytes);
    }
  }
}

namespace {

uint16_t sampleColormapImpl(const std::vector<uint8_t>& rgba, float temp, float downfall) {
  if (rgba.size() < 256u * 256u * 4u) {
    return BiomeColormapData::packRgb565(120, 185, 78);
  }
  const float t = std::clamp(temp, 0.0f, 1.0f);
  const float d = std::clamp(downfall, 0.0f, 1.0f) * t;
  const uint32_t x = static_cast<uint32_t>(std::clamp(static_cast<int>((1.0f - t) * 255.0f), 0, 255));
  const uint32_t y = static_cast<uint32_t>(std::clamp(static_cast<int>((1.0f - d) * 255.0f), 0, 255));
  const size_t idx = (static_cast<size_t>(y) * 256u + x) * 4u;
  return BiomeColormapData::packRgb565(rgba[idx + 0], rgba[idx + 1], rgba[idx + 2]);
}

} // namespace

uint16_t BiomeColormapData::packRgb565(uint8_t r, uint8_t g, uint8_t b) {
  return static_cast<uint16_t>(((static_cast<uint16_t>(r) >> 3) << 11) |
                               ((static_cast<uint16_t>(g) >> 2) << 5) |
                               (static_cast<uint16_t>(b) >> 3));
}

uint16_t BiomeColormapData::sampleGrassRgb565(float temp, float downfall) const {
  return sampleColormapImpl(grassRgba, temp, downfall);
}

uint16_t BiomeColormapData::sampleFoliageRgb565(float temp, float downfall) const {
  return sampleColormapImpl(foliageRgba, temp, downfall);
}

std::filesystem::path pathFromUtf8(const std::string& utf8) {
  if (utf8.empty()) {
    return {};
  }
  const int wlen = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                                       nullptr, 0);
  if (wlen <= 0) {
    return std::filesystem::path(utf8);
  }
  std::wstring wide(static_cast<size_t>(wlen), L'\0');
  MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()),
                      wide.data(), wlen);
  return std::filesystem::path(wide);
}

std::string utf8FromWide(const std::wstring& wide) {
  if (wide.empty()) {
    return {};
  }
  const int len = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                      nullptr, 0, nullptr, nullptr);
  if (len <= 0) {
    return {};
  }
  std::string out(static_cast<size_t>(len), '\0');
  WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                      out.data(), len, nullptr, nullptr);
  return out;
}

AssetPack loadAssetPack(const std::filesystem::path& clientJarPath,
                        const std::filesystem::path& fallbackAssetDir) {
  AssetPack pack;
  WicSession wic;

  JarArchive jar;
  const bool hasJar = jar.open(clientJarPath);
  if (!clientJarPath.empty() && !hasJar) {
    std::cerr << "[assets] Warning: unable to open client JAR '"
              << utf8FromWide(clientJarPath.wstring()) << "', using directory/procedural fallbacks.\n";
  }

  // Load colormaps (256x256)
  loadColormapsFromJar(jar, pack.colormaps);

  struct LayerSpec {
    std::string primary;
    std::string alt;
    bool isCutout;
  };

  // NOTE: grass_block_side MUST be immediately followed by grass_block_side_overlay!
  const std::vector<LayerSpec> layerSpecs = {
      {"stone", "", false},
      {"dirt", "", false},
      {"grass_block_top", "", false},
      {"grass_block_side", "", false},
      {"grass_block_side_overlay", "", true},
      {"cobblestone", "", false},
      {"bedrock", "", false},
      {"sand", "", false},
      {"gravel", "", false},
      {"oak_log", "", false},
      {"oak_log_top", "", false},
      {"oak_leaves", "", true},
      {"birch_log", "", false},
      {"birch_log_top", "", false},
      {"birch_leaves", "", true},
      {"spruce_log", "", false},
      {"spruce_log_top", "", false},
      {"spruce_leaves", "", true},
      {"water_still", "", false},
      {"short_grass", "grass", true},
      {"poppy", "", true},
      {"dandelion", "", true},
      {"glass", "", true},
      {"ice", "", false},
      {"snow", "", false},
      {"deepslate", "", false},
      {"deepslate_top", "", false},
      {"coal_ore", "", false},
      {"iron_ore", "", false},
      {"diamond_ore", "", false},
      {"oak_planks", "", false},
      {"clay", "", false},
      {"sandstone", "", false},
      {"sandstone_top", "", false},
      {"sandstone_bottom", "", false},
  };

  std::unordered_map<std::string, uint16_t> texIndex;
  const uint32_t layerCount = static_cast<uint32_t>(layerSpecs.size());

  auto tryLoadTex = [&](const std::string& name, std::vector<uint8_t>& outRgba,
                        bool& fromJar, bool& fromDir) -> bool {
    if (name.empty()) {
      return false;
    }
    std::vector<uint8_t> pngBytes;
    if (hasJar && wic.factory &&
        jar.readEntry("assets/minecraft/textures/block/" + name + ".png", pngBytes) &&
        decodePngMemoryWic(wic.factory.get(), pngBytes.data(), pngBytes.size(),
                           true, 16, 16, outRgba)) {
      fromJar = true;
      return true;
    }
    if (!fallbackAssetDir.empty() && wic.factory) {
      const std::filesystem::path p1 = fallbackAssetDir / "textures" / "block" / (name + ".png");
      const std::filesystem::path p2 = fallbackAssetDir / (name + ".png");
      if ((readFileBytes(p1, pngBytes) || readFileBytes(p2, pngBytes)) &&
          decodePngMemoryWic(wic.factory.get(), pngBytes.data(), pngBytes.size(),
                             true, 16, 16, outRgba)) {
        fromDir = true;
        return true;
      }
    }
    return false;
  };

  std::vector<std::vector<uint8_t>> layerBaseRgba(layerCount);
  std::vector<bool> layerIsCutout(layerCount, false);
  for (uint32_t layer = 0; layer < layerCount; ++layer) {
    const auto& spec = layerSpecs[layer];
    texIndex[spec.primary] = static_cast<uint16_t>(layer);
    layerIsCutout[layer] = spec.isCutout;

    bool fromJar = false;
    bool fromDir = false;
    if (!tryLoadTex(spec.primary, layerBaseRgba[layer], fromJar, fromDir) &&
        !tryLoadTex(spec.alt, layerBaseRgba[layer], fromJar, fromDir)) {
      layerBaseRgba[layer] = makeProceduralTexture(spec.primary);
      ++pack.generatedFallback;
    } else if (fromJar) {
      ++pack.loadedFromJar;
    } else {
      ++pack.loadedFromDir;
    }
  }
  buildAtlasFromLayers(layerBaseRgba, layerIsCutout, pack.blockTextures);

  // Populate BlockRenderInfo table indexed by RenderBlockId
  pack.blockInfos.assign(static_cast<size_t>(RenderBlockId::Count), BlockRenderInfo{});

  auto setBlock = [&](RenderBlockId id, uint16_t px, uint16_t nx, uint16_t py, uint16_t ny,
                      uint16_t pz, uint16_t nz, RenderLayer layer, bool occludes,
                      bool cullSameType, TintMode tint, uint16_t overlayTex = 0) {
    auto& info = pack.blockInfos[static_cast<size_t>(id)];
    info.faceTex[0] = static_cast<uint32_t>(px) | (static_cast<uint32_t>(nx) << 16);
    info.faceTex[1] = static_cast<uint32_t>(py) | (static_cast<uint32_t>(ny) << 16);
    info.faceTex[2] = static_cast<uint32_t>(pz) | (static_cast<uint32_t>(nz) << 16);
    info.meta = packBlockMeta(layer, occludes, cullSameType, static_cast<uint8_t>(tint), overlayTex);
  };

  auto setAll = [&](RenderBlockId id, const std::string& tex, RenderLayer layer, bool occludes,
                    bool cullSameType, TintMode tint) {
    const uint16_t t = texIndex.at(tex);
    setBlock(id, t, t, t, t, t, t, layer, occludes, cullSameType, tint, 0);
  };

  setBlock(RenderBlockId::Air, 0, 0, 0, 0, 0, 0, RL_Air, false, false, TM_None);
  setAll(RenderBlockId::Stone, "stone", RL_Opaque, true, false, TM_None);
  setAll(RenderBlockId::Dirt, "dirt", RL_Opaque, true, false, TM_None);

  {
    const uint16_t side = texIndex.at("grass_block_side");
    const uint16_t overlay = texIndex.at("grass_block_side_overlay");
    const uint16_t top = texIndex.at("grass_block_top");
    const uint16_t bot = texIndex.at("dirt");
    setBlock(RenderBlockId::GrassBlock, side, side, top, bot, side, side,
             RL_Opaque, true, false, TM_GrassTopAndOverlay, overlay);
  }

  setAll(RenderBlockId::Cobblestone, "cobblestone", RL_Opaque, true, false, TM_None);
  setAll(RenderBlockId::Bedrock, "bedrock", RL_Opaque, true, false, TM_None);
  setAll(RenderBlockId::Sand, "sand", RL_Opaque, true, false, TM_None);
  setAll(RenderBlockId::Gravel, "gravel", RL_Opaque, true, false, TM_None);

  {
    const uint16_t s = texIndex.at("oak_log");
    const uint16_t tb = texIndex.at("oak_log_top");
    setBlock(RenderBlockId::OakLog, s, s, tb, tb, s, s, RL_Opaque, true, false, TM_None);
  }
  setAll(RenderBlockId::OakLeaves, "oak_leaves", RL_CutoutCube, false, false, TM_Foliage);
  pack.blockInfos[static_cast<size_t>(RenderBlockId::OakLeaves)].meta |= kBlockFlagSmartLeaf;

  {
    const uint16_t s = texIndex.at("birch_log");
    const uint16_t tb = texIndex.at("birch_log_top");
    setBlock(RenderBlockId::BirchLog, s, s, tb, tb, s, s, RL_Opaque, true, false, TM_None);
  }
  setAll(RenderBlockId::BirchLeaves, "birch_leaves", RL_CutoutCube, false, false, TM_Foliage);
  pack.blockInfos[static_cast<size_t>(RenderBlockId::BirchLeaves)].meta |= kBlockFlagSmartLeaf;

  {
    const uint16_t s = texIndex.at("spruce_log");
    const uint16_t tb = texIndex.at("spruce_log_top");
    setBlock(RenderBlockId::SpruceLog, s, s, tb, tb, s, s, RL_Opaque, true, false, TM_None);
  }
  setAll(RenderBlockId::SpruceLeaves, "spruce_leaves", RL_CutoutCube, false, false, TM_Foliage);
  pack.blockInfos[static_cast<size_t>(RenderBlockId::SpruceLeaves)].meta |= kBlockFlagSmartLeaf;

  setAll(RenderBlockId::Water, "water_still", RL_Water, false, true, TM_Water);
  setAll(RenderBlockId::TallGrass, "short_grass", RL_CrossPlant, false, false, TM_Grass);
  setAll(RenderBlockId::Poppy, "poppy", RL_CrossPlant, false, false, TM_None);
  setAll(RenderBlockId::Dandelion, "dandelion", RL_CrossPlant, false, false, TM_None);
  setAll(RenderBlockId::Glass, "glass", RL_CutoutCube, false, true, TM_None);
  setAll(RenderBlockId::Ice, "ice", RL_TranslucentCube, false, true, TM_None);
  setAll(RenderBlockId::SnowBlock, "snow", RL_Opaque, true, false, TM_None);

  {
    const uint16_t s = texIndex.at("deepslate");
    const uint16_t tb = texIndex.at("deepslate_top");
    setBlock(RenderBlockId::Deepslate, s, s, tb, tb, s, s, RL_Opaque, true, false, TM_None);
  }

  setAll(RenderBlockId::CoalOre, "coal_ore", RL_Opaque, true, false, TM_None);
  setAll(RenderBlockId::IronOre, "iron_ore", RL_Opaque, true, false, TM_None);
  setAll(RenderBlockId::DiamondOre, "diamond_ore", RL_Opaque, true, false, TM_None);
  setAll(RenderBlockId::OakPlanks, "oak_planks", RL_Opaque, true, false, TM_None);
  setAll(RenderBlockId::Clay, "clay", RL_Opaque, true, false, TM_None);

  {
    const uint16_t s = texIndex.at("sandstone");
    const uint16_t t = texIndex.at("sandstone_top");
    const uint16_t b = texIndex.at("sandstone_bottom");
    setBlock(RenderBlockId::SandStone, s, s, t, b, s, s, RL_Opaque, true, false, TM_None);
  }

  return pack;
}

void buildVanillaLightmap(float timeOfDay, float gamma,
                          std::array<uint8_t, 16 * 16 * 4>& outRgba) {
  constexpr float kTwoPi = 6.2831853071795864769f;
  // timeOfDay: 0.25 = noon, 0.5 = sunset, 0.75 = midnight, 0.0/1.0 = sunrise
  const float sunElev = std::sin(timeOfDay * kTwoPi);
  const float dayFactor = std::clamp((sunElev + 0.15f) / 0.55f, 0.0f, 1.0f);
  const float twilight = std::exp(-std::pow(sunElev / 0.22f, 2.0f));
  const float skyFactor = 0.14f + 0.86f * dayFactor;

  // Sky light color: cool daylight -> warm sunset -> moonlit blue night
  const float skyTintR = 0.42f * (1.0f - dayFactor) + 1.00f * dayFactor + 0.18f * twilight;
  const float skyTintG = 0.50f * (1.0f - dayFactor) + 0.99f * dayFactor - 0.04f * twilight;
  const float skyTintB = 0.80f * (1.0f - dayFactor) + 1.00f * dayFactor - 0.18f * twilight;

  // Minecraft DimensionType.getBrightness curve
  auto mcCurve = [](int level) -> float {
    const float f = static_cast<float>(level) / 15.0f;
    return f / (4.0f - 3.0f * f);
  };

  auto notGamma = [](float x) -> float {
    const float inv = 1.0f - std::clamp(x, 0.0f, 1.0f);
    return 1.0f - inv * inv * inv * inv;
  };

  const float clampedGamma = std::clamp(gamma, 0.0f, 1.0f);
  const float darkMin = 0.045f; // subtle cave floor so dark areas still show block shading

  for (int sky = 0; sky < 16; ++sky) {
    const float sRaw = mcCurve(sky) * skyFactor;
    for (int block = 0; block < 16; ++block) {
      const float bRaw = mcCurve(block);

      // Warm torch tint (#ffd296-like curve, slightly redder at low block light)
      const float br = bRaw * 1.05f;
      const float bg = bRaw * (0.64f + 0.24f * bRaw);
      const float bb = bRaw * (0.28f + 0.36f * bRaw * bRaw);

      const float sr = sRaw * skyTintR;
      const float sg = sRaw * skyTintG;
      const float sb = sRaw * skyTintB;

      // Combine sky + torchlight cleanly without washing out highlights
      float r = darkMin + sr + br * (1.0f - 0.35f * sr);
      float g = darkMin + sg + bg * (1.0f - 0.35f * sg);
      float b = darkMin + sb + bb * (1.0f - 0.35f * sb);

      // Apply vanilla brightness/gamma boost
      r = r + (notGamma(r) - r) * clampedGamma;
      g = g + (notGamma(g) - g) * clampedGamma;
      b = b + (notGamma(b) - b) * clampedGamma;

      // Subtle saturation & clamp
      r = std::clamp(r, 0.0f, 1.0f);
      g = std::clamp(g, 0.0f, 1.0f);
      b = std::clamp(b, 0.0f, 1.0f);

      const size_t idx = (static_cast<size_t>(sky) * 16u + static_cast<size_t>(block)) * 4u;
      outRgba[idx + 0] = static_cast<uint8_t>(std::lround(r * 255.0f));
      outRgba[idx + 1] = static_cast<uint8_t>(std::lround(g * 255.0f));
      outRgba[idx + 2] = static_cast<uint8_t>(std::lround(b * 255.0f));
      outRgba[idx + 3] = 255;
    }
  }
}

bool saveRgbaImage(const std::filesystem::path& path, const uint8_t* rgba,
                   uint32_t width, uint32_t height) {
  if (!rgba || width == 0 || height == 0 || path.empty()) {
    return false;
  }

  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }

  WicSession wic;
  if (!wic.factory) {
    return false;
  }

  std::wstring ext = path.extension().wstring();
  for (wchar_t& ch : ext) {
    ch = static_cast<wchar_t>(towlower(ch));
  }
  const bool isBmp = (ext == L".bmp");
  const GUID containerFormat = isBmp ? GUID_ContainerFormatBmp : GUID_ContainerFormatPng;

  // Swizzle RGBA -> BGRA so source WIC bitmap uses universal 32bppBGRA.
  std::vector<uint8_t> bgra(static_cast<size_t>(width) * height * 4u);
  for (size_t i = 0; i < bgra.size(); i += 4) {
    bgra[i + 0] = rgba[i + 2];
    bgra[i + 1] = rgba[i + 1];
    bgra[i + 2] = rgba[i + 0];
    bgra[i + 3] = rgba[i + 3];
  }

  IWICBitmap* rawBmp = nullptr;
  if (FAILED(wic.factory->CreateBitmapFromMemory(
          width, height, GUID_WICPixelFormat32bppBGRA, width * 4u,
          static_cast<UINT>(bgra.size()), bgra.data(), &rawBmp))) {
    return false;
  }
  ComPtr<IWICBitmap> srcBmp(rawBmp);

  IWICStream* rawStream = nullptr;
  if (FAILED(wic.factory->CreateStream(&rawStream))) {
    return false;
  }
  ComPtr<IWICStream> stream(rawStream);
  if (FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) {
    return false;
  }

  IWICBitmapEncoder* rawEncoder = nullptr;
  if (FAILED(wic.factory->CreateEncoder(containerFormat, nullptr, &rawEncoder))) {
    return false;
  }
  ComPtr<IWICBitmapEncoder> encoder(rawEncoder);
  if (FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache))) {
    return false;
  }

  IWICBitmapFrameEncode* rawFrame = nullptr;
  if (FAILED(encoder->CreateNewFrame(&rawFrame, nullptr))) {
    return false;
  }
  ComPtr<IWICBitmapFrameEncode> frame(rawFrame);
  if (FAILED(frame->Initialize(nullptr))) {
    return false;
  }
  if (FAILED(frame->SetSize(width, height))) {
    return false;
  }

  WICPixelFormatGUID targetFmt = isBmp ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
  if (FAILED(frame->SetPixelFormat(&targetFmt))) {
    return false;
  }

  if (isBmp || !IsEqualGUID(targetFmt, GUID_WICPixelFormat32bppBGRA)) {
    IWICFormatConverter* rawConv = nullptr;
    if (FAILED(wic.factory->CreateFormatConverter(&rawConv))) {
      return false;
    }
    ComPtr<IWICFormatConverter> conv(rawConv);
    if (FAILED(conv->Initialize(srcBmp.get(), targetFmt, WICBitmapDitherTypeNone,
                                nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
      return false;
    }
    if (FAILED(frame->WriteSource(conv.get(), nullptr))) {
      return false;
    }
  } else {
    if (FAILED(frame->WriteSource(srcBmp.get(), nullptr))) {
      return false;
    }
  }

  if (FAILED(frame->Commit())) {
    return false;
  }
  return SUCCEEDED(encoder->Commit());
}

struct StreamingImageWriter::Impl {
  WicSession wic;
  ComPtr<IWICStream> stream;
  ComPtr<IWICBitmapEncoder> encoder;
  ComPtr<IWICBitmapFrameEncode> frame;
  std::vector<uint8_t> scratch;
  uint32_t width = 0;
  uint32_t height = 0;
  uint32_t rowsWritten = 0;
  bool isBmp = false;
  bool open = false;
};

StreamingImageWriter::StreamingImageWriter() = default;
StreamingImageWriter::~StreamingImageWriter() = default;

bool StreamingImageWriter::begin(const std::filesystem::path& path, uint32_t width, uint32_t height) {
  impl_.reset();
  if (width == 0 || height == 0 || path.empty()) {
    return false;
  }
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  auto st = std::make_unique<Impl>();
  if (!st->wic.factory) {
    return false;
  }
  std::wstring ext = path.extension().wstring();
  for (wchar_t& ch : ext) {
    ch = static_cast<wchar_t>(towlower(ch));
  }
  st->isBmp = (ext == L".bmp");
  const GUID containerFormat = st->isBmp ? GUID_ContainerFormatBmp : GUID_ContainerFormatPng;

  IWICStream* rawStream = nullptr;
  if (FAILED(st->wic.factory->CreateStream(&rawStream))) {
    return false;
  }
  st->stream.reset(rawStream);
  if (FAILED(st->stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) {
    return false;
  }
  IWICBitmapEncoder* rawEncoder = nullptr;
  if (FAILED(st->wic.factory->CreateEncoder(containerFormat, nullptr, &rawEncoder))) {
    return false;
  }
  st->encoder.reset(rawEncoder);
  if (FAILED(st->encoder->Initialize(st->stream.get(), WICBitmapEncoderNoCache))) {
    return false;
  }
  IWICBitmapFrameEncode* rawFrame = nullptr;
  if (FAILED(st->encoder->CreateNewFrame(&rawFrame, nullptr))) {
    return false;
  }
  st->frame.reset(rawFrame);
  if (FAILED(st->frame->Initialize(nullptr))) {
    return false;
  }
  if (FAILED(st->frame->SetSize(width, height))) {
    return false;
  }
  WICPixelFormatGUID targetFmt = st->isBmp ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
  if (FAILED(st->frame->SetPixelFormat(&targetFmt))) {
    return false;
  }
  if ((st->isBmp && !IsEqualGUID(targetFmt, GUID_WICPixelFormat24bppBGR)) ||
      (!st->isBmp && !IsEqualGUID(targetFmt, GUID_WICPixelFormat32bppBGRA))) {
    return false;
  }
  st->width = width;
  st->height = height;
  st->rowsWritten = 0;
  st->open = true;
  impl_ = std::move(st);
  return true;
}

bool StreamingImageWriter::writeBandRgba(const uint8_t* rgba, uint32_t bandRows) {
  if (!impl_ || !impl_->open || !rgba || bandRows == 0 || impl_->rowsWritten + bandRows > impl_->height) {
    return false;
  }
  auto& st = *impl_;
  const size_t pixelCount = static_cast<size_t>(st.width) * static_cast<size_t>(bandRows);
  if (st.isBmp) {
    const uint32_t stride = (st.width * 3u + 3u) & ~3u;
    const size_t bufBytes = static_cast<size_t>(stride) * static_cast<size_t>(bandRows);
    st.scratch.resize(bufBytes);
    for (uint32_t y = 0; y < bandRows; ++y) {
      const uint8_t* srcRow = rgba + static_cast<size_t>(y) * st.width * 4u;
      uint8_t* dstRow = st.scratch.data() + static_cast<size_t>(y) * stride;
      for (uint32_t x = 0; x < st.width; ++x) {
        dstRow[x * 3u + 0u] = srcRow[x * 4u + 2u];
        dstRow[x * 3u + 1u] = srcRow[x * 4u + 1u];
        dstRow[x * 3u + 2u] = srcRow[x * 4u + 0u];
      }
    }
    if (FAILED(st.frame->WritePixels(bandRows, stride, static_cast<UINT>(bufBytes), st.scratch.data()))) {
      return false;
    }
  } else {
    const uint32_t stride = st.width * 4u;
    const size_t bufBytes = pixelCount * 4u;
    st.scratch.resize(bufBytes);
    uint8_t* dst = st.scratch.data();
    for (size_t i = 0; i < bufBytes; i += 4u) {
      dst[i + 0u] = rgba[i + 2u];
      dst[i + 1u] = rgba[i + 1u];
      dst[i + 2u] = rgba[i + 0u];
      dst[i + 3u] = rgba[i + 3u];
    }
    if (FAILED(st.frame->WritePixels(bandRows, stride, static_cast<UINT>(bufBytes), dst))) {
      return false;
    }
  }
  st.rowsWritten += bandRows;
  return true;
}

bool StreamingImageWriter::finish() {
  if (!impl_ || !impl_->open) {
    return false;
  }
  auto& st = *impl_;
  st.open = false;
  if (st.rowsWritten != st.height) {
    impl_.reset();
    return false;
  }
  const bool ok = SUCCEEDED(st.frame->Commit()) && SUCCEEDED(st.encoder->Commit());
  impl_.reset();
  return ok;
}

void loadZhCnBlockNames(const JarArchive& jar,
                        std::unordered_map<std::string, std::string>& outNames) {
  outNames.clear();

  auto parseLangJson = [&](std::string_view text) {
    json::Value root;
    if (!json::parse(text, root) || !root.isObject()) {
      return;
    }
    constexpr std::string_view kPrefix = "block.minecraft.";
    for (const auto& kv : root.asObject()) {
      if (!kv.second.isString()) {
        continue;
      }
      const std::string_view key = kv.first;
      if (!key.starts_with(kPrefix)) {
        continue;
      }
      const std::string_view shortName = key.substr(kPrefix.size());
      if (shortName.find('.') != std::string_view::npos || shortName.empty()) {
        continue;
      }
      outNames["minecraft:" + std::string(shortName)] = kv.second.asString();
    }
  };

  auto readTextFile = [](const std::filesystem::path& p, std::string& out) -> bool {
    std::vector<uint8_t> bytes;
    if (!readFileBytes(p, bytes)) {
      return false;
    }
    out.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
  };

  std::string langText;
  if (jar.isOpen() && jar.readEntryText("assets/minecraft/lang/en_us.json", langText)) {
    parseLangJson(langText);
  }
  if (jar.isOpen() && jar.readEntryText("assets/minecraft/lang/zh_cn.json", langText)) {
    parseLangJson(langText);
    return;
  }

  // Standard Minecraft launcher stores zh_cn.json in .minecraft/assets/objects via indexes/<id>.json
  const std::filesystem::path& jarPath = jar.jarPath();
  if (jarPath.empty()) {
    return;
  }

  std::error_code ec;
  const std::filesystem::path verDir = jarPath.parent_path();
  const std::filesystem::path versionsDir = verDir.parent_path();
  const std::filesystem::path dotMc = versionsDir.parent_path();
  const std::filesystem::path indexesDir = dotMc / L"assets" / L"indexes";
  const std::filesystem::path objectsDir = dotMc / L"assets" / L"objects";
  if (!std::filesystem::is_directory(indexesDir, ec) ||
      !std::filesystem::is_directory(objectsDir, ec)) {
    return;
  }

  std::string indexId;
  const std::filesystem::path verJsonPath = verDir / (jarPath.stem().wstring() + L".json");
  std::string verJsonText;
  if (readTextFile(verJsonPath, verJsonText)) {
    json::Value verRoot;
    if (json::parse(verJsonText, verRoot) && verRoot.isObject()) {
      if (const auto* ai = verRoot.find("assetIndex"); ai && ai->isObject()) {
        indexId = std::string(ai->getString("id"));
      }
      if (indexId.empty()) {
        indexId = std::string(verRoot.getString("assets"));
      }
    }
  }

  std::vector<std::filesystem::path> candidateIndexes;
  if (!indexId.empty()) {
    candidateIndexes.push_back(indexesDir / pathFromUtf8(indexId + ".json"));
  }
  for (const auto& entry : std::filesystem::directory_iterator(indexesDir, ec)) {
    if (entry.is_regular_file(ec) && entry.path().extension() == L".json") {
      candidateIndexes.push_back(entry.path());
    }
  }

  for (const auto& idxPath : candidateIndexes) {
    std::string idxText;
    if (!readTextFile(idxPath, idxText)) {
      continue;
    }
    json::Value idxRoot;
    if (!json::parse(idxText, idxRoot) || !idxRoot.isObject()) {
      continue;
    }
    const json::Value* objs = idxRoot.find("objects");
    if (!objs || !objs->isObject()) {
      continue;
    }
    const json::Value* zhEntry = objs->find("minecraft/lang/zh_cn.json");
    if (!zhEntry || !zhEntry->isObject()) {
      continue;
    }
    const std::string_view hash = zhEntry->getString("hash");
    if (hash.size() < 2) {
      continue;
    }
    const std::filesystem::path objPath =
        objectsDir / pathFromUtf8(std::string(hash.substr(0, 2))) / pathFromUtf8(std::string(hash));
    if (readTextFile(objPath, langText)) {
      parseLangJson(langText);
      return;
    }
  }
}

bool exportMaterialListCsv(const std::filesystem::path& path,
                           const std::vector<MaterialEntry>& materials) {
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
  }
  std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
  if (!ofs.is_open()) {
    return false;
  }

  auto csvEscape = [](std::string_view s) -> std::string {
    bool needsQuote = false;
    for (char ch : s) {
      if (ch == ',' || ch == '"' || ch == '\n' || ch == '\r') {
        needsQuote = true;
        break;
      }
    }
    if (!needsQuote) {
      return std::string(s);
    }
    std::string out = "\"";
    for (char ch : s) {
      if (ch == '"') {
        out.push_back('"');
      }
      out.push_back(ch);
    }
    out.push_back('"');
    return out;
  };

  // UTF-8 BOM + header row
  ofs << "\xEF\xBB\xBF";
  ofs << "\xE4\xB8\xAD\xE6\x96\x87\xE5\x90\x8D\xE7\xA7\xB0,"
      << "\xE6\x96\xB9\xE5\x9D\x97" "ID,"
      << "\xE6\x95\xB0\xE9\x87\x8F,"
      << "\xE7\x9B\x92(27\xE7\xBB\x84),"
      << "\xE7\xBB\x84(64),"
      << "\xE4\xBD\x99\xE6\x95\xB0\r\n";

  for (const auto& m : materials) {
    const std::string_view displayZh = m.zhName.empty() ? std::string_view(m.blockName) : std::string_view(m.zhName);
    const uint64_t shulkers = m.count / 1728ULL;
    const uint64_t rem = m.count % 1728ULL;
    const uint64_t stacks = rem / 64ULL;
    const uint64_t items = rem % 64ULL;
    ofs << csvEscape(displayZh) << ","
        << csvEscape(m.blockName) << ","
        << m.count << ","
        << shulkers << ","
        << stacks << ","
        << items << "\r\n";
  }

  return static_cast<bool>(ofs);
}

} // namespace tuff::vkc
