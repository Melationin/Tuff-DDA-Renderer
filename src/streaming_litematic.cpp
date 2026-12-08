#include "streaming_litematic.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <psapi.h>

#include "zlib_compat.hpp"
#include "json_lite.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <climits>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <fstream>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace tuff::vkc {
namespace {

constexpr size_t kMb = 1024ull * 1024ull;

struct StreamError : std::runtime_error {
  using std::runtime_error::runtime_error;
};

double queryPeakRamMB() {
  PROCESS_MEMORY_COUNTERS_EX pmc{};
  if (GetProcessMemoryInfo(GetCurrentProcess(),
                           reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc),
                           sizeof(pmc))) {
    return static_cast<double>(pmc.PeakWorkingSetSize) / static_cast<double>(kMb);
  }
  return 0.0;
}

inline int32_t floorDiv16(int32_t v) noexcept {
  return (v >= 0) ? (v >> 4) : ((v - 15) / 16);
}

inline uint64_t packSectionKey64(int32_t sx, int32_t sy, int32_t sz) noexcept {
  const uint64_t ux = static_cast<uint64_t>(sx) & 0x1FFFFFULL;
  const uint64_t uy = static_cast<uint64_t>(sy) & 0x1FFFFFULL;
  const uint64_t uz = static_cast<uint64_t>(sz) & 0x1FFFFFULL;
  return (ux << 42) | (uy << 21) | uz;
}

inline int32_t signExtend21(uint64_t v) noexcept {
  v &= 0x1FFFFFULL;
  if (v & 0x100000ULL) v |= ~0x1FFFFFULL;
  return static_cast<int32_t>(v);
}

inline uint64_t loadBe64(const uint8_t* p) noexcept {
  return (static_cast<uint64_t>(p[0]) << 56) | (static_cast<uint64_t>(p[1]) << 48) |
         (static_cast<uint64_t>(p[2]) << 40) | (static_cast<uint64_t>(p[3]) << 32) |
         (static_cast<uint64_t>(p[4]) << 24) | (static_cast<uint64_t>(p[5]) << 16) |
         (static_cast<uint64_t>(p[6]) << 8)  | static_cast<uint64_t>(p[7]);
}

// Streaming file + gzip/zlib byte reader (~5 MB constant RAM regardless of uncompressed size).
class ZlibFileStream {
public:
  static constexpr size_t kInChunk = 1u * 1024u * 1024u;
  static constexpr size_t kOutChunk = 4u * 1024u * 1024u;

  bool open(const std::filesystem::path& path, std::string& outErr) {
    ifs_.open(path, std::ios::binary);
    if (!ifs_) {
      outErr = "Failed to open schematic file: " + path.string();
      return false;
    }
    inBuf_.resize(kInChunk);
    outBuf_.resize(kOutChunk);
    if (!refillInput()) {
      outErr = "Empty schematic file.";
      return false;
    }
    isCompressed_ = (inAvail_ >= 2 && ((inBuf_[0] == 0x1Fu && inBuf_[1] == 0x8Bu) || inBuf_[0] == 0x78u));
    if (isCompressed_) {
      std::memset(&zs_, 0, sizeof(zs_));
      if (zInflateInit2(&zs_, 47) != Z_OK) {
        outErr = "zlib inflateInit2 failed.";
        return false;
      }
      zsInit_ = true;
      zs_.next_in = zInPtr(inBuf_.data());
      zs_.avail_in = static_cast<ZAvail>(inAvail_);
    } else {
      std::memcpy(outBuf_.data(), inBuf_.data(), inAvail_);
      outPos_ = 0;
      outEnd_ = inAvail_;
      inAvail_ = 0;
    }
    return true;
  }

  ~ZlibFileStream() {
    if (zsInit_) {
      zInflateEnd(&zs_);
    }
  }

  uint8_t readU8() {
    if (outPos_ >= outEnd_) {
      fillOutBuf();
      if (outPos_ >= outEnd_) throw StreamError("Unexpected EOF in NBT stream");
    }
    return outBuf_[outPos_++];
  }

  uint16_t readU16() {
    uint8_t b[2];
    readBytes(b, 2);
    return static_cast<uint16_t>((static_cast<uint16_t>(b[0]) << 8) | b[1]);
  }

  int32_t readI32() {
    uint8_t b[4];
    readBytes(b, 4);
    const uint32_t v = (static_cast<uint32_t>(b[0]) << 24) |
                       (static_cast<uint32_t>(b[1]) << 16) |
                       (static_cast<uint32_t>(b[2]) << 8)  |
                       static_cast<uint32_t>(b[3]);
    return static_cast<int32_t>(v);
  }

  int64_t readI64() {
    uint8_t b[8];
    readBytes(b, 8);
    return static_cast<int64_t>(loadBe64(b));
  }

  float readF32() {
    const uint32_t u = static_cast<uint32_t>(readI32());
    float f = 0.0f;
    std::memcpy(&f, &u, sizeof(f));
    return f;
  }

  double readF64() {
    const uint64_t u = static_cast<uint64_t>(readI64());
    double d = 0.0;
    std::memcpy(&d, &u, sizeof(d));
    return d;
  }

  double readNumberByType(uint8_t t) {
    switch (t) {
    case 1u: return static_cast<double>(static_cast<int8_t>(readU8()));
    case 2u: return static_cast<double>(static_cast<int16_t>(readU16()));
    case 3u: return static_cast<double>(readI32());
    case 4u: return static_cast<double>(readI64());
    case 5u: return static_cast<double>(readF32());
    case 6u: return readF64();
    default: throw StreamError("Expected NBT numeric tag");
    }
  }

  void readString(std::string& out) {
    const uint16_t len = readU16();
    out.resize(len);
    if (len > 0) {
      readBytes(reinterpret_cast<uint8_t*>(out.data()), len);
    }
  }

  void skipString() {
    const uint16_t len = readU16();
    if (len > 0) {
      skipBytes(len);
    }
  }

  void readBytes(uint8_t* dst, size_t n) {
    while (n > 0) {
      const size_t avail = outEnd_ - outPos_;
      if (avail > 0) {
        const size_t take = std::min(avail, n);
        std::memcpy(dst, outBuf_.data() + outPos_, take);
        outPos_ += take;
        dst += take;
        n -= take;
        continue;
      }
      // Large direct read: inflate straight into caller's destination buffer (zero intermediate copy)
      if (n >= 256u * 1024u) {
        const size_t got = readDirect(dst, n);
        if (got == 0) throw StreamError("Unexpected EOF during bulk NBT read");
        dst += got;
        n -= got;
      } else {
        fillOutBuf();
        if (outPos_ >= outEnd_) throw StreamError("Unexpected EOF in NBT stream");
      }
    }
  }

  void skipBytes(size_t n) {
    while (n > 0) {
      const size_t avail = outEnd_ - outPos_;
      if (avail > 0) {
        const size_t take = std::min(avail, n);
        outPos_ += take;
        n -= take;
        continue;
      }
      fillOutBuf();
      if (outPos_ >= outEnd_) throw StreamError("Unexpected EOF while skipping NBT payload");
    }
  }

  static bool isIntType(uint8_t t) noexcept {
    return t == 1u || t == 2u || t == 3u || t == 4u;
  }

  int64_t readIntByType(uint8_t t) {
    switch (t) {
    case 1u: return static_cast<int8_t>(readU8());
    case 2u: return static_cast<int16_t>(readU16());
    case 3u: return readI32();
    case 4u: return readI64();
    default: throw StreamError("Expected NBT integer tag");
    }
  }

  void skipPayload(uint8_t tagType, int depth = 0) {
    if (depth > 512) throw StreamError("NBT nesting depth exceeded");
    switch (tagType) {
    case 0u: return;
    case 1u: skipBytes(1); return;
    case 2u: skipBytes(2); return;
    case 3u:
    case 5u: skipBytes(4); return;
    case 4u:
    case 6u: skipBytes(8); return;
    case 7u: {
      const int32_t n = readI32();
      if (n < 0) throw StreamError("Negative byte array length");
      skipBytes(static_cast<size_t>(n));
      return;
    }
    case 8u:
      skipString();
      return;
    case 9u: {
      const uint8_t et = readU8();
      const int32_t count = readI32();
      if (count < 0) throw StreamError("Negative list length");
      if (et == 1u) { skipBytes(static_cast<size_t>(count)); return; }
      if (et == 2u) { skipBytes(static_cast<size_t>(count) * 2u); return; }
      if (et == 3u || et == 5u) { skipBytes(static_cast<size_t>(count) * 4u); return; }
      if (et == 4u || et == 6u) { skipBytes(static_cast<size_t>(count) * 8u); return; }
      for (int32_t i = 0; i < count; ++i) {
        skipPayload(et, depth + 1);
      }
      return;
    }
    case 10u: {
      while (true) {
        const uint8_t ct = readU8();
        if (ct == 0u) return;
        skipString();
        skipPayload(ct, depth + 1);
      }
    }
    case 11u: {
      const int32_t n = readI32();
      if (n < 0) throw StreamError("Negative int array length");
      skipBytes(static_cast<size_t>(n) * 4u);
      return;
    }
    case 12u: {
      const int32_t n = readI32();
      if (n < 0) throw StreamError("Negative long array length");
      skipBytes(static_cast<size_t>(n) * 8u);
      return;
    }
    default:
      throw StreamError("Unknown NBT tag type");
    }
  }

private:
  bool refillInput() {
    if (fileEof_) return false;
    ifs_.read(reinterpret_cast<char*>(inBuf_.data()), static_cast<std::streamsize>(inBuf_.size()));
    inAvail_ = static_cast<size_t>(ifs_.gcount());
    if (inAvail_ == 0) {
      fileEof_ = true;
      return false;
    }
    return true;
  }

