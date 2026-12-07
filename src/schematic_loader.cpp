#include "schematic_loader.hpp"

#include "json_lite.hpp"
#include "nbt_stream.hpp"

#include <algorithm>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <string_view>

namespace tuff::vkc {

namespace {

inline int32_t floorDiv16(int32_t v) {
  return (v >= 0) ? (v >> 4) : ((v - 15) / 16);
}

using ScratchSectionMap = std::unordered_map<uint64_t, std::unique_ptr<uint16_t[]>>;

uint16_t* getOrCreateScratchSection(ScratchSectionMap& scratch, int32_t sx, int32_t sy, int32_t sz) {
  const uint64_t key = packSectionKey(sx, sy, sz);
  auto it = scratch.find(key);
  if (it != scratch.end()) {
    return it->second.get();
  }
  auto arr = std::make_unique<uint16_t[]>(4096);
  std::fill_n(arr.get(), 4096, uint16_t{0});
  uint16_t* ptr = arr.get();
  scratch.emplace(key, std::move(arr));
  return ptr;
}

void setScratchBlock(ScratchSectionMap& scratch, uint64_t& nonAirBlocks,
                     int32_t wx, int32_t wy, int32_t wz, uint16_t stateId) {
  if (stateId == 0) return;
  const int32_t sx = floorDiv16(wx);
  const int32_t sy = floorDiv16(wy);
  const int32_t sz = floorDiv16(wz);
  uint16_t* sec = getOrCreateScratchSection(scratch, sx, sy, sz);
  const int32_t lx = wx - sx * 16;
  const int32_t ly = wy - sy * 16;
  const int32_t lz = wz - sz * 16;
  const size_t idx = static_cast<size_t>((ly << 8) | (lz << 4) | lx);
  if (sec[idx] == 0) {
    ++nonAirBlocks;
  }
  sec[idx] = stateId;
}

void flushScratchToPacked(ScratchSectionMap& scratch, SchematicRegionData& reg) {
  if (scratch.empty()) return;
  reg.sections.reserve(reg.sections.size() + scratch.size());
  for (auto& kv : scratch) {
    if (!kv.second) continue;
    PackedSection ps = PackedSection::packFrom(kv.second.get());
    if (!ps.isUniformAir()) {
      reg.sections.emplace(kv.first, std::move(ps));
    }
  }
  scratch.clear();
}

std::string_view trimSv(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '\r' || sv.front() == '\n')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '\r' || sv.back() == '\n')) {
    sv.remove_suffix(1);
  }
  return sv;
}

void parseBlockStateString(std::string_view raw, std::string& outName,
                           std::vector<std::pair<std::string, std::string>>& outProps) {
  outProps.clear();
  raw = trimSv(raw);
  const size_t br = raw.find('[');
  if (br == std::string_view::npos) {
    outName = std::string(raw);
    return;
  }
  outName = std::string(trimSv(raw.substr(0, br)));
  size_t endBr = raw.rfind(']');
  if (endBr == std::string_view::npos || endBr <= br + 1) {
    return;
  }
  std::string_view body = raw.substr(br + 1, endBr - br - 1);
  while (!body.empty()) {
    size_t comma = body.find(',');
    std::string_view pair = (comma == std::string_view::npos) ? body : body.substr(0, comma);
    size_t eq = pair.find('=');
    if (eq != std::string_view::npos) {
      std::string_view k = trimSv(pair.substr(0, eq));
      std::string_view v = trimSv(pair.substr(eq + 1));
      if (!k.empty()) {
        outProps.emplace_back(std::string(k), std::string(v));
      }
    }
    if (comma == std::string_view::npos) break;
    body.remove_prefix(comma + 1);
  }
}

inline uint64_t loadBe64(const uint8_t* p) noexcept {
  return (static_cast<uint64_t>(p[0]) << 56) | (static_cast<uint64_t>(p[1]) << 48) |
         (static_cast<uint64_t>(p[2]) << 40) | (static_cast<uint64_t>(p[3]) << 32) |
         (static_cast<uint64_t>(p[4]) << 24) | (static_cast<uint64_t>(p[5]) << 16) |
         (static_cast<uint64_t>(p[6]) << 8)  | static_cast<uint64_t>(p[7]);
}

inline bool readVec3iStream(StreamNbt& r, uint8_t tagType, int32_t& x, int32_t& y, int32_t& z) {
  return readVec3iNbtStream(r, tagType, x, y, z);
}

uint16_t internPaletteEntryStream(StreamNbt& r, ModelBaker& baker,
                                  std::vector<std::pair<std::string, std::string>>& propsScratch) {
  std::string_view name;
  propsScratch.clear();
  while (true) {
    const uint8_t t = r.readU8();
    if (t == 0u) break;
    const std::string_view k = r.readString();
    if (k == "Name" && t == 8u) {
      name = r.readString();
    } else if (k == "Properties" && t == 10u) {
      while (true) {
        const uint8_t pt = r.readU8();
        if (pt == 0u) break;
        const std::string_view pk = r.readString();
        if (pt == 8u) {
          propsScratch.emplace_back(std::string(pk), std::string(r.readString()));
        } else if (StreamNbt::isIntType(pt)) {
          propsScratch.emplace_back(std::string(pk), std::to_string(r.readIntByType(pt)));
        } else {
          r.skipPayload(pt, 2);
        }
      }
    } else {
      r.skipPayload(t, 2);
    }
  }
  if (name.empty()) return 0;
  return baker.internBlockState(name, propsScratch);
}

