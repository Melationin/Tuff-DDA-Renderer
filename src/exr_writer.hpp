#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "zlib_compat.hpp"

namespace tuff::vkc {

inline uint16_t floatToHalf(float f) {
  if (!std::isfinite(f)) return 0u;
  uint32_t bits = 0u;
  std::memcpy(&bits, &f, sizeof(bits));
  const uint32_t sign = (bits >> 16u) & 0x8000u;
  int32_t exp = static_cast<int32_t>((bits >> 23u) & 0xFFu) - 127 + 15;
  uint32_t mant = bits & 0x7FFFFFu;
  if (exp <= 0) {
    if (exp < -10) return static_cast<uint16_t>(sign);
    mant = (mant | 0x800000u) >> (1 - exp);
    return static_cast<uint16_t>(sign | ((mant + 0x1000u) >> 13u));
  }
  if (exp >= 31) {
    return static_cast<uint16_t>(sign | 0x7BFFu); // clamp to max finite FP16 (65504.0)
  }
  const uint32_t rounded = mant + 0x1000u;
  if (rounded & 0x800000u) {
    ++exp;
    if (exp >= 31) return static_cast<uint16_t>(sign | 0x7BFFu);
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10u));
  }
  return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10u) | (rounded >> 13u));
}

inline float halfToFloat(uint16_t h) {
  const uint32_t sign = (static_cast<uint32_t>(h) & 0x8000u) << 16u;
  const uint32_t exp = (static_cast<uint32_t>(h) >> 10u) & 0x1Fu;
  const uint32_t mant = static_cast<uint32_t>(h) & 0x3FFu;
  uint32_t bits = 0u;
  if (exp == 0u) {
    if (mant == 0u) {
      bits = sign;
    } else {
      float v = std::ldexp(static_cast<float>(mant), -24);
      return sign ? -v : v;
    }
  } else if (exp == 31u) {
    bits = sign | 0x7F800000u | (mant << 13u);
  } else {
    bits = sign | ((exp + 112u) << 23u) | (mant << 13u);
  }
  float out = 0.0f;
  std::memcpy(&out, &bits, sizeof(out));
  return out;
}

// Multi-threaded streaming scanline OpenEXR 2.0 writer with ZIPS compression (AVX2 zlib-ng).
// Supports 3-channel HALF (B, G, R) for HDR beauty and 1-channel FLOAT (Z) for exact linear depth.
class StreamingExrWriter {
public:
  enum class Mode : uint8_t {
    RgbHalf = 0,   // B, G, R in IEEE-754 HALF (16-bit float)
    DepthFloat = 1 // Z in IEEE-754 FLOAT (32-bit float)
  };