  size_t readDirect(uint8_t* dst, size_t maxBytes) {
    if (!isCompressed_) {
      if (fileEof_) return 0;
      const size_t want = std::min(maxBytes, size_t{64u * 1024u * 1024u});
      ifs_.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(want));
      const size_t got = static_cast<size_t>(ifs_.gcount());
      if (got == 0) fileEof_ = true;
      return got;
    }
    if (zEof_) return 0;
    const ZAvail cap = static_cast<ZAvail>(std::min<size_t>(maxBytes, size_t{0x40000000u}));
    zs_.next_out = zOutPtr(dst);
    zs_.avail_out = cap;
    while (zs_.avail_out == cap) {
      if (zs_.avail_in == 0) {
        if (refillInput()) {
          zs_.next_in = zInPtr(inBuf_.data());
          zs_.avail_in = static_cast<ZAvail>(inAvail_);
        }
      }
      const int flush = (zs_.avail_in == 0 && fileEof_) ? Z_FINISH : Z_NO_FLUSH;
      const int ret = zInflate(&zs_, flush);
      const size_t produced = static_cast<size_t>(cap - zs_.avail_out);
      if (ret == Z_STREAM_END) {
        zEof_ = true;
        return produced;
      }
      if (ret == Z_OK) {
        if (produced > 0) return produced;
        continue;
      }
      if (ret == Z_BUF_ERROR && produced > 0) {
        return produced;
      }
      if (ret == Z_BUF_ERROR && zs_.avail_in == 0 && !fileEof_) {
        continue;
      }
      throw StreamError(zs_.msg ? std::string("zlib inflate failed: ") + zs_.msg : "zlib inflate failed");
    }
    return static_cast<size_t>(cap - zs_.avail_out);
  }

  void fillOutBuf() {
    outPos_ = 0;
    outEnd_ = readDirect(outBuf_.data(), outBuf_.size());
  }

  std::ifstream ifs_;
  std::vector<uint8_t> inBuf_;
  std::vector<uint8_t> outBuf_;
  size_t inAvail_ = 0;
  size_t outPos_ = 0;
  size_t outEnd_ = 0;
  bool isCompressed_ = false;
  bool fileEof_ = false;
  bool zEof_ = false;
  bool zsInit_ = false;
  ZStream zs_{};
};

bool readVec3i(ZlibFileStream& s, uint8_t tagType, int32_t& x, int32_t& y, int32_t& z,
               std::string& keyBuf) {
  if (tagType == 10u) {
    bool hx = false, hy = false, hz = false;
    while (true) {
      const uint8_t t = s.readU8();
      if (t == 0u) break;
      s.readString(keyBuf);
      if (keyBuf == "x" && ZlibFileStream::isIntType(t)) { x = static_cast<int32_t>(s.readIntByType(t)); hx = true; }
      else if (keyBuf == "y" && ZlibFileStream::isIntType(t)) { y = static_cast<int32_t>(s.readIntByType(t)); hy = true; }
      else if (keyBuf == "z" && ZlibFileStream::isIntType(t)) { z = static_cast<int32_t>(s.readIntByType(t)); hz = true; }
      else s.skipPayload(t, 3);
    }
    return hx && hy && hz;
  }
  if (tagType == 11u) {
    const int32_t n = s.readI32();
    if (n < 0) throw StreamError("Negative int array");
    if (n >= 3) {
      x = s.readI32();
      y = s.readI32();
      z = s.readI32();
      if (n > 3) s.skipBytes(static_cast<size_t>(n - 3) * 4u);
      return true;
    }
    s.skipBytes(static_cast<size_t>(n) * 4u);
    return false;
  }
  s.skipPayload(tagType, 2);
  return false;
}

uint16_t internPaletteEntry(ZlibFileStream& s, ModelBaker& baker,
                            std::string& keyBuf, std::string& valBuf,
                            std::vector<std::pair<std::string, std::string>>& propsScratch) {
  std::string blockName;
  propsScratch.clear();
  while (true) {
    const uint8_t t = s.readU8();
    if (t == 0u) break;
    s.readString(keyBuf);
    if (keyBuf == "Name" && t == 8u) {
      s.readString(blockName);
    } else if (keyBuf == "Properties" && t == 10u) {
      while (true) {
        const uint8_t pt = s.readU8();
        if (pt == 0u) break;
        s.readString(keyBuf);
        if (pt == 8u) {
          s.readString(valBuf);
          propsScratch.emplace_back(keyBuf, valBuf);
        } else if (ZlibFileStream::isIntType(pt)) {
          propsScratch.emplace_back(keyBuf, std::to_string(s.readIntByType(pt)));
        } else {
          s.skipPayload(pt, 3);
        }
      }
    } else {
      s.skipPayload(t, 2);
    }
  }
  if (blockName.empty()) return 0u;
  return baker.internBlockState(blockName, propsScratch);
}

std::string readItemCompoundId(ZlibFileStream& s, std::string& keyBuf, std::string& valBuf) {
  std::string itemId;
  while (true) {
    const uint8_t t = s.readU8();
    if (t == 0u) break;
    s.readString(keyBuf);
    if (keyBuf == "id" && t == 8u) {
      s.readString(valBuf);
      itemId = valBuf;
    } else {
      s.skipPayload(t, 4);
    }
  }
  return itemId;
}

void readFloat3List(ZlibFileStream& s, uint8_t tagType, std::array<float, 3>& out) {
  if (tagType != 9u) {
    s.skipPayload(tagType, 4);
    return;
  }
  const uint8_t et = s.readU8();
  const int32_t count = s.readI32();
  if (count < 0) throw StreamError("Negative float list length");
  for (int32_t i = 0; i < count; ++i) {
    if (et >= 1u && et <= 6u) {
      const double v = s.readNumberByType(et);
      if (i < 3) out[static_cast<size_t>(i)] = static_cast<float>(v);
    } else {
      s.skipPayload(et, 5);
    }
  }
}