bool decodeLitematicRegion(const std::string& regName, int32_t ox, int32_t oy, int32_t oz,
                           bool hasPos, int32_t sx, int32_t sy, int32_t sz, bool hasSize,
                           const std::vector<uint16_t>& palette,
                           const uint8_t* wordsPtr, size_t wordCount, bool hasStates,
                           SchematicRegionData& outReg, std::string& error,
                           const SchematicProgressFn& progress = {},
                           const std::atomic<bool>* cancel = nullptr) {
  if (!hasPos || !hasSize) {
    error = "Invalid .litematic region Position/Size in '" + regName + "'";
    return false;
  }
  const int32_t absX = std::abs(sx);
  const int32_t absY = std::abs(sy);
  const int32_t absZ = std::abs(sz);
  if (absX == 0 || absY == 0 || absZ == 0) {
    outReg.info.name = regName;
    outReg.info.visible = false;
    return true;
  }
  if (palette.empty() || !hasStates) {
    error = "Invalid .litematic palette/BlockStates in '" + regName + "'";
    return false;
  }

  const int32_t loX = ox + ((sx < 0) ? (sx + 1) : 0);
  const int32_t loY = oy + ((sy < 0) ? (sy + 1) : 0);
  const int32_t loZ = oz + ((sz < 0) ? (sz + 1) : 0);
  const int32_t hiX = loX + absX - 1;
  const int32_t hiY = loY + absY - 1;
  const int32_t hiZ = loZ + absZ - 1;

  const uint32_t bits = (palette.size() <= 1)
                            ? 2u
                            : std::max<uint32_t>(2u, static_cast<uint32_t>(std::bit_width(palette.size() - 1)));
  const uint64_t mask = (uint64_t{1} << bits) - 1ULL;
  const uint64_t volume = static_cast<uint64_t>(absX) * static_cast<uint64_t>(absY) * static_cast<uint64_t>(absZ);

  outReg.info.name = regName;
  outReg.info.minX = loX;
  outReg.info.minY = loY;
  outReg.info.minZ = loZ;
  outReg.info.maxX = hiX;
  outReg.info.maxY = hiY;
  outReg.info.maxZ = hiZ;
  outReg.info.visible = true;

  const int32_t minSx = floorDiv16(loX);
  const int32_t maxSx = floorDiv16(hiX);
  const int32_t numSx = maxSx - minSx + 1;
  ScratchSectionMap scratch;
  std::vector<uint16_t*> rowSecs(static_cast<size_t>(numSx), nullptr);
  int32_t cachedSy = INT32_MIN;
  int32_t cachedSz = INT32_MIN;
  int32_t activeSySec = INT32_MIN;

  size_t curWordIdx = 0;
  uint64_t w0 = (wordCount > 0) ? loadBe64(wordsPtr) : 0;
  uint64_t w1 = (wordCount > 1) ? loadBe64(wordsPtr + 8) : 0;

  uint64_t index = 0;
  uint64_t nonAirCount = 0;
  const size_t palSize = palette.size();

  for (int32_t dy = 0; dy < absY; ++dy) {
    if (cancel && cancel->load(std::memory_order_relaxed)) {
      error = "加载已取消";
      return false;
    }
    if (progress && (dy & 7) == 0) {
      const float frac = 0.20f + 0.50f * (static_cast<float>(dy) / static_cast<float>(std::max(1, absY)));
      progress("解码体素区段", frac, static_cast<uint64_t>(dy), static_cast<uint64_t>(absY));
    }
    const int32_t wy = loY + dy;
    const int32_t sySec = floorDiv16(wy);
    if (sySec != activeSySec) {
      if (activeSySec != INT32_MIN) {
        flushScratchToPacked(scratch, outReg);
        std::fill(rowSecs.begin(), rowSecs.end(), nullptr);
      }
      activeSySec = sySec;
    }
    const uint32_t lyOff = static_cast<uint32_t>(wy & 15) << 8;

    for (int32_t dz = 0; dz < absZ; ++dz) {
      const int32_t wz = loZ + dz;
      const int32_t szSec = floorDiv16(wz);
      const uint32_t lzOff = static_cast<uint32_t>(wz & 15) << 4;
      if (sySec != cachedSy || szSec != cachedSz) {
        std::fill(rowSecs.begin(), rowSecs.end(), nullptr);
        cachedSy = sySec;
        cachedSz = szSec;
      }

      uint16_t* curSec = nullptr;
      int32_t curSx = INT32_MIN;

      for (int32_t dx = 0; dx < absX; ++dx, ++index) {
        if (index >= volume) break;
        const uint64_t bit = index * static_cast<uint64_t>(bits);
        const size_t wIdx = static_cast<size_t>(bit >> 6);
        if (wIdx >= wordCount) break;
        if (wIdx != curWordIdx) {
          if (wIdx == curWordIdx + 1u) {
            w0 = w1;
            curWordIdx = wIdx;
            w1 = (wIdx + 1u < wordCount) ? loadBe64(wordsPtr + (wIdx + 1u) * 8u) : 0;
          } else {
            curWordIdx = wIdx;
            w0 = loadBe64(wordsPtr + wIdx * 8u);
            w1 = (wIdx + 1u < wordCount) ? loadBe64(wordsPtr + (wIdx + 1u) * 8u) : 0;
          }
        }
        const uint32_t shift = static_cast<uint32_t>(bit & 63ULL);
        uint64_t id = w0 >> shift;
        if (shift + bits > 64u) {
          id |= w1 << (64u - shift);
        }
        id &= mask;
        if (id >= palSize) continue;
        const uint16_t sid = palette[static_cast<size_t>(id)];
        if (sid == 0) continue;

        const int32_t wx = loX + dx;
        const int32_t sxSec = floorDiv16(wx);
        if (sxSec != curSx) {
          curSx = sxSec;
          uint16_t*& slot = rowSecs[static_cast<size_t>(sxSec - minSx)];
          if (!slot) {
            slot = getOrCreateScratchSection(scratch, sxSec, sySec, szSec);
          }
          curSec = slot;
        }
        const size_t vIdx = static_cast<size_t>(lyOff | lzOff | static_cast<uint32_t>(wx & 15));
        if (curSec[vIdx] == 0) {
          ++nonAirCount;
        }
        curSec[vIdx] = sid;
      }
    }
  }
  flushScratchToPacked(scratch, outReg);
  ScratchSectionMap{}.swap(scratch);
  outReg.info.nonAirBlocks = nonAirCount;
  return true;
}