  bool begin(const std::filesystem::path& path, uint32_t width, uint32_t height, Mode mode) {
    close();
    if (width == 0u || height == 0u) return false;
    width_ = width;
    height_ = height;
    mode_ = mode;
    nextRow_ = 0u;
    offsets_.assign(height, 0ull);

    ofs_.open(path, std::ios::binary | std::ios::trunc);
    if (!ofs_) return false;

    auto writeU32 = [&](uint32_t v) { ofs_.write(reinterpret_cast<const char*>(&v), 4); };
    auto writeI32 = [&](int32_t v) { ofs_.write(reinterpret_cast<const char*>(&v), 4); };
    auto writeU8 = [&](uint8_t v) { ofs_.write(reinterpret_cast<const char*>(&v), 1); };
    auto writeF32 = [&](float v) { ofs_.write(reinterpret_cast<const char*>(&v), 4); };
    auto writeStr = [&](const char* s) { ofs_.write(s, static_cast<std::streamsize>(std::strlen(s) + 1)); };

    // Magic + single-part scanline version 2
    writeU32(20000630u);
    writeU32(2u);

    // channels attribute (alphabetical order required by OpenEXR spec!)
    writeStr("channels");
    writeStr("chlist");
    if (mode_ == Mode::RgbHalf) {
      writeI32(55);
      const char* names[3] = {"B", "G", "R"};
      for (int c = 0; c < 3; ++c) {
        writeStr(names[c]);
        writeI32(1); // HALF
        writeU8(0);
        writeU8(0); writeU8(0); writeU8(0);
        writeI32(1);
        writeI32(1);
      }
      writeU8(0);
    } else {
      writeI32(19);
      writeStr("Z");
      writeI32(2); // FLOAT
      writeU8(0);
      writeU8(0); writeU8(0); writeU8(0);
      writeI32(1);
      writeI32(1);
      writeU8(0);
    }

    writeStr("compression");
    writeStr("compression");
    writeI32(1);
    writeU8(2); // ZIPS

    auto writeBox2i = [&](const char* attr) {
      writeStr(attr);
      writeStr("box2i");
      writeI32(16);
      writeI32(0);
      writeI32(0);
      writeI32(static_cast<int32_t>(width_ - 1u));
      writeI32(static_cast<int32_t>(height_ - 1u));
    };
    writeBox2i("dataWindow");
    writeBox2i("displayWindow");

    writeStr("lineOrder");
    writeStr("lineOrder");
    writeI32(1);
    writeU8(0); // INCREASING_Y

    writeStr("pixelAspectRatio");
    writeStr("float");
    writeI32(4);
    writeF32(1.0f);

    writeStr("screenWindowCenter");
    writeStr("v2f");
    writeI32(8);
    writeF32(0.0f);
    writeF32(0.0f);

    writeStr("screenWindowWidth");
    writeStr("float");
    writeI32(4);
    writeF32(1.0f);

    writeU8(0); // end of header

    offsetTablePos_ = static_cast<uint64_t>(ofs_.tellp());
    ofs_.write(reinterpret_cast<const char*>(offsets_.data()),
               static_cast<std::streamsize>(offsets_.size() * sizeof(uint64_t)));

    rawLineBytes_ = (mode_ == Mode::RgbHalf) ? (size_t(width_) * 6u) : (size_t(width_) * 4u);
    return ofs_.good();
  }

  // Multi-threaded band writer from interleaved vec4 float (R, G, B, unused)
  bool writeBandRgbFloat4(const float* srcCol4, uint32_t rows) {
    if (mode_ != Mode::RgbHalf || nextRow_ + rows > height_ || !ofs_) return false;
    return writeBandParallel(rows, [&](uint32_t r, uint8_t* rawDst) {
      uint16_t* bDst = reinterpret_cast<uint16_t*>(rawDst);
      uint16_t* gDst = bDst + width_;
      uint16_t* rDst = gDst + width_;
      const float* rowSrc = srcCol4 + (size_t(r) * size_t(width_)) * 4u;
      for (uint32_t x = 0u; x < width_; ++x) {
        rDst[x] = floatToHalf(rowSrc[x * 4u + 0u]);
        gDst[x] = floatToHalf(rowSrc[x * 4u + 1u]);
        bDst[x] = floatToHalf(rowSrc[x * 4u + 2u]);
      }
    });
  }

  // Multi-threaded band writer from interleaved half3 (R, G, B)
  bool writeBandRgbHalf3(const uint16_t* srcHalf3, uint32_t rows) {
    if (mode_ != Mode::RgbHalf || nextRow_ + rows > height_ || !ofs_) return false;
    return writeBandParallel(rows, [&](uint32_t r, uint8_t* rawDst) {
      uint16_t* bDst = reinterpret_cast<uint16_t*>(rawDst);
      uint16_t* gDst = bDst + width_;
      uint16_t* rDst = gDst + width_;
      const uint16_t* rowSrc = srcHalf3 + (size_t(r) * size_t(width_)) * 3u;
      for (uint32_t x = 0u; x < width_; ++x) {
        rDst[x] = rowSrc[x * 3u + 0u];
        gDst[x] = rowSrc[x * 3u + 1u];
        bDst[x] = rowSrc[x * 3u + 2u];
      }
    });
  }

  // Multi-threaded band writer for exact positive linear depth from gbufNormDepth vec4 (.w)
  bool writeBandDepthFromNormDepth4(const float* srcNrm4, uint32_t rows) {
    if (mode_ != Mode::DepthFloat || nextRow_ + rows > height_ || !ofs_) return false;
    return writeBandParallel(rows, [&](uint32_t r, uint8_t* rawDst) {
      float* zDst = reinterpret_cast<float*>(rawDst);
      const float* rowSrc = srcNrm4 + (size_t(r) * size_t(width_)) * 4u;
      for (uint32_t x = 0u; x < width_; ++x) {
        zDst[x] = std::abs(rowSrc[x * 4u + 3u]);
      }
    });
  }