bool parseEntityCompound(ZlibFileStream& s,
                         SchematicEntity& out,
                         std::string& keyBuf,
                         std::string& valBuf) {
  out = SchematicEntity{};
  bool hasPos = false;
  while (true) {
    const uint8_t t = s.readU8();
    if (t == 0u) break;
    s.readString(keyBuf);
    if (keyBuf == "id" && t == 8u) {
      s.readString(out.id);
    } else if (keyBuf == "Pos" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw StreamError("Negative Pos list length");
      double xyz[3]{0.0, 0.0, 0.0};
      for (int32_t i = 0; i < cnt; ++i) {
        if (et >= 1u && et <= 6u) {
          const double v = s.readNumberByType(et);
          if (i < 3) xyz[i] = v;
        } else {
          s.skipPayload(et, 4);
        }
      }
      if (cnt >= 3) {
        out.x = xyz[0];
        out.y = xyz[1];
        out.z = xyz[2];
        hasPos = true;
      }
    } else if (keyBuf == "Rotation" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw StreamError("Negative Rotation list length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et >= 1u && et <= 6u) {
          const double v = s.readNumberByType(et);
          if (i == 0) out.yaw = static_cast<float>(v);
          else if (i == 1) out.pitch = static_cast<float>(v);
        } else {
          s.skipPayload(et, 4);
        }
      }
    } else if ((keyBuf == "Facing" || keyBuf == "facing") && ZlibFileStream::isIntType(t)) {
      out.facing = static_cast<int32_t>(s.readIntByType(t));
    } else if (keyBuf == "TileX" && ZlibFileStream::isIntType(t)) {
      out.tileX = static_cast<int32_t>(s.readIntByType(t));
      out.hasTilePos = true;
    } else if (keyBuf == "TileY" && ZlibFileStream::isIntType(t)) {
      out.tileY = static_cast<int32_t>(s.readIntByType(t));
      out.hasTilePos = true;
    } else if (keyBuf == "TileZ" && ZlibFileStream::isIntType(t)) {
      out.tileZ = static_cast<int32_t>(s.readIntByType(t));
      out.hasTilePos = true;
    } else if (keyBuf == "Invisible" && ZlibFileStream::isIntType(t)) {
      out.invisible = (s.readIntByType(t) != 0);
    } else if (keyBuf == "IsBaby" && ZlibFileStream::isIntType(t)) {
      if (s.readIntByType(t) != 0) out.isBaby = true;
    } else if (keyBuf == "Age" && ZlibFileStream::isIntType(t)) {
      if (s.readIntByType(t) < 0) out.isBaby = true;
    } else if (keyBuf == "Sitting" && ZlibFileStream::isIntType(t)) {
      out.sitting = (s.readIntByType(t) != 0);
    } else if (keyBuf == "Sleeping" && ZlibFileStream::isIntType(t)) {
      out.sleeping = (s.readIntByType(t) != 0);
    } else if (keyBuf == "NoBasePlate" && ZlibFileStream::isIntType(t)) {
      out.noBasePlate = (s.readIntByType(t) != 0);
    } else if (keyBuf == "ShowArms" && ZlibFileStream::isIntType(t)) {
      out.showArms = (s.readIntByType(t) != 0);
    } else if (keyBuf == "Small" && ZlibFileStream::isIntType(t)) {
      out.smallArmorStand = (s.readIntByType(t) != 0);
    } else if (keyBuf == "Sheared" && ZlibFileStream::isIntType(t)) {
      out.sheared = (s.readIntByType(t) != 0);
    } else if (keyBuf == "Size" && ZlibFileStream::isIntType(t)) {
      out.size = static_cast<int32_t>(s.readIntByType(t));
    } else if (keyBuf == "Variant" && ZlibFileStream::isIntType(t)) {
      out.variantInt = static_cast<int32_t>(s.readIntByType(t));
    } else if ((keyBuf == "CollarColor" || keyBuf == "Color") && ZlibFileStream::isIntType(t)) {
      out.collarColor = static_cast<int32_t>(s.readIntByType(t));
    } else if ((keyBuf == "Type" || keyBuf == "MainGene" || keyBuf == "variant") && t == 8u) {
      s.readString(out.variantStr);
    } else if (keyBuf == "ItemRotation" && ZlibFileStream::isIntType(t)) {
      out.itemRotation = static_cast<int32_t>(s.readIntByType(t));
    } else if ((keyBuf == "Item" || keyBuf == "item") && t == 10u) {
      out.itemId = readItemCompoundId(s, keyBuf, valBuf);
    } else if (keyBuf == "ArmorItems" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw StreamError("Negative ArmorItems list length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et == 10u) {
          std::string id = readItemCompoundId(s, keyBuf, valBuf);
          if (i < 4) out.armorItems[static_cast<size_t>(i)] = std::move(id);
        } else {
          s.skipPayload(et, 4);
        }
      }
    } else if (keyBuf == "HandItems" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw StreamError("Negative HandItems list length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et == 10u) {
          std::string id = readItemCompoundId(s, keyBuf, valBuf);
          if (i < 2) out.handItems[static_cast<size_t>(i)] = std::move(id);
        } else {
          s.skipPayload(et, 4);
        }
      }
    } else if (keyBuf == "equipment" && t == 10u) {
      // MC 1.21.5+ / 26.x unified equipment compound: {feet, legs, chest, head, mainhand, offhand}
      while (true) {
        const uint8_t eqT = s.readU8();
        if (eqT == 0u) break;
        s.readString(keyBuf);
        if (eqT == 10u) {
          const std::string slot = keyBuf;
          std::string id = readItemCompoundId(s, keyBuf, valBuf);
          if (slot == "feet") out.armorItems[0] = std::move(id);
          else if (slot == "legs") out.armorItems[1] = std::move(id);
          else if (slot == "chest") out.armorItems[2] = std::move(id);
          else if (slot == "head") out.armorItems[3] = std::move(id);
          else if (slot == "mainhand") out.handItems[0] = std::move(id);
          else if (slot == "offhand") out.handItems[1] = std::move(id);
        } else {
          s.skipPayload(eqT, 4);
        }
      }
    } else if (keyBuf == "VillagerData" && t == 10u) {
      while (true) {
        const uint8_t vt = s.readU8();
        if (vt == 0u) break;
        s.readString(keyBuf);
        if (keyBuf == "type" && vt == 8u) {
          s.readString(out.variantStr);
        } else if (keyBuf == "profession" && vt == 8u) {
          s.readString(out.professionStr);
        } else {
          s.skipPayload(vt, 4);
        }
      }
    } else if (keyBuf == "Pose" && t == 10u) {
      while (true) {
        const uint8_t pt = s.readU8();
        if (pt == 0u) break;
        s.readString(keyBuf);
        if (keyBuf == "Head") { readFloat3List(s, pt, out.poseHead); out.hasCustomPose = true; }
        else if (keyBuf == "Body") { readFloat3List(s, pt, out.poseBody); out.hasCustomPose = true; }
        else if (keyBuf == "LeftArm") { readFloat3List(s, pt, out.poseLeftArm); out.hasCustomPose = true; }
        else if (keyBuf == "RightArm") { readFloat3List(s, pt, out.poseRightArm); out.hasCustomPose = true; }
        else if (keyBuf == "LeftLeg") { readFloat3List(s, pt, out.poseLeftLeg); out.hasCustomPose = true; }
        else if (keyBuf == "RightLeg") { readFloat3List(s, pt, out.poseRightLeg); out.hasCustomPose = true; }
        else s.skipPayload(pt, 4);
      }
    } else if ((keyBuf == "block_state" || keyBuf == "BlockState") && t == 10u) {
      while (true) {
        const uint8_t bt = s.readU8();
        if (bt == 0u) break;
        s.readString(keyBuf);
        if (keyBuf == "Name" && bt == 8u) {
          s.readString(out.blockStateName);
        } else {
          s.skipPayload(bt, 4);
        }
      }
    } else if (keyBuf == "transformation" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw StreamError("Negative transformation length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et >= 1u && et <= 6u) {
          const double v = s.readNumberByType(et);
          if (i < 16) out.displayTransform[static_cast<size_t>(i)] = static_cast<float>(v);
        } else {
          s.skipPayload(et, 4);
        }
      }
      if (cnt == 16) out.hasDisplayTransform = true;
    } else {
      s.skipPayload(t, 3);
    }
  }
  return !out.id.empty() && hasPos;
}

void collectPlainTextFromJson(const json::Value& v, std::string& out) {
  if (v.isString()) {
    out += v.asString();
    return;
  }
  if (v.isArray()) {
    for (const auto& elem : v.asArray()) {
      collectPlainTextFromJson(elem, out);
    }
    return;
  }
  if (v.isObject()) {
    if (const json::Value* txt = v.find("text"); txt && txt->isString()) {
      out += txt->asString();
    }
    if (const json::Value* extra = v.find("extra"); extra) {
      collectPlainTextFromJson(*extra, out);
    }
  }
}

std::string extractSignLinePlainText(const std::string& raw) {
  if (raw.empty()) return {};
  // Fast check: plain non-JSON string (MC 1.21.5+ SNBT/plain text lines)
  size_t first = 0;
  while (first < raw.size() && (raw[first] == ' ' || raw[first] == '\t' || raw[first] == '\r' || raw[first] == '\n')) {
    ++first;
  }
  if (first >= raw.size()) return {};
  const char c0 = raw[first];
  if (c0 != '{' && c0 != '[' && c0 != '"') {
    return raw;
  }
  json::Value parsed;
  if (!json::parse(raw, parsed)) {
    return raw;
  }
  std::string out;
  collectPlainTextFromJson(parsed, out);
  return out;
}