void collectJsonTextRecursive(const json::Value& v, std::string& out) {
  if (v.isString()) {
    out.append(v.asString());
    return;
  }
  if (v.isArray()) {
    for (const auto& elem : v.asArray()) {
      collectJsonTextRecursive(elem, out);
    }
    return;
  }
  if (v.isObject()) {
    if (const auto* t = v.find("text"); t && t->isString()) {
      out.append(t->asString());
    }
    if (const auto* ex = v.find("extra"); ex && ex->isArray()) {
      for (const auto& elem : ex->asArray()) {
        collectJsonTextRecursive(elem, out);
      }
    }
  }
}

std::string stripSectionColorCodes(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (size_t i = 0; i < sv.size(); ++i) {
    if (static_cast<unsigned char>(sv[i]) == 0xC2u && (i + 1) < sv.size() &&
        static_cast<unsigned char>(sv[i + 1]) == 0xA7u) {
      i += 2; // skip UTF-8 '§' (C2 A7) + formatting code char
      continue;
    }
    out.push_back(sv[i]);
  }
  return out;
}

std::string extractPlainSignLine(std::string_view raw) {
  raw = trimSv(raw);
  if (raw.empty() || raw == "\"\"" || raw == "{}" || raw == "null") {
    return {};
  }
  std::string cur(raw);
  for (int pass = 0; pass < 2; ++pass) {
    const std::string_view sv = trimSv(cur);
    if (sv.empty() || sv == "\"\"" || sv == "{}") return {};
    if (sv.front() == '"' || sv.front() == '{' || sv.front() == '[') {
      json::Value val;
      if (json::parse(sv, val)) {
        std::string extracted;
        collectJsonTextRecursive(val, extracted);
        cur = std::move(extracted);
        continue;
      }
    }
    break;
  }
  std::string cleaned = stripSectionColorCodes(cur);
  return std::string(trimSv(cleaned));
}

bool signHasAnyText(const SchematicSignText& s) {
  for (const auto& l : s.frontLines) if (!l.empty()) return true;
  for (const auto& l : s.backLines) if (!l.empty()) return true;
  return false;
}

void parseSignSideCompound(StreamNbt& r, std::array<std::string, 4>& outLines) {
  while (true) {
    const uint8_t t = r.readU8();
    if (t == 0u) break;
    const std::string_view k = r.readString();
    if (k == "messages" && t == 9u) {
      const uint8_t et = r.readU8();
      const int32_t count = r.readI32();
      if (count < 0) r.fail("negative sign messages length");
      for (int32_t i = 0; i < count; ++i) {
        if (et == 8u && i < 4) {
          outLines[static_cast<size_t>(i)] = extractPlainSignLine(r.readString());
        } else if (et == 10u && i < 4) {
          // 1.21.5+ can serialize text components as NBT compounds; fallback to text key
          std::string line;
          while (true) {
            const uint8_t mt = r.readU8();
            if (mt == 0u) break;
            const std::string_view mk = r.readString();
            if (mk == "text" && mt == 8u) {
              line.append(r.readString());
            } else {
              r.skipPayload(mt, 5);
            }
          }
          outLines[static_cast<size_t>(i)] = stripSectionColorCodes(trimSv(line));
        } else {
          r.skipPayload(et, 4);
        }
      }
    } else {
      r.skipPayload(t, 4);
    }
  }
}