  bool finish() {
    if (!ofs_) return false;
    ofs_.seekp(static_cast<std::streamoff>(offsetTablePos_), std::ios::beg);
    ofs_.write(reinterpret_cast<const char*>(offsets_.data()),
               static_cast<std::streamsize>(offsets_.size() * sizeof(uint64_t)));
    ofs_.flush();
    const bool ok = ofs_.good();
    close();
    return ok;
  }

  void close() {
    if (ofs_.is_open()) ofs_.close();
    offsets_.clear();
    width_ = height_ = nextRow_ = 0u;
    rawLineBytes_ = 0u;
  }

  ~StreamingExrWriter() { close(); }

private:
  template <typename FillRowFn>
  bool writeBandParallel(uint32_t rows, FillRowFn&& fillRow) {
    if (rows == 0u) return true;
    const size_t n = rawLineBytes_;
    const size_t maxComp = zCompressBound(n) + 64u;
    std::vector<std::vector<uint8_t>> packedRows(rows);

    const unsigned int nThreads = std::max(1u, std::min(16u, std::thread::hardware_concurrency()));
    const uint32_t activeThreads = std::min<uint32_t>(nThreads, rows);
    std::vector<std::thread> workers;
    workers.reserve(activeThreads);

    for (uint32_t ti = 0u; ti < activeThreads; ++ti) {
      const uint32_t r0 = (rows * ti) / activeThreads;
      const uint32_t r1 = (rows * (ti + 1u)) / activeThreads;
      workers.emplace_back([&, r0, r1]() {
        std::vector<uint8_t> rawLine(n);
        std::vector<uint8_t> predLine(n);
        std::vector<uint8_t> compBuf(maxComp);
        const size_t half = (n + 1u) / 2u;

        for (uint32_t r = r0; r < r1; ++r) {
          fillRow(r, rawLine.data());

          uint8_t* t1 = predLine.data();
          uint8_t* t2 = predLine.data() + half;
          const uint8_t* src = rawLine.data();
          size_t i = 0u;
          for (; i + 1u < n; i += 2u) {
            *t1++ = src[i];
            *t2++ = src[i + 1u];
          }
          if (i < n) *t1 = src[i];

          for (size_t k = n - 1u; k > 0u; --k) {
            const int d = static_cast<int>(predLine[k]) - static_cast<int>(predLine[k - 1u]) + (128 + 256);
            predLine[k] = static_cast<uint8_t>(d & 0xFF);
          }

          size_t compLen = compBuf.size();
          const int zrc = zCompress2(compBuf.data(), &compLen, predLine.data(), n, 1);
          if (zrc == Z_OK && compLen < n) {
            packedRows[r].assign(compBuf.data(), compBuf.data() + compLen);
          } else {
            packedRows[r].assign(rawLine.data(), rawLine.data() + n);
          }
        }
      });
    }
    for (auto& w : workers) w.join();

    for (uint32_t r = 0u; r < rows; ++r) {
      offsets_[nextRow_] = static_cast<uint64_t>(ofs_.tellp());
      const int32_t y = static_cast<int32_t>(nextRow_);
      const int32_t payloadBytes = static_cast<int32_t>(packedRows[r].size());
      ofs_.write(reinterpret_cast<const char*>(&y), 4);
      ofs_.write(reinterpret_cast<const char*>(&payloadBytes), 4);
      ofs_.write(reinterpret_cast<const char*>(packedRows[r].data()), payloadBytes);
      ++nextRow_;
    }
    return ofs_.good();
  }

  std::ofstream ofs_;
  uint32_t width_ = 0u;
  uint32_t height_ = 0u;
  uint32_t nextRow_ = 0u;
  size_t rawLineBytes_ = 0u;
  Mode mode_ = Mode::RgbHalf;
  uint64_t offsetTablePos_ = 0ull;
  std::vector<uint64_t> offsets_;
};

} // namespace tuff::vkc