void parseSignTextCompound(ZlibFileStream& s, SignFaceText& out, std::string& keyBuf, std::string& valBuf) {
  while (true) {
    const uint8_t t = s.readU8();
    if (t == 0u) break;
    s.readString(keyBuf);
    if (keyBuf == "color" && t == 8u) {
      s.readString(out.color);
    } else if (keyBuf == "has_glowing_text" && ZlibFileStream::isIntType(t)) {
      out.glowing = (s.readIntByType(t) != 0);
    } else if (keyBuf == "messages" && t == 9u) {
      const uint8_t et = s.readU8();
      const int32_t cnt = s.readI32();
      if (cnt < 0) throw StreamError("Negative sign messages list length");
      for (int32_t i = 0; i < cnt; ++i) {
        if (et == 8u) {
          s.readString(valBuf);
          if (i < 4) out.lines[static_cast<size_t>(i)] = extractSignLinePlainText(valBuf);
        } else if (et == 10u) {
          // MC 1.21.5+ structured NBT text component compound {text:"..."}
          std::string lineTxt;
          while (true) {
            const uint8_t ct = s.readU8();
            if (ct == 0u) break;
            s.readString(keyBuf);
            if (keyBuf == "text" && ct == 8u) {
              s.readString(valBuf);
              lineTxt += valBuf;
            } else {
              s.skipPayload(ct, 5);
            }
          }
          if (i < 4) out.lines[static_cast<size_t>(i)] = std::move(lineTxt);
        } else {
          s.skipPayload(et, 4);
        }
      }
    } else {
      s.skipPayload(t, 4);
    }
  }
}

bool parseTileEntitySignCompound(ZlibFileStream& s,
                                 SchematicSign& out,
                                 std::string& keyBuf,
                                 std::string& valBuf) {
  out = SchematicSign{};
  std::string teId;
  bool hx = false, hy = false, hz = false;
  while (true) {
    const uint8_t t = s.readU8();
    if (t == 0u) break;
    s.readString(keyBuf);
    if (keyBuf == "id" && t == 8u) {
      s.readString(teId);
    } else if (keyBuf == "x" && ZlibFileStream::isIntType(t)) {
      out.x = static_cast<int32_t>(s.readIntByType(t));
      hx = true;
    } else if (keyBuf == "y" && ZlibFileStream::isIntType(t)) {
      out.y = static_cast<int32_t>(s.readIntByType(t));
      hy = true;
    } else if (keyBuf == "z" && ZlibFileStream::isIntType(t)) {
      out.z = static_cast<int32_t>(s.readIntByType(t));
      hz = true;
    } else if (keyBuf == "front_text" && t == 10u) {
      parseSignTextCompound(s, out.front, keyBuf, valBuf);
    } else if (keyBuf == "back_text" && t == 10u) {
      parseSignTextCompound(s, out.back, keyBuf, valBuf);
    } else if (keyBuf == "Color" && t == 8u) {
      s.readString(out.front.color);
    } else if (keyBuf == "GlowingText" && ZlibFileStream::isIntType(t)) {
      out.front.glowing = (s.readIntByType(t) != 0);
    } else if ((keyBuf == "Text1" || keyBuf == "Text2" || keyBuf == "Text3" || keyBuf == "Text4") && t == 8u) {
      const size_t idx = static_cast<size_t>(keyBuf[4] - '1');
      s.readString(valBuf);
      out.front.lines[idx] = extractSignLinePlainText(valBuf);
    } else {
      s.skipPayload(t, 3);
    }
  }
  if (!hx || !hy || !hz) return false;
  if (teId.find("sign") == std::string::npos) return false;
  return out.front.hasAnyText() || out.back.hasAnyText();
}

// Compact pre-packed DDA brick produced directly by region worker threads (no PackedSection copy).
struct DirectBrick {
  uint64_t secKey = 0;
  uint64_t mask = 0;
  uint32_t packInfo = 0;
  uint32_t wordOffset = 0; // offset into RegionBrickResult::words
  uint16_t wordCount = 0;
  uint16_t uniformSid = 0; // nonzero & wordCount==0 => uniform section
};

struct RegionBrickResult {
  int32_t minX = 0, minY = 0, minZ = 0;
  int32_t maxX = 0, maxY = 0, maxZ = 0;
  uint64_t nonAirBlocks = 0;
  bool valid = false;
  std::vector<DirectBrick> bricks;
  std::vector<uint32_t> words;

  size_t memoryBytes() const noexcept {
    return bricks.capacity() * sizeof(DirectBrick) + words.capacity() * sizeof(uint32_t);
  }
};

struct RawBuffer {
  std::unique_ptr<uint8_t[]> data;
  size_t capacity = 0;
  size_t size = 0;
};

struct RegionJob {
  size_t regionIdx = 0;
  int32_t ox = 0, oy = 0, oz = 0;
  int32_t sx = 0, sy = 0, sz = 0;
  std::vector<uint16_t> palette;
  RawBuffer rawStates;
};

void packBrickIntoWords(const uint16_t voxels[4096],
                        uint64_t mask,
                        std::vector<int16_t>& stateToPal,
                        uint32_t& outPackInfo,
                        std::vector<uint32_t>& outWords,
                        uint32_t& outWordOffset,
                        uint16_t& outWordCount) {
  uint16_t localPalette[257];
  uint32_t uniqueCount = 0u;
  for (size_t i = 0; i < 4096u; ++i) {
    const uint16_t sid = voxels[i];
    if (sid >= stateToPal.size()) {
      stateToPal.resize(static_cast<size_t>(sid) + 1024u, -1);
    }
    if (stateToPal[sid] < 0) {
      if (uniqueCount <= 256u) {
        stateToPal[sid] = static_cast<int16_t>(uniqueCount);
        localPalette[uniqueCount] = sid;
      }
      ++uniqueCount;
    }
  }

  uint32_t bpeLog2 = 4u;
  uint32_t palWords = 0u;
  uint32_t idxWords = 2048u;
  if (uniqueCount <= 2u) {
    bpeLog2 = 0u;
    palWords = 1u;
    idxWords = 128u;
  } else if (uniqueCount <= 4u) {
    bpeLog2 = 1u;
    palWords = (uniqueCount + 1u) >> 1u;
    idxWords = 256u;
  } else if (uniqueCount <= 16u) {
    bpeLog2 = 2u;
    palWords = (uniqueCount + 1u) >> 1u;
    idxWords = 512u;
  } else if (uniqueCount <= 256u) {
    bpeLog2 = 3u;
    palWords = (uniqueCount + 1u) >> 1u;
    idxWords = 1024u;
  }

  (void)mask;
  outPackInfo = bpeLog2 | (palWords << 3u);
  const size_t baseOff = outWords.size();
  const uint32_t totalWords = palWords + idxWords;
  outWords.resize(baseOff + totalWords);
  outWordOffset = static_cast<uint32_t>(baseOff);
  outWordCount = static_cast<uint16_t>(totalWords);

  uint32_t* dst = outWords.data() + baseOff;
  if (bpeLog2 == 4u) {
    for (size_t i = 0; i < 2048u; ++i) {
      dst[i] = static_cast<uint32_t>(voxels[i * 2u]) |
               (static_cast<uint32_t>(voxels[i * 2u + 1u]) << 16u);
    }
  } else {
    for (uint32_t p = 0; p < palWords; ++p) {
      const uint16_t lo = localPalette[p * 2u];
      const uint16_t hi = (p * 2u + 1u < uniqueCount) ? localPalette[p * 2u + 1u] : 0u;
      dst[p] = static_cast<uint32_t>(lo) | (static_cast<uint32_t>(hi) << 16u);
    }
    uint32_t* idxDst = dst + palWords;
    if (bpeLog2 == 0u) {
      for (size_t w = 0; w < 128u; ++w) {
        uint32_t acc = 0u;
        const size_t base = w * 32u;
        for (uint32_t k = 0; k < 32u; ++k) {
          acc |= (static_cast<uint32_t>(stateToPal[voxels[base + k]]) << k);
        }
        idxDst[w] = acc;
      }
    } else if (bpeLog2 == 1u) {
      for (size_t w = 0; w < 256u; ++w) {
        uint32_t acc = 0u;
        const size_t base = w * 16u;
        for (uint32_t k = 0; k < 16u; ++k) {
          acc |= (static_cast<uint32_t>(stateToPal[voxels[base + k]]) << (k * 2u));
        }
        idxDst[w] = acc;
      }
    } else if (bpeLog2 == 2u) {
      for (size_t w = 0; w < 512u; ++w) {
        uint32_t acc = 0u;
        const size_t base = w * 8u;
        for (uint32_t k = 0; k < 8u; ++k) {
          acc |= (static_cast<uint32_t>(stateToPal[voxels[base + k]]) << (k * 4u));
        }
        idxDst[w] = acc;
      }
    } else {
      for (size_t w = 0; w < 1024u; ++w) {
        const size_t base = w * 4u;
        idxDst[w] = static_cast<uint32_t>(stateToPal[voxels[base + 0u]]) |
                    (static_cast<uint32_t>(stateToPal[voxels[base + 1u]]) << 8u) |
                    (static_cast<uint32_t>(stateToPal[voxels[base + 2u]]) << 16u) |
                    (static_cast<uint32_t>(stateToPal[voxels[base + 3u]]) << 24u);
      }
    }
  }

  const uint32_t resetCount = std::min<uint32_t>(uniqueCount, 257u);
  for (uint32_t k = 0; k < resetCount; ++k) {
    stateToPal[localPalette[k]] = -1;
  }
  if (uniqueCount > 257u) {
    std::fill(stateToPal.begin(), stateToPal.end(), -1);
  }
}