bool parseBlockEntityCompoundForSign(StreamNbt& r, SchematicSignText& outSign) {
  outSign = {};
  bool knownNonSign = false;
  bool hasSignId = false;
  bool hasTextField = false;
  bool hasPos = false;

  while (true) {
    const uint8_t t = r.readU8();
    if (t == 0u) break;
    const std::string_view k = r.readString();
    if (knownNonSign) {
      r.skipPayload(t, 3);
      continue;
    }
    if ((k == "id" || k == "Id") && t == 8u) {
      const std::string_view idVal = r.readString();
      if (idVal.find("sign") != std::string_view::npos) {
        hasSignId = true;
      } else {
        knownNonSign = true;
      }
    } else if (k == "x" && StreamNbt::isIntType(t)) {
      outSign.x = static_cast<int32_t>(r.readIntByType(t));
      hasPos = true;
    } else if (k == "y" && StreamNbt::isIntType(t)) {
      outSign.y = static_cast<int32_t>(r.readIntByType(t));
    } else if (k == "z" && StreamNbt::isIntType(t)) {
      outSign.z = static_cast<int32_t>(r.readIntByType(t));
    } else if (k == "Pos") {
      hasPos = readVec3iStream(r, t, outSign.x, outSign.y, outSign.z);
    } else if (k == "front_text" && t == 10u) {
      parseSignSideCompound(r, outSign.frontLines);
      hasTextField = true;
    } else if (k == "back_text" && t == 10u) {
      parseSignSideCompound(r, outSign.backLines);
      hasTextField = true;
    } else if ((k == "Text1" || k == "Text2" || k == "Text3" || k == "Text4") && t == 8u) {
      const size_t lineIdx = static_cast<size_t>(k[4] - '1');
      outSign.frontLines[lineIdx] = extractPlainSignLine(r.readString());
      hasTextField = true;
    } else {
      r.skipPayload(t, 3);
    }
  }
  return !knownNonSign && (hasSignId || hasTextField) && hasPos && signHasAnyText(outSign);
}

void parseSignTileEntitiesList(StreamNbt& r, std::vector<SchematicSignText>& outSigns) {
  const uint8_t et = r.readU8();
  const int32_t count = r.readI32();
  if (count < 0) r.fail("negative TileEntities length");
  for (int32_t i = 0; i < count; ++i) {
    if (et == 10u) {
      SchematicSignText s;
      if (parseBlockEntityCompoundForSign(r, s)) {
        outSigns.push_back(std::move(s));
      }
    } else {
      r.skipPayload(et, 2);
    }
  }
}