void unpackDirectBrick(const uint32_t* src, uint32_t packInfo, uint16_t outVoxels[4096]) {
  const uint32_t bpeLog2 = packInfo & 7u;
  if (bpeLog2 == 4u) {
    for (size_t i = 0; i < 2048u; ++i) {
      const uint32_t w = src[i];
      outVoxels[i * 2u] = static_cast<uint16_t>(w & 0xFFFFu);
      outVoxels[i * 2u + 1u] = static_cast<uint16_t>(w >> 16u);
    }
    return;
  }
  const uint32_t palWords = packInfo >> 3u;
  const uint32_t* idxSrc = src + palWords;
  const uint32_t perWordLog2 = 5u - bpeLog2;
  const uint32_t laneMask = (1u << perWordLog2) - 1u;
  const uint32_t bitMask = (1u << (1u << bpeLog2)) - 1u;
  for (uint32_t i = 0; i < 4096u; ++i) {
    const uint32_t palIdx = (idxSrc[i >> perWordLog2] >> ((i & laneMask) << bpeLog2)) & bitMask;
    const uint32_t pw = src[palIdx >> 1u];
    outVoxels[i] = static_cast<uint16_t>((pw >> ((palIdx & 1u) * 16u)) & 0xFFFFu);
  }
}

void decodeRegionToDirectBricks(const RegionJob& job,
                                std::vector<int16_t>& stateToPal,
                                RegionBrickResult& out) {
  out = RegionBrickResult{};
  const int32_t absX = std::abs(job.sx);
  const int32_t absY = std::abs(job.sy);
  const int32_t absZ = std::abs(job.sz);
  if (absX == 0 || absY == 0 || absZ == 0 || job.palette.empty() || job.rawStates.size == 0) {
    return;
  }

  const int32_t loX = job.ox + ((job.sx < 0) ? (job.sx + 1) : 0);
  const int32_t loY = job.oy + ((job.sy < 0) ? (job.sy + 1) : 0);
  const int32_t loZ = job.oz + ((job.sz < 0) ? (job.sz + 1) : 0);
  out.minX = loX;
  out.minY = loY;
  out.minZ = loZ;
  out.maxX = loX + absX - 1;
  out.maxY = loY + absY - 1;
  out.maxZ = loZ + absZ - 1;
  out.valid = true;

  const uint32_t bits = (job.palette.size() <= 1u)
                            ? 2u
                            : std::max<uint32_t>(2u, static_cast<uint32_t>(std::bit_width(job.palette.size() - 1u)));
  const uint64_t mask = (uint64_t{1} << bits) - 1ULL;
  const uint64_t volume = static_cast<uint64_t>(absX) * static_cast<uint64_t>(absY) * static_cast<uint64_t>(absZ);
  const uint8_t* wordsPtr = job.rawStates.data.get();
  const size_t wordCount = job.rawStates.size / 8u;
  const size_t palSize = job.palette.size();
  const uint16_t* palData = job.palette.data();
  const bool zeroIsAir = (palData[0] == 0u);

  const int32_t minSx = floorDiv16(loX);
  const int32_t maxSx = floorDiv16(out.maxX);
  const int32_t numSx = maxSx - minSx + 1;
  const int32_t minSz = floorDiv16(loZ);
  const int32_t maxSz = floorDiv16(out.maxZ);
  const int32_t numSz = maxSz - minSz + 1;

  // Flat dense 2D strip of active 16x16x16 sections for the current Y-section only (zero hash lookups!).
  struct StripSection {
    std::unique_ptr<uint16_t[]> voxels;
    uint64_t occMask = 0ULL;
    uint32_t nonAir = 0u;
    uint16_t firstSid = 0u;
    bool allSame = true;
  };
  const size_t stripCount = static_cast<size_t>(numSx) * static_cast<size_t>(numSz);
  std::vector<StripSection> strip(stripCount);
  std::vector<uint32_t> touchedSlots;
  touchedSlots.reserve(std::min<size_t>(stripCount, 4096u));

  // Reusable pool of 8KB section scratch blocks within this worker (eliminates malloc churn)
  std::vector<std::unique_ptr<uint16_t[]>> freePool;

  auto flushStrip = [&](int32_t sySec) {
    for (uint32_t slotIdx : touchedSlots) {
      StripSection& sec = strip[slotIdx];
      if (!sec.voxels || sec.nonAir == 0u) {
        if (sec.voxels) {
          freePool.push_back(std::move(sec.voxels));
        }
        sec = StripSection{};
        continue;
      }
      const int32_t gx = static_cast<int32_t>(slotIdx % static_cast<uint32_t>(numSx));
      const int32_t gz = static_cast<int32_t>(slotIdx / static_cast<uint32_t>(numSx));
      const uint64_t secKey = packSectionKey64(minSx + gx, sySec, minSz + gz);

      DirectBrick db{};
      db.secKey = secKey;
      if (sec.nonAir == 4096u && sec.allSame) {
        db.uniformSid = sec.firstSid;
        db.mask = ~0ULL;
        db.wordOffset = 0u;
        db.wordCount = 0u;
      } else {
        db.mask = sec.occMask;
        packBrickIntoWords(sec.voxels.get(), sec.occMask, stateToPal,
                           db.packInfo, out.words, db.wordOffset, db.wordCount);
      }
      out.bricks.push_back(db);

      freePool.push_back(std::move(sec.voxels));
      sec = StripSection{};
    }
    touchedSlots.clear();
  };

  size_t curWordIdx = 0;
  uint64_t w0 = (wordCount > 0) ? loadBe64(wordsPtr) : 0ULL;
  uint64_t w1 = (wordCount > 1) ? loadBe64(wordsPtr + 8) : 0ULL;

  uint64_t index = 0;
  uint64_t nonAirCount = 0;
  int32_t activeSySec = INT32_MIN;

  for (int32_t dy = 0; dy < absY; ++dy) {
    const int32_t wy = loY + dy;
    const int32_t sySec = floorDiv16(wy);
    if (sySec != activeSySec) {
      if (activeSySec != INT32_MIN) {
        flushStrip(activeSySec);
      }
      activeSySec = sySec;
    }
    const uint32_t ly = static_cast<uint32_t>(wy & 15);
    const uint32_t lyOff = ly << 8;
    const uint32_t byBitBase = (ly >> 2) * 16u;

    for (int32_t dz = 0; dz < absZ; ++dz) {
      const int32_t wz = loZ + dz;
      const int32_t szSec = floorDiv16(wz);
      const uint32_t lz = static_cast<uint32_t>(wz & 15);
      const uint32_t lzOff = lz << 4;
      const uint32_t bzBitBase = byBitBase + (lz >> 2) * 4u;
      const size_t rowBaseSlot = static_cast<size_t>(szSec - minSz) * static_cast<size_t>(numSx);

      int32_t curSx = INT32_MIN;
      StripSection* curStrip = nullptr;
      uint16_t* curVox = nullptr;

      for (int32_t dx = 0; dx < absX;) {
        if (index >= volume) break;
        const uint64_t bit = index * static_cast<uint64_t>(bits);
        const size_t wIdx = static_cast<size_t>(bit >> 6);
        if (wIdx >= wordCount) break;
        if (wIdx != curWordIdx) {
          if (wIdx == curWordIdx + 1u) {
            w0 = w1;
            curWordIdx = wIdx;
            w1 = (wIdx + 1u < wordCount) ? loadBe64(wordsPtr + (wIdx + 1u) * 8u) : 0ULL;
          } else {
            curWordIdx = wIdx;
            w0 = loadBe64(wordsPtr + wIdx * 8u);
            w1 = (wIdx + 1u < wordCount) ? loadBe64(wordsPtr + (wIdx + 1u) * 8u) : 0ULL;
          }
        }
        const uint32_t shift = static_cast<uint32_t>(bit & 63ULL);

        // Fast multi-voxel skip across all-zero 64-bit air words!
        if (zeroIsAir && w0 == 0ULL) {
          const uint64_t remRow = static_cast<uint64_t>(absX - dx);
          uint64_t skipVox = 0ULL;
          if (w1 == 0ULL) {
            const uint64_t maxNeedWords = (remRow * static_cast<uint64_t>(bits) + shift + 63ULL) >> 6;
            const size_t scanLimit = std::min(wordCount, curWordIdx + static_cast<size_t>(maxNeedWords));
            size_t endW = std::min(scanLimit, curWordIdx + 2u);
            while (endW < scanLimit && loadBe64(wordsPtr + endW * 8u) == 0ULL) {
              ++endW;
            }
            const uint64_t zeroBits = static_cast<uint64_t>(endW - curWordIdx) * 64ULL - shift;
            skipVox = zeroBits / bits;
          } else {
            skipVox = (64u - shift) / bits;
          }
          if (skipVox > 0ULL) {
            const uint64_t step = std::min(skipVox, remRow);
            dx += static_cast<int32_t>(step);
            index += step;
            continue;
          }
        }

        uint64_t id = w0 >> shift;
        if (shift + bits > 64u) {
          id |= w1 << (64u - shift);
        }
        id &= mask;
        ++index;
        if (id >= palSize) {
          ++dx;
          continue;
        }
        const uint16_t sid = palData[static_cast<size_t>(id)];
        if (sid == 0u) {
          ++dx;
          continue;
        }

        const int32_t wx = loX + dx;
        const int32_t sxSec = floorDiv16(wx);
        if (sxSec != curSx) {
          curSx = sxSec;
          const uint32_t slotIdx = static_cast<uint32_t>(rowBaseSlot + static_cast<size_t>(sxSec - minSx));
          curStrip = &strip[slotIdx];
          if (!curStrip->voxels) {
            if (!freePool.empty()) {
              curStrip->voxels = std::move(freePool.back());
              freePool.pop_back();
            } else {
              curStrip->voxels = std::make_unique<uint16_t[]>(4096u);
            }
            std::memset(curStrip->voxels.get(), 0, 4096u * sizeof(uint16_t));
            curStrip->occMask = 0ULL;
            curStrip->nonAir = 0u;
            curStrip->firstSid = sid;
            curStrip->allSame = true;
            touchedSlots.push_back(slotIdx);
          }
          curVox = curStrip->voxels.get();
        }
        const uint32_t lx = static_cast<uint32_t>(wx & 15);
        const size_t vIdx = static_cast<size_t>(lyOff | lzOff | lx);
        if (curVox[vIdx] == 0u) {
          ++curStrip->nonAir;
          ++nonAirCount;
        }
        if (sid != curStrip->firstSid) {
          curStrip->allSame = false;
        }
        curVox[vIdx] = sid;
        curStrip->occMask |= (1ULL << (bzBitBase + (lx >> 2)));
        ++dx;
      }
    }
  }
  if (activeSySec != INT32_MIN) {
    flushStrip(activeSySec);
  }
  out.bricks.shrink_to_fit();
  out.words.shrink_to_fit();
  out.nonAirBlocks = nonAirCount;
}

} // namespace

bool loadLitematicStreamingToRaymarch(const std::filesystem::path& path,
                                      ModelBaker& baker,
                                      size_t memoryLimitBytes,
                                      RaymarchWorldData& outWorld,
                                      StreamingLitematicMeta& outMeta,
                                      std::string& outError) {
  const auto t0 = std::chrono::steady_clock::now();
  outWorld = RaymarchWorldData{};
  outMeta = StreamingLitematicMeta{};

  ZlibFileStream stream;
  if (!stream.open(path, outError)) {
    return false;
  }

  // Memory budget policy (default 4096 MB = 4 GB)
  const size_t fixedOverheadBytes = 192u * kMb;
  const uint32_t hwThreads = std::max(1u, std::thread::hardware_concurrency());
  uint32_t numWorkers = std::clamp(hwThreads > 1u ? hwThreads - 1u : 1u, 1u, 12u);
  if (memoryLimitBytes > 0) {
    const size_t workerBudget = memoryLimitBytes / 8u;
    const uint32_t maxByRam = std::max<uint32_t>(1u, static_cast<uint32_t>(workerBudget / (24u * kMb)));
    numWorkers = std::min(numWorkers, maxByRam);
  }
  const size_t maxInflightRawBytes = (memoryLimitBytes > 0)
                                         ? std::clamp(memoryLimitBytes / 6u, 64u * kMb, 512u * kMb)
                                         : (512u * kMb);

  std::mutex mtx;
  std::condition_variable cvWorker;
  std::condition_variable cvProducer;
  std::deque<RegionJob> jobQueue;
  std::vector<RawBuffer> rawPool;
  size_t pooledRawBytes = 0;
  std::vector<RegionBrickResult> results;
  size_t inflightRawBytes = 0;
  size_t finishedBrickBytes = 0;
  bool producerDone = false;
  bool abortFlag = false;
  std::string workerError;

  auto releaseRawBufferLocked = [&](RawBuffer& buf) {
    const size_t cap = buf.capacity;
    if (!buf.data || cap == 0) {
      buf = RawBuffer{};
      return;
    }
    inflightRawBytes -= std::min(inflightRawBytes, cap);
    // Keep up to maxInflightRawBytes in reusable pool (avoids VirtualAlloc/VirtualFree + zero-fill churn)
    const bool keepInPool =
        !producerDone && !abortFlag &&
        (pooledRawBytes + cap <= maxInflightRawBytes) &&
        (memoryLimitBytes == 0 || fixedOverheadBytes + finishedBrickBytes + inflightRawBytes + pooledRawBytes + cap <= memoryLimitBytes);
    if (keepInPool) {
      buf.size = 0;
      pooledRawBytes += cap;
      rawPool.push_back(std::move(buf));
    } else {
      buf = RawBuffer{};
    }
  };

  auto acquireRawBuffer = [&](size_t needBytes) -> RawBuffer {
    RawBuffer chosen;
    {
      std::unique_lock<std::mutex> lk(mtx);
      cvProducer.wait(lk, [&]() {
        if (abortFlag) return true;
        if (inflightRawBytes == 0) return true;
        if (inflightRawBytes + needBytes > maxInflightRawBytes) return false;
        if (memoryLimitBytes > 0 &&
            fixedOverheadBytes + finishedBrickBytes + inflightRawBytes + needBytes > memoryLimitBytes) {
          return false;
        }
        return true;
      });
      if (abortFlag) {
        throw StreamError(workerError.empty() ? "Aborted due to memory limit" : workerError);
      }

      // First try to reuse a pooled buffer >= needBytes (best-fit) to avoid OS VirtualAlloc & zero-fill!
      size_t bestIdx = SIZE_MAX;
      size_t bestCap = SIZE_MAX;
      for (size_t i = 0; i < rawPool.size(); ++i) {
        if (rawPool[i].capacity >= needBytes && rawPool[i].capacity < bestCap) {
          bestCap = rawPool[i].capacity;
          bestIdx = i;
        }
      }
      if (bestIdx != SIZE_MAX) {
        chosen = std::move(rawPool[bestIdx]);
        rawPool[bestIdx] = std::move(rawPool.back());
        rawPool.pop_back();
        pooledRawBytes -= std::min(pooledRawBytes, chosen.capacity);
        chosen.size = needBytes;
        inflightRawBytes += chosen.capacity;
        return chosen;
      }

      // Evict pooled buffers if needed to make room under budget before fresh allocation.
      while (!rawPool.empty() &&
             ((memoryLimitBytes > 0 &&
               fixedOverheadBytes + finishedBrickBytes + inflightRawBytes + pooledRawBytes + needBytes > memoryLimitBytes) ||
              (inflightRawBytes + pooledRawBytes + needBytes > maxInflightRawBytes))) {
        pooledRawBytes -= std::min(pooledRawBytes, rawPool.back().capacity);
        rawPool.pop_back();
      }

      if (memoryLimitBytes > 0 &&
          fixedOverheadBytes + finishedBrickBytes + needBytes > memoryLimitBytes) {
        throw StreamError(
            "Single region BlockStates (" + std::to_string(needBytes / kMb) +
            " MB) + packed bricks (" + std::to_string(finishedBrickBytes / kMb) +
            " MB) exceeds memory limit (" + std::to_string(memoryLimitBytes / kMb) +
            " MB); increase --max-ram <MB>.");
      }
      inflightRawBytes += needBytes;
    }

    // Uninitialized allocation (C++20): skips 3+ GB of redundant memset(0) before zlib overwrites it!
    chosen.data = std::make_unique_for_overwrite<uint8_t[]>(needBytes);
    chosen.capacity = needBytes;
    chosen.size = needBytes;
    return chosen;
  };

  auto workerFn = [&]() {
    std::vector<int16_t> stateToPal(4096, -1);
    while (true) {
      RegionJob job;
      {
        std::unique_lock<std::mutex> lk(mtx);
        cvWorker.wait(lk, [&]() { return abortFlag || !jobQueue.empty() || producerDone; });
        if (abortFlag) return;
        if (jobQueue.empty()) {
          if (producerDone) return;
          continue;
        }
        job = std::move(jobQueue.front());
        jobQueue.pop_front();
      }

      RegionBrickResult res;
      try {
        decodeRegionToDirectBricks(job, stateToPal, res);
      } catch (const std::exception& e) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!abortFlag) {
          abortFlag = true;
          workerError = e.what();
        }
        releaseRawBufferLocked(job.rawStates);
        cvProducer.notify_all();
        cvWorker.notify_all();
        return;
      }

      std::vector<uint16_t>().swap(job.palette);
      const size_t resBytes = res.memoryBytes();

      {
        std::lock_guard<std::mutex> lk(mtx);
        releaseRawBufferLocked(job.rawStates);
        finishedBrickBytes += resBytes;
        if (job.regionIdx < results.size()) {
          results[job.regionIdx] = std::move(res);
        }
        if (memoryLimitBytes > 0 && fixedOverheadBytes + finishedBrickBytes > memoryLimitBytes) {
          abortFlag = true;
          workerError = "Compressed voxel bricks exceeded memory limit (" +
                        std::to_string(memoryLimitBytes / kMb) +
                        " MB); increase --max-ram <MB>.";
        }
      }
      cvProducer.notify_all();
    }
  };

  std::vector<std::thread> workers;
  workers.reserve(numWorkers);
  for (uint32_t i = 0; i < numWorkers; ++i) {
    workers.emplace_back(workerFn);
  }

  auto stopWorkers = [&]() {
    {
      std::lock_guard<std::mutex> lk(mtx);
      producerDone = true;
      rawPool.clear();
      pooledRawBytes = 0;
    }
    cvWorker.notify_all();
    cvProducer.notify_all();
    for (auto& t : workers) {
      if (t.joinable()) t.join();
    }
    rawPool.clear();
    rawPool.shrink_to_fit();
  };

  bool isLitematic = false;
  size_t regionCount = 0;
  std::string keyBuf;
  std::string valBuf;
  std::vector<std::pair<std::string, std::string>> propsScratch;

  try {
    const uint8_t rootType = stream.readU8();
    if (rootType != 10u) {
      throw StreamError("Schematic root is not an NBT compound");
    }
    stream.skipString();

    while (true) {
      const uint8_t t = stream.readU8();
      if (t == 0u) break;
      stream.readString(keyBuf);

      if (keyBuf == "Metadata" && t == 10u) {
        while (true) {
          const uint8_t mt = stream.readU8();
          if (mt == 0u) break;
          stream.readString(keyBuf);
          if (keyBuf == "Name" && mt == 8u) {
            stream.readString(outMeta.name);
          } else {
            stream.skipPayload(mt, 2);
          }
        }
      } else if (keyBuf == "Regions" && t == 10u) {
        isLitematic = true;
        while (true) {
          const uint8_t rt = stream.readU8();
          if (rt == 0u) break;
          stream.skipString(); // region name
          if (rt != 10u) {
            stream.skipPayload(rt, 2);
            continue;
          }

          RegionJob job{};
          bool hasPos = false, hasSize = false, hasStates = false;
          std::vector<SchematicEntity> regionEntities;
          std::vector<SchematicSign> regionSigns;

          while (true) {
            const uint8_t ft = stream.readU8();
            if (ft == 0u) break;
            stream.readString(keyBuf);
            if (keyBuf == "Position") {
              hasPos = readVec3i(stream, ft, job.ox, job.oy, job.oz, valBuf);
            } else if (keyBuf == "Size") {
              hasSize = readVec3i(stream, ft, job.sx, job.sy, job.sz, valBuf);
            } else if (keyBuf == "BlockStatePalette" && ft == 9u) {
              const uint8_t et = stream.readU8();
              const int32_t count = stream.readI32();
              if (count < 0) throw StreamError("Negative palette length");
              job.palette.resize(static_cast<size_t>(count), 0u);
              for (int32_t i = 0; i < count; ++i) {
                if (et == 10u) {
                  job.palette[static_cast<size_t>(i)] =
                      internPaletteEntry(stream, baker, keyBuf, valBuf, propsScratch);
                } else {
                  stream.skipPayload(et, 3);
                }
              }
            } else if (keyBuf == "BlockStates" && ft == 12u) {
              const int32_t n = stream.readI32();
              if (n < 0) throw StreamError("Negative BlockStates length");
              const size_t rawBytes = static_cast<size_t>(n) * 8u;
              if (rawBytes > 0) {
                job.rawStates = acquireRawBuffer(rawBytes);
                stream.readBytes(job.rawStates.data.get(), rawBytes);
              }
              hasStates = true;
            } else if (keyBuf == "Entities" && ft == 9u) {
              const uint8_t et = stream.readU8();
              const int32_t count = stream.readI32();
              if (count < 0) throw StreamError("Negative Entities list length");
              regionEntities.reserve(regionEntities.size() + static_cast<size_t>(count));
              for (int32_t i = 0; i < count; ++i) {
                if (et == 10u) {
                  SchematicEntity ent;
                  if (parseEntityCompound(stream, ent, keyBuf, valBuf)) {
                    regionEntities.push_back(std::move(ent));
                  }
                } else {
                  stream.skipPayload(et, 3);
                }
              }
            } else if (keyBuf == "TileEntities" && ft == 9u) {
              const uint8_t et = stream.readU8();
              const int32_t count = stream.readI32();
              if (count < 0) throw StreamError("Negative TileEntities list length");
              for (int32_t i = 0; i < count; ++i) {
                if (et == 10u) {
                  SchematicSign sign;
                  if (parseTileEntitySignCompound(stream, sign, keyBuf, valBuf)) {
                    regionSigns.push_back(std::move(sign));
                  }
                } else {
                  stream.skipPayload(et, 3);
                }
              }
            } else {
              // Skip PendingBlockTicks, PendingFluidTicks directly in stream
              stream.skipPayload(ft, 2);
            }
          }

          if (hasPos && hasSize && (!regionEntities.empty() || !regionSigns.empty())) {
            const int32_t loX = job.ox + ((job.sx < 0) ? (job.sx + 1) : 0);
            const int32_t loY = job.oy + ((job.sy < 0) ? (job.sy + 1) : 0);
            const int32_t loZ = job.oz + ((job.sz < 0) ? (job.sz + 1) : 0);
            for (auto& ent : regionEntities) {
              ent.x += static_cast<double>(loX);
              ent.y += static_cast<double>(loY);
              ent.z += static_cast<double>(loZ);
              if (ent.hasTilePos) {
                ent.tileX += loX;
                ent.tileY += loY;
                ent.tileZ += loZ;
              }
              outMeta.entities.push_back(std::move(ent));
            }
            for (auto& sign : regionSigns) {
              sign.x += loX;
              sign.y += loY;
              sign.z += loZ;
              outMeta.signs.push_back(std::move(sign));
            }
          }

          if (!hasPos || !hasSize || !hasStates || job.sx == 0 || job.sy == 0 || job.sz == 0) {
            if (job.rawStates.data) {
              std::lock_guard<std::mutex> lk(mtx);
              releaseRawBufferLocked(job.rawStates);
              cvProducer.notify_all();
            }
            continue;
          }

          {
            std::lock_guard<std::mutex> lk(mtx);
            if (abortFlag) {
              releaseRawBufferLocked(job.rawStates);
              throw StreamError(workerError.empty() ? "Aborted due to memory limit" : workerError);
            }
            job.regionIdx = regionCount++;
            results.resize(regionCount);
            jobQueue.push_back(std::move(job));
          }
          cvWorker.notify_one();
        }
      } else {
        stream.skipPayload(t, 1);
      }
    }
  } catch (const std::exception& e) {
    {
      std::lock_guard<std::mutex> lk(mtx);
      abortFlag = true;
    }
    stopWorkers();
    outError = e.what();
    return false;
  }

  stopWorkers();
  if (abortFlag) {
    outError = workerError.empty() ? "Streaming decode aborted." : workerError;
    return false;
  }
  if (!isLitematic) {
    outError = "Not a valid .litematic file (missing Regions compound).";
    return false;
  }

  const auto tDecoded = std::chrono::steady_clock::now();
  outMeta.streamAndDecodeMs = std::chrono::duration<double, std::milli>(tDecoded - t0).count();

  // Compute global section bounds & exact pre-allocation counts across all decoded regions.
  int32_t mnSx = INT32_MAX, mnSy = INT32_MAX, mnSz = INT32_MAX;
  int32_t mxSx = INT32_MIN, mxSy = INT32_MIN, mxSz = INT32_MIN;
  bool hasAnyBounds = false;
  size_t estBricks = 0;
  size_t estWords = 0;

  for (const auto& r : results) {
    if (!r.valid) continue;
    ++outMeta.regionCount;
    outMeta.totalNonAirBlocks += r.nonAirBlocks;
    if (!hasAnyBounds) {
      outMeta.minX = r.minX; outMeta.minY = r.minY; outMeta.minZ = r.minZ;
      outMeta.maxX = r.maxX; outMeta.maxY = r.maxY; outMeta.maxZ = r.maxZ;
      hasAnyBounds = true;
    } else {
      outMeta.minX = std::min(outMeta.minX, r.minX);
      outMeta.minY = std::min(outMeta.minY, r.minY);
      outMeta.minZ = std::min(outMeta.minZ, r.minZ);
      outMeta.maxX = std::max(outMeta.maxX, r.maxX);
      outMeta.maxY = std::max(outMeta.maxY, r.maxY);
      outMeta.maxZ = std::max(outMeta.maxZ, r.maxZ);
    }
    for (const auto& db : r.bricks) {
      const int32_t sx = signExtend21(db.secKey >> 42);
      const int32_t sy = signExtend21(db.secKey >> 21);
      const int32_t sz = signExtend21(db.secKey);
      mnSx = std::min(mnSx, sx); mxSx = std::max(mxSx, sx);
      mnSy = std::min(mnSy, sy); mxSy = std::max(mxSy, sy);
      mnSz = std::min(mnSz, sz); mxSz = std::max(mxSz, sz);
      if (db.wordCount > 0) {
        ++estBricks;
        estWords += db.wordCount;
      }
    }
  }

  if (mnSx > mxSx || mnSy > mxSy || mnSz > mxSz) {
    outError = "Schematic contains no non-air blocks.";
    return false;
  }

  const uint32_t dimX = static_cast<uint32_t>(mxSx - mnSx + 1);
  const uint32_t dimY = static_cast<uint32_t>(mxSy - mnSy + 1);
  const uint32_t dimZ = static_cast<uint32_t>(mxSz - mnSz + 1);
  const size_t totalGrid = static_cast<size_t>(dimX) * dimY * dimZ;
  if (totalGrid > 16'777'216ull) {
    outError = "Schematic section bounding grid exceeds 16M cells.";
    return false;
  }

  const size_t finalWorldBytes = totalGrid * sizeof(int32_t) +
                                 estBricks * sizeof(RaymarchBrickMeta) +
                                 estWords * sizeof(uint32_t);
  if (memoryLimitBytes > 0 && fixedOverheadBytes + finalWorldBytes > memoryLimitBytes) {
    outError = "Final DDA voxel grid (" + std::to_string(finalWorldBytes / kMb) +
               " MB) exceeds memory limit (" + std::to_string(memoryLimitBytes / kMb) +
               " MB); increase --max-ram <MB>.";
    return false;
  }

  outWorld.minSecX = mnSx;
  outWorld.minSecY = mnSy;
  outWorld.minSecZ = mnSz;
  outWorld.dimSecX = dimX;
  outWorld.dimSecY = dimY;
  outWorld.dimSecZ = dimZ;
  outWorld.sectionGrid.assign(totalGrid, 0);
  outWorld.brickMeta.reserve(estBricks);
  outWorld.brickVoxels.reserve(estWords);

  // Merge regions in deterministic order; non-overlapping bricks are zero-unpack direct memcpy!
  uint16_t tmpExisting[4096];
  uint16_t tmpIncoming[4096];
  std::vector<int16_t> stateToPal(4096, -1);

  for (auto& r : results) {
    if (!r.valid) continue;
    for (const auto& db : r.bricks) {
      const int32_t sx = signExtend21(db.secKey >> 42);
      const int32_t sy = signExtend21(db.secKey >> 21);
      const int32_t sz = signExtend21(db.secKey);
      const size_t gx = static_cast<size_t>(sx - mnSx);
      const size_t gy = static_cast<size_t>(sy - mnSy);
      const size_t gz = static_cast<size_t>(sz - mnSz);
      const size_t gridIdx = gx + gz * dimX + gy * static_cast<size_t>(dimX) * dimZ;

      const int32_t existing = outWorld.sectionGrid[gridIdx];
      if (existing == 0) {
        if (db.wordCount == 0u) {
          outWorld.sectionGrid[gridIdx] = -(static_cast<int32_t>(db.uniformSid) + 1);
        } else {
          const uint32_t brickIdx = outWorld.brickCount++;
          const size_t dstOff = outWorld.brickVoxels.size();
          outWorld.brickVoxels.resize(dstOff + db.wordCount);
          std::memcpy(outWorld.brickVoxels.data() + dstOff,
                      r.words.data() + db.wordOffset,
                      static_cast<size_t>(db.wordCount) * sizeof(uint32_t));
          RaymarchBrickMeta m{};
          m.maskLo = static_cast<uint32_t>(db.mask & 0xFFFFFFFFULL);
          m.maskHi = static_cast<uint32_t>(db.mask >> 32u);
          m.dataOffset = static_cast<uint32_t>(dstOff);
          m.packInfo = db.packInfo;
          outWorld.brickMeta.push_back(m);
          outWorld.sectionGrid[gridIdx] = static_cast<int32_t>(brickIdx + 1u);
        }
      } else {
        // Rare multi-region overlap on the same 16x16x16 section: unpack + overlay non-air + re-pack.
        if (existing < 0) {
          std::fill_n(tmpExisting, 4096u, static_cast<uint16_t>(-(existing + 1)));
        } else {
          const uint32_t oldBrick = static_cast<uint32_t>(existing - 1);
          for (uint32_t i = 0; i < 4096u; ++i) {
            tmpExisting[i] = outWorld.readBrickVoxel(oldBrick, i);
          }
        }
        if (db.wordCount == 0u) {
          std::fill_n(tmpIncoming, 4096u, db.uniformSid);
        } else {
          unpackDirectBrick(r.words.data() + db.wordOffset, db.packInfo, tmpIncoming);
        }
        bool anyNonAir = false;
        bool allSame = true;
        uint64_t newMask = 0ULL;
        for (size_t i = 0; i < 4096u; ++i) {
          if (tmpIncoming[i] != 0u) tmpExisting[i] = tmpIncoming[i];
        }
        const uint16_t firstSid = tmpExisting[0];
        for (int ly = 0; ly < 16; ++ly) {
          const int by = ly >> 2;
          for (int lz = 0; lz < 16; ++lz) {
            const int bz = lz >> 2;
            const int rowOff = (ly << 8) | (lz << 4);
            for (int lx = 0; lx < 16; ++lx) {
              const uint16_t sid = tmpExisting[rowOff | lx];
              if (sid != firstSid) allSame = false;
              if (sid != 0u) {
                anyNonAir = true;
                newMask |= (1ULL << ((lx >> 2) + bz * 4 + by * 16));
              }
            }
          }
        }
        if (!anyNonAir) {
          outWorld.sectionGrid[gridIdx] = 0;
        } else if (allSame) {
          outWorld.sectionGrid[gridIdx] = -(static_cast<int32_t>(firstSid) + 1);
        } else {
          uint32_t packInfo = 0u, wordOff = 0u;
          uint16_t wordCnt = 0u;
          packBrickIntoWords(tmpExisting, newMask, stateToPal,
                             packInfo, outWorld.brickVoxels, wordOff, wordCnt);
          const uint32_t brickIdx = outWorld.brickCount++;
          RaymarchBrickMeta m{};
          m.maskLo = static_cast<uint32_t>(newMask & 0xFFFFFFFFULL);
          m.maskHi = static_cast<uint32_t>(newMask >> 32u);
          m.dataOffset = wordOff;
          m.packInfo = packInfo;
          outWorld.brickMeta.push_back(m);
          outWorld.sectionGrid[gridIdx] = static_cast<int32_t>(brickIdx + 1u);
        }
      }
    }
    // Release each merged region immediately to keep merge peak RAM low.
    std::vector<DirectBrick>().swap(r.bricks);
    std::vector<uint32_t>().swap(r.words);
  }
  std::vector<RegionBrickResult>{}.swap(results);

  if (outMeta.name.empty()) {
    const auto stemU8 = path.stem().u8string();
    outMeta.name.assign(reinterpret_cast<const char*>(stemU8.data()), stemU8.size());
  }

  const auto tEnd = std::chrono::steady_clock::now();
  outMeta.mergeMs = std::chrono::duration<double, std::milli>(tEnd - tDecoded).count();
  outMeta.peakRamMB = queryPeakRamMB();
  return true;
}

} // namespace tuff::vkc