bool parseSchematicStream(StreamNbt& r, ModelBaker& baker, LoadedSchematic& out, std::string& error,
                          const SchematicProgressFn& progress, const std::atomic<bool>* cancel) {
  const uint8_t rootType = r.readU8();
  if (rootType != 10u) {
    error = "Schematic root is not an NBT compound";
    return false;
  }
  (void)r.readString();

  // State holders covering .litematic, .schem (v2/v3), and .nbt structure
  bool isLitematic = false;
  bool hasAnyBounds = false;

  // Sponge .schem state
  bool hasWidth = false, hasHeight = false, hasLength = false;
  int32_t width = 0, height = 0, length = 0;
  int32_t offX = 0, offY = 0, offZ = 0;
  std::vector<std::pair<std::string_view, uint32_t>> schemPaletteEntries;
  uint32_t schemMaxPalId = 0;
  const uint8_t* schemDataPtr = nullptr;
  size_t schemDataSize = 0;
  bool hasSchemPalette = false, hasSchemData = false;
  std::vector<SchematicSignText> schemRawSigns;

  // Vanilla .nbt structure state
  bool hasNbtSize = false;
  int32_t nbtSx = 0, nbtSy = 0, nbtSz = 0;
  std::vector<uint16_t> nbtPalette;
  struct RawNbtBlock { int32_t x, y, z; int64_t state; };
  std::vector<RawNbtBlock> nbtBlocks;
  bool hasNbtPalette = false, hasNbtBlocks = false;

  std::vector<std::pair<std::string, std::string>> propsScratch;

  auto parseSpongeBlocksCompound = [&](StreamNbt& sr) {
    while (true) {
      const uint8_t t = sr.readU8();
      if (t == 0u) break;
      const std::string_view k = sr.readString();
      if (k == "Palette" && t == 10u) {
        hasSchemPalette = true;
        while (true) {
          const uint8_t pt = sr.readU8();
          if (pt == 0u) break;
          const std::string_view pk = sr.readString();
          if (StreamNbt::isIntType(pt)) {
            const int64_t val = sr.readIntByType(pt);
            if (val >= 0) {
              const uint32_t pid = static_cast<uint32_t>(val);
              schemMaxPalId = std::max(schemMaxPalId, pid);
              schemPaletteEntries.emplace_back(pk, pid);
            }
          } else {
            sr.skipPayload(pt, 2);
          }
        }
      } else if ((k == "Data" || k == "BlockData") && t == 7u) {
        const int32_t n = sr.readI32();
        if (n < 0 || !sr.canRead(static_cast<size_t>(n))) sr.fail("invalid schem BlockData length");
        schemDataPtr = sr.ptr + sr.pos;
        schemDataSize = static_cast<size_t>(n);
        hasSchemData = true;
        sr.skip(schemDataSize);
      } else if ((k == "BlockEntities" || k == "TileEntities") && t == 9u) {
        parseSignTileEntitiesList(sr, schemRawSigns);
      } else {
        sr.skipPayload(t, 2);
      }
    }
  };

  auto parseSpongeWrapper = [&](StreamNbt& sr) {
    while (true) {
      const uint8_t t = sr.readU8();
      if (t == 0u) break;
      const std::string_view k = sr.readString();
      if (k == "Width" && StreamNbt::isIntType(t)) {
        width = static_cast<int32_t>(sr.readIntByType(t));
        hasWidth = true;
      } else if (k == "Height" && StreamNbt::isIntType(t)) {
        height = static_cast<int32_t>(sr.readIntByType(t));
        hasHeight = true;
      } else if (k == "Length" && StreamNbt::isIntType(t)) {
        length = static_cast<int32_t>(sr.readIntByType(t));
        hasLength = true;
      } else if (k == "Offset") {
        readVec3iStream(sr, t, offX, offY, offZ);
      } else if (k == "Palette" && t == 10u) {
        hasSchemPalette = true;
        while (true) {
          const uint8_t pt = sr.readU8();
          if (pt == 0u) break;
          const std::string_view pk = sr.readString();
          if (StreamNbt::isIntType(pt)) {
            const int64_t val = sr.readIntByType(pt);
            if (val >= 0) {
              const uint32_t pid = static_cast<uint32_t>(val);
              schemMaxPalId = std::max(schemMaxPalId, pid);
              schemPaletteEntries.emplace_back(pk, pid);
            }
          } else {
            sr.skipPayload(pt, 2);
          }
        }
      } else if (k == "BlockData" && t == 7u) {
        const int32_t n = sr.readI32();
        if (n < 0 || !sr.canRead(static_cast<size_t>(n))) sr.fail("invalid schem BlockData length");
        schemDataPtr = sr.ptr + sr.pos;
        schemDataSize = static_cast<size_t>(n);
        hasSchemData = true;
        sr.skip(schemDataSize);
      } else if (k == "Blocks" && t == 10u) {
        parseSpongeBlocksCompound(sr);
      } else if ((k == "BlockEntities" || k == "TileEntities") && t == 9u) {
        parseSignTileEntitiesList(sr, schemRawSigns);
      } else {
        sr.skipPayload(t, 1);
      }
    }
  };

  while (true) {
    const uint8_t t = r.readU8();
    if (t == 0u) break;
    const std::string_view key = r.readString();

    if (key == "Metadata" && t == 10u) {
      while (true) {
        const uint8_t mt = r.readU8();
        if (mt == 0u) break;
        const std::string_view mk = r.readString();
        if (mk == "Name" && mt == 8u) {
          out.meta.name = std::string(r.readString());
        } else if (mk == "Author" && mt == 8u) {
          out.meta.author = std::string(r.readString());
        } else {
          r.skipPayload(mt, 2);
        }
      }
    } else if (key == "Regions" && t == 10u) {
      isLitematic = true;
      while (true) {
        const uint8_t rt = r.readU8();
        if (rt == 0u) break;
        const std::string regName(r.readString());
        if (rt != 10u) {
          r.skipPayload(rt, 2);
          continue;
        }
        int32_t ox = 0, oy = 0, oz = 0;
        int32_t sx = 0, sy = 0, sz = 0;
        bool hasPos = false, hasSize = false, hasStates = false;
        std::vector<uint16_t> palette;
        std::vector<SchematicSignText> regionSigns;
        const uint8_t* wordsPtr = nullptr;
        size_t wordCount = 0;

        while (true) {
          if (cancel && cancel->load(std::memory_order_relaxed)) {
            error = "加载已取消";
            return false;
          }
          const uint8_t ft = r.readU8();
          if (ft == 0u) break;
          const std::string_view fk = r.readString();
          if (fk == "Position") {
            hasPos = readVec3iStream(r, ft, ox, oy, oz);
          } else if (fk == "Size") {
            hasSize = readVec3iStream(r, ft, sx, sy, sz);
          } else if (fk == "BlockStatePalette" && ft == 9u) {
            if (progress) {
              progress("烘焙方块模型与贴图", 0.12f, 0, 0);
            }
            const uint8_t et = r.readU8();
            const int32_t count = r.readI32();
            if (count < 0) r.fail("negative palette length");
            palette.resize(static_cast<size_t>(count), 0);
            for (int32_t i = 0; i < count; ++i) {
              if (et == 10u) {
                palette[static_cast<size_t>(i)] = internPaletteEntryStream(r, baker, propsScratch);
              } else {
                r.skipPayload(et, 3);
              }
            }
          } else if (fk == "BlockStates" && ft == 12u) {
            const int32_t n = r.readI32();
            if (n < 0) r.fail("negative BlockStates length");
            const uint64_t bytes = static_cast<uint64_t>(n) * 8ULL;
            if (bytes > r.size - r.pos) r.fail("BlockStates out of bounds");
            wordsPtr = r.ptr + r.pos;
            wordCount = static_cast<size_t>(n);
            hasStates = true;
            r.skip(static_cast<size_t>(bytes));
          } else if (fk == "TileEntities" && ft == 9u) {
            parseSignTileEntitiesList(r, regionSigns);
          } else {
            // Skip Entities, PendingBlockTicks, PendingFluidTicks in O(n) bytes with 0 allocs
            r.skipPayload(ft, 2);
          }
        }

        if (hasSize && (sx == 0 || sy == 0 || sz == 0)) {
          continue;
        }
        SchematicRegionData reg;
        if (!decodeLitematicRegion(regName, ox, oy, oz, hasPos, sx, sy, sz, hasSize,
                                   palette, wordsPtr, wordCount, hasStates, reg, error,
                                   progress, cancel)) {
          return false;
        }
        for (auto& s : regionSigns) {
          s.x += reg.info.minX;
          s.y += reg.info.minY;
          s.z += reg.info.minZ;
          out.signTexts.push_back(std::move(s));
        }
        if (!hasAnyBounds) {
          out.meta.minX = reg.info.minX;
          out.meta.minY = reg.info.minY;
          out.meta.minZ = reg.info.minZ;
          out.meta.maxX = reg.info.maxX;
          out.meta.maxY = reg.info.maxY;
          out.meta.maxZ = reg.info.maxZ;
          hasAnyBounds = true;
        } else {
          out.meta.minX = std::min(out.meta.minX, reg.info.minX);
          out.meta.minY = std::min(out.meta.minY, reg.info.minY);
          out.meta.minZ = std::min(out.meta.minZ, reg.info.minZ);
          out.meta.maxX = std::max(out.meta.maxX, reg.info.maxX);
          out.meta.maxY = std::max(out.meta.maxY, reg.info.maxY);
          out.meta.maxZ = std::max(out.meta.maxZ, reg.info.maxZ);
        }
        out.meta.totalNonAirBlocks += reg.info.nonAirBlocks;
        out.regions.push_back(std::move(reg));
      }
    } else if (key == "Schematic" && t == 10u) {
      parseSpongeWrapper(r);
    } else if (key == "Width" && StreamNbt::isIntType(t)) {
      width = static_cast<int32_t>(r.readIntByType(t));
      hasWidth = true;
    } else if (key == "Height" && StreamNbt::isIntType(t)) {
      height = static_cast<int32_t>(r.readIntByType(t));
      hasHeight = true;
    } else if (key == "Length" && StreamNbt::isIntType(t)) {
      length = static_cast<int32_t>(r.readIntByType(t));
      hasLength = true;
    } else if (key == "Offset") {
      readVec3iStream(r, t, offX, offY, offZ);
    } else if (key == "Palette" && t == 10u) {
      hasSchemPalette = true;
      while (true) {
        const uint8_t pt = r.readU8();
        if (pt == 0u) break;
        const std::string_view pk = r.readString();
        if (StreamNbt::isIntType(pt)) {
          const int64_t val = r.readIntByType(pt);
          if (val >= 0) {
            const uint32_t pid = static_cast<uint32_t>(val);
            schemMaxPalId = std::max(schemMaxPalId, pid);
            schemPaletteEntries.emplace_back(pk, pid);
          }
        } else {
          r.skipPayload(pt, 2);
        }
      }
    } else if (key == "BlockData" && t == 7u) {
      const int32_t n = r.readI32();
      if (n < 0 || !r.canRead(static_cast<size_t>(n))) r.fail("invalid BlockData length");
      schemDataPtr = r.ptr + r.pos;
      schemDataSize = static_cast<size_t>(n);
      hasSchemData = true;
      r.skip(schemDataSize);
    } else if (key == "Blocks" && t == 10u) {
      parseSpongeBlocksCompound(r);
    } else if ((key == "BlockEntities" || key == "TileEntities") && t == 9u) {
      parseSignTileEntitiesList(r, schemRawSigns);
    } else if (key == "size") {
      hasNbtSize = readVec3iStream(r, t, nbtSx, nbtSy, nbtSz);
    } else if (key == "author" && t == 8u) {
      out.meta.author = std::string(r.readString());
    } else if (key == "palette" && t == 9u) {
      const uint8_t et = r.readU8();
      const int32_t count = r.readI32();
      if (count < 0) r.fail("negative palette length");
      hasNbtPalette = true;
      nbtPalette.resize(static_cast<size_t>(count), 0);
      for (int32_t i = 0; i < count; ++i) {
        if (et == 10u) {
          nbtPalette[static_cast<size_t>(i)] = internPaletteEntryStream(r, baker, propsScratch);
        } else {
          r.skipPayload(et, 2);
        }
      }
    } else if (key == "palettes" && t == 9u) {
      const uint8_t et = r.readU8();
      const int32_t count = r.readI32();
      if (count < 0) r.fail("negative palettes length");
      for (int32_t pi = 0; pi < count; ++pi) {
        if (pi == 0 && et == 9u) {
          const uint8_t iet = r.readU8();
          const int32_t icount = r.readI32();
          if (icount < 0) r.fail("negative inner palette length");
          hasNbtPalette = true;
          nbtPalette.resize(static_cast<size_t>(icount), 0);
          for (int32_t i = 0; i < icount; ++i) {
            if (iet == 10u) {
              nbtPalette[static_cast<size_t>(i)] = internPaletteEntryStream(r, baker, propsScratch);
            } else {
              r.skipPayload(iet, 3);
            }
          }
        } else {
          r.skipPayload(et, 2);
        }
      }
    } else if (key == "blocks" && t == 9u) {
      const uint8_t et = r.readU8();
      const int32_t count = r.readI32();
      if (count < 0) r.fail("negative blocks length");
      hasNbtBlocks = true;
      nbtBlocks.reserve(static_cast<size_t>(count));
      for (int32_t i = 0; i < count; ++i) {
        if (et != 10u) {
          r.skipPayload(et, 2);
          continue;
        }
        int32_t x = 0, y = 0, z = 0;
        int64_t state = -1;
        bool hasPos = false;
        SchematicSignText nbtSign;
        bool hasSignNbt = false;
        while (true) {
          const uint8_t bt = r.readU8();
          if (bt == 0u) break;
          const std::string_view bk = r.readString();
          if (bk == "pos") {
            hasPos = readVec3iStream(r, bt, x, y, z);
          } else if (bk == "state" && StreamNbt::isIntType(bt)) {
            state = r.readIntByType(bt);
          } else if (bk == "nbt" && bt == 10u) {
            hasSignNbt = parseBlockEntityCompoundForSign(r, nbtSign);
          } else {
            r.skipPayload(bt, 3);
          }
        }
        if (hasPos && state >= 0) {
          nbtBlocks.push_back({x, y, z, state});
          if (hasSignNbt) {
            nbtSign.x = x;
            nbtSign.y = y;
            nbtSign.z = z;
            out.signTexts.push_back(std::move(nbtSign));
          }
        }
      }
    } else {
      r.skipPayload(t, 1);
    }
  }

  if (isLitematic) {
    if (out.regions.empty()) {
      error = "No non-empty regions in .litematic";
      return false;
    }
    return true;
  }

  if (hasWidth && hasHeight && hasLength) {
    if (width <= 0 || height <= 0 || length <= 0) {
      error = "Invalid .schem dimensions";
      return false;
    }
    if (!hasSchemPalette || !hasSchemData) {
      error = "Invalid .schem: missing Palette/BlockData";
      return false;
    }
    std::vector<uint16_t> palette(static_cast<size_t>(schemMaxPalId) + 1u, 0);
    std::string blockName;
    for (const auto& [stateSv, pid] : schemPaletteEntries) {
      parseBlockStateString(stateSv, blockName, propsScratch);
      palette[pid] = baker.internBlockState(blockName, propsScratch);
    }

    SchematicRegionData reg;
    reg.info.name = "Main";
    reg.info.minX = offX;
    reg.info.minY = offY;
    reg.info.minZ = offZ;
    reg.info.maxX = offX + width - 1;
    reg.info.maxY = offY + height - 1;
    reg.info.maxZ = offZ + length - 1;
    reg.info.visible = true;

    size_t bytePos = 0;
    ScratchSectionMap scratch;
    uint64_t schemNonAir = 0;
    for (int32_t y = 0; y < height; ++y) {
      if (cancel && cancel->load(std::memory_order_relaxed)) {
        error = "加载已取消";
        return false;
      }
      if (progress && (y & 7) == 0) {
        const float frac = 0.20f + 0.50f * (static_cast<float>(y) / static_cast<float>(std::max(1, height)));
        progress("解码体素区段", frac, static_cast<uint64_t>(y), static_cast<uint64_t>(height));
      }
      for (int32_t z = 0; z < length; ++z) {
        for (int32_t x = 0; x < width; ++x) {
          if (bytePos >= schemDataSize) break;
          uint32_t palIdx = 0;
          uint32_t shift = 0;
          while (bytePos < schemDataSize) {
            const uint8_t b = schemDataPtr[bytePos++];
            palIdx |= static_cast<uint32_t>(b & 0x7Fu) << shift;
            if ((b & 0x80u) == 0u) break;
            shift += 7u;
            if (shift >= 28u) break;
          }
          if (palIdx < palette.size() && palette[palIdx] != 0) {
            setScratchBlock(scratch, schemNonAir, offX + x, offY + y, offZ + z, palette[palIdx]);
          }
        }
      }
    }
    flushScratchToPacked(scratch, reg);
    ScratchSectionMap{}.swap(scratch);
    reg.info.nonAirBlocks = schemNonAir;

    out.meta.minX = reg.info.minX;
    out.meta.minY = reg.info.minY;
    out.meta.minZ = reg.info.minZ;
    out.meta.maxX = reg.info.maxX;
    out.meta.maxY = reg.info.maxY;
    out.meta.maxZ = reg.info.maxZ;
    out.meta.totalNonAirBlocks = reg.info.nonAirBlocks;
    out.regions.push_back(std::move(reg));
    for (auto& s : schemRawSigns) {
      s.x += offX;
      s.y += offY;
      s.z += offZ;
      out.signTexts.push_back(std::move(s));
    }
    return true;
  }

  if (hasNbtSize && hasNbtPalette && hasNbtBlocks) {
    if (nbtSx <= 0 || nbtSy <= 0 || nbtSz <= 0) {
      error = "Invalid .nbt structure: missing/empty size";
      return false;
    }
    SchematicRegionData reg;
    reg.info.name = "Structure";
    reg.info.minX = 0;
    reg.info.minY = 0;
    reg.info.minZ = 0;
    reg.info.maxX = nbtSx - 1;
    reg.info.maxY = nbtSy - 1;
    reg.info.maxZ = nbtSz - 1;
    reg.info.visible = true;

    ScratchSectionMap scratch;
    uint64_t nbtNonAir = 0;
    for (const auto& b : nbtBlocks) {
      if (b.state >= 0 && static_cast<size_t>(b.state) < nbtPalette.size()) {
        const uint16_t sid = nbtPalette[static_cast<size_t>(b.state)];
        if (sid != 0) setScratchBlock(scratch, nbtNonAir, b.x, b.y, b.z, sid);
      }
    }
    flushScratchToPacked(scratch, reg);
    ScratchSectionMap{}.swap(scratch);
    reg.info.nonAirBlocks = nbtNonAir;
    out.meta.minX = reg.info.minX;
    out.meta.minY = reg.info.minY;
    out.meta.minZ = reg.info.minZ;
    out.meta.maxX = reg.info.maxX;
    out.meta.maxY = reg.info.maxY;
    out.meta.maxZ = reg.info.maxZ;
    out.meta.totalNonAirBlocks = reg.info.nonAirBlocks;
    out.regions.push_back(std::move(reg));
    for (auto& s : schemRawSigns) {
      s.x += offX;
      s.y += offY;
      s.z += offZ;
      out.signTexts.push_back(std::move(s));
    }
    return true;
  }

  error = "Unrecognized schematic NBT schema (expected .litematic, .schem, or .nbt structure)";
  return false;
}

} // namespace

uint16_t SchematicRegionData::getBlock(int32_t wx, int32_t wy, int32_t wz) const {
  if (!info.visible ||
      wx < info.minX || wx > info.maxX ||
      wy < info.minY || wy > info.maxY ||
      wz < info.minZ || wz > info.maxZ) {
    return 0;
  }
  const uint64_t key = packSectionKey(floorDiv16(wx), floorDiv16(wy), floorDiv16(wz));
  auto it = sections.find(key);
  if (it == sections.end()) {
    return 0;
  }
  const int32_t lx = wx & 15;
  const int32_t ly = wy & 15;
  const int32_t lz = wz & 15;
  return it->second.get(static_cast<size_t>((ly << 8) | (lz << 4) | lx));
}

bool loadSchematicFile(const std::filesystem::path& path, ModelBaker& baker,
                       LoadedSchematic& outSchematic, std::string& error,
                       SchematicProgressFn progress, const std::atomic<bool>* cancel) {
  auto t0 = std::chrono::steady_clock::now();
  outSchematic = {};

  if (progress) {
    progress("读取原理图文件", 0.02f, 0, 0);
  }
  if (cancel && cancel->load(std::memory_order_relaxed)) {
    error = "加载已取消";
    return false;
  }

  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs) {
    error = "Failed to open schematic file: " + path.string();
    return false;
  }
  const auto sz = ifs.tellg();
  if (sz <= 0) {
    error = "Empty schematic file";
    return false;
  }
  std::vector<uint8_t> raw(static_cast<size_t>(sz));
  ifs.seekg(0);
  ifs.read(reinterpret_cast<char*>(raw.data()), sz);

  try {
    std::vector<uint8_t> nbtBytes;
    const uint8_t* parsePtr = raw.data();
    size_t parseSize = raw.size();
    if (raw.size() >= 2 && ((raw[0] == 0x1Fu && raw[1] == 0x8Bu) || raw[0] == 0x78u)) {
      if (progress) {
        progress("解压 NBT 数据", 0.08f, 0, 0);
      }
      if (!decompressZlibUnlimited(raw.data(), raw.size(), 47, nbtBytes, error, cancel)) {
        return false;
      }
      raw.clear();
      raw.shrink_to_fit();
      parsePtr = nbtBytes.data();
      parseSize = nbtBytes.size();
    }
    if (cancel && cancel->load(std::memory_order_relaxed)) {
      error = "加载已取消";
      return false;
    }
    StreamNbt reader{parsePtr, parseSize, 0};
    if (!parseSchematicStream(reader, baker, outSchematic, error, progress, cancel)) {
      return false;
    }
  } catch (const std::exception& e) {
    error = std::string("NBT decode error: ") + e.what();
    return false;
  }

  if (outSchematic.meta.name.empty()) {
    auto stemU8 = path.stem().u8string();
    outSchematic.meta.name.assign(reinterpret_cast<const char*>(stemU8.data()), stemU8.size());
  }

  auto t1 = std::chrono::steady_clock::now();
  outSchematic.meta.loadMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
  return true;
}

} // namespace tuff::vkc