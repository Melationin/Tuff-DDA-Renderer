#include "headless_snapshot.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <vulkan/vulkan.h>
#include <vma/vk_mem_alloc.h>

#define GLM_FORCE_RADIANS
#define GLM_FORCE_DEPTH_ZERO_TO_ONE
#include <glm/glm.hpp>
#include <glm/gtc/matrix_transform.hpp>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <vector>

namespace tuff::vkc {
namespace {

struct SnapshotPushConstants {
  int32_t minSecX, minSecY, minSecZ;
  uint32_t dimSecX, dimSecY, dimSecZ;
  uint32_t maxSteps;
  uint32_t flags; // bit 0: sunShadow, bit 1: hasBrickLights, bit 2: volumetricTrans
  uint32_t width;
  uint32_t height;
  uint32_t ssaa; // 1, 2 (2x2), or 4 (4x4)
  uint32_t pad0;
};
static_assert(sizeof(SnapshotPushConstants) == 48, "SnapshotPushConstants must be 48 bytes");

struct PathTracePushConstants {
  int32_t minSecX, minSecY, minSecZ;
  uint32_t dimSecX, dimSecY, dimSecZ;
  uint32_t width;
  uint32_t height;
  uint32_t yOffset;
  uint32_t bandRows;
  uint32_t sampleStart;
  uint32_t sampleCount;
  uint32_t maxBounces;
  uint32_t flags; // bit 0: ortho, bit 1: sliceEnabled
};
static_assert(sizeof(PathTracePushConstants) == 56, "PathTracePushConstants must be 56 bytes");

struct PathTraceResolvePC {
  uint32_t width;
  uint32_t bandRows;
  uint32_t mode;     // 0 = A-Trous denoise, 1 = ACES Filmic resolve
  uint32_t stepSize; // 1, 2, 4
  float invTotalSpp;
  float exposure;
  uint32_t pad0;
  uint32_t pad1;
};
static_assert(sizeof(PathTraceResolvePC) == 32, "PathTraceResolvePC must be 32 bytes");

struct AllocatedBuffer {
  VkBuffer buffer = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
  VmaAllocationInfo info{};
  VkDeviceSize size = 0;
};

struct AllocatedImage {
  VkImage image = VK_NULL_HANDLE;
  VkImageView view = VK_NULL_HANDLE;
  VmaAllocation allocation = VK_NULL_HANDLE;
};

std::string vkResultStr(VkResult r) {
  return "VkResult(" + std::to_string(static_cast<int>(r)) + ")";
}

bool readSpirvWords(const std::filesystem::path& path, std::vector<uint32_t>& outWords, std::string& error) {
  std::ifstream ifs(path, std::ios::binary | std::ios::ate);
  if (!ifs) {
    error = "Failed to open SPIR-V shader: " + path.string();
    return false;
  }
  const std::streamsize sz = ifs.tellg();
  if (sz <= 0 || (sz % 4) != 0) {
    error = "Invalid SPIR-V shader size: " + path.string();
    return false;
  }
  outWords.resize(static_cast<size_t>(sz) / 4);
  ifs.seekg(0, std::ios::beg);
  if (!ifs.read(reinterpret_cast<char*>(outWords.data()), sz)) {
    error = "Failed to read SPIR-V shader: " + path.string();
    return false;
  }
  return true;
}

std::filesystem::path resolveExeDir() {
  wchar_t buf[MAX_PATH]{};
  const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
  if (len == 0 || len >= MAX_PATH) {
    return std::filesystem::current_path();
  }
  return std::filesystem::path(buf).parent_path();
}

std::filesystem::path resolveShaderPathByName(const std::filesystem::path& shaderDir, const char* fileName) {
  std::error_code ec;
  if (!shaderDir.empty()) {
    const auto p = shaderDir / fileName;
    if (std::filesystem::exists(p, ec)) {
      return p;
    }
  }
  const auto exeDir = resolveExeDir();
  for (const auto& cand : {exeDir / "shaders" / fileName,
                            exeDir / fileName,
                            std::filesystem::current_path() / "shaders" / fileName}) {
    if (std::filesystem::exists(cand, ec)) {
      return cand;
    }
  }
  return shaderDir.empty() ? (exeDir / "shaders" / fileName) : (shaderDir / fileName);
}

std::filesystem::path resolveSnapshotShaderPath(const std::filesystem::path& shaderDir) {
  return resolveShaderPathByName(shaderDir, "raymarch_snapshot.comp.spv");
}

void cmdBufferBarrier(VkCommandBuffer cmd,
                      VkBuffer buffer,
                      VkPipelineStageFlags2 srcStage,
                      VkAccessFlags2 srcAccess,
                      VkPipelineStageFlags2 dstStage,
                      VkAccessFlags2 dstAccess,
                      VkDeviceSize size = VK_WHOLE_SIZE) {
  VkBufferMemoryBarrier2 b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2};
  b.srcStageMask = srcStage;
  b.srcAccessMask = srcAccess;
  b.dstStageMask = dstStage;
  b.dstAccessMask = dstAccess;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.buffer = buffer;
  b.offset = 0;
  b.size = size;

  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.bufferMemoryBarrierCount = 1;
  dep.pBufferMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &dep);
}

void cmdImageBarrier(VkCommandBuffer cmd,
                     VkImage image,
                     VkImageLayout oldLayout,
                     VkImageLayout newLayout,
                     VkPipelineStageFlags2 srcStage,
                     VkAccessFlags2 srcAccess,
                     VkPipelineStageFlags2 dstStage,
                     VkAccessFlags2 dstAccess,
                     uint32_t mipLevels,
                     uint32_t layers) {
  VkImageMemoryBarrier2 b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
  b.srcStageMask = srcStage;
  b.srcAccessMask = srcAccess;
  b.dstStageMask = dstStage;
  b.dstAccessMask = dstAccess;
  b.oldLayout = oldLayout;
  b.newLayout = newLayout;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = image;
  b.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
  b.subresourceRange.baseMipLevel = 0;
  b.subresourceRange.levelCount = mipLevels;
  b.subresourceRange.baseArrayLayer = 0;
  b.subresourceRange.layerCount = layers;

  VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
  dep.imageMemoryBarrierCount = 1;
  dep.pImageMemoryBarriers = &b;
  vkCmdPipelineBarrier2(cmd, &dep);
}

void extractFrustumPlanes(const glm::mat4& vp, float outPlanes[6][4]) {
  auto row = [&](int r) -> glm::vec4 {
    return glm::vec4(vp[0][r], vp[1][r], vp[2][r], vp[3][r]);
  };
  const glm::vec4 r0 = row(0);
  const glm::vec4 r1 = row(1);
  const glm::vec4 r2 = row(2);
  const glm::vec4 r3 = row(3);

  const glm::vec4 raw[6] = {
      r3 + r0,
      r3 - r0,
      r3 + r1,
      r3 - r1,
      r2,
      r3 - r2,
  };

  for (int i = 0; i < 6; ++i) {
    const float len = glm::length(glm::vec3(raw[i]));
    const glm::vec4 n = (len > 1e-8f) ? (raw[i] / len) : raw[i];
    outPlanes[i][0] = n.x;
    outPlanes[i][1] = n.y;
    outPlanes[i][2] = n.z;
    outPlanes[i][3] = n.w;
  }
}

void computeSkyAndFogColors(float timeOfDay,
                            glm::vec3& outSunDir,
                            glm::vec3& outHorizonFog,
                            glm::vec3& outZenith) {
  constexpr float kTwoPi = 6.2831853071795864769f;
  const float angle = timeOfDay * kTwoPi;
  outSunDir = glm::normalize(glm::vec3(std::cos(angle), std::sin(angle), -0.25f));

  const float sunY = outSunDir.y;
  const float dayFactor = std::clamp((sunY + 0.10f) / 0.32f, 0.0f, 1.0f);
  const float twilight = std::clamp(1.0f - std::abs(sunY) / 0.22f, 0.0f, 1.0f);

  const glm::vec3 dayZenith(0.47f, 0.66f, 1.00f);
  const glm::vec3 nightZenith(0.015f, 0.022f, 0.060f);
  const glm::vec3 dayHorizon(0.75f, 0.85f, 1.00f);
  const glm::vec3 nightHorizon(0.030f, 0.042f, 0.090f);
  const glm::vec3 sunsetHorizon(0.96f, 0.48f, 0.24f);

  outZenith = glm::mix(nightZenith, dayZenith, dayFactor);
  outHorizonFog = glm::mix(nightHorizon, dayHorizon, dayFactor);
  outHorizonFog = glm::mix(outHorizonFog, sunsetHorizon, twilight * twilight * 0.55f);
}

struct HeadlessCtx {
  VkInstance instance = VK_NULL_HANDLE;
  VkPhysicalDevice physicalDevice = VK_NULL_HANDLE;
  VkDevice device = VK_NULL_HANDLE;
  VkQueue queue = VK_NULL_HANDLE;
  uint32_t queueFamily = 0;
  float timestampPeriodNs = 1.0f;
  VmaAllocator allocator = VK_NULL_HANDLE;

  VkCommandPool cmdPool = VK_NULL_HANDLE;
  VkCommandBuffer cmd = VK_NULL_HANDLE;
  VkFence fence = VK_NULL_HANDLE;
  VkQueryPool queryPool = VK_NULL_HANDLE;

  AllocatedImage blockTexImage;
  VkSampler blockTexSampler = VK_NULL_HANDLE;
  AllocatedImage lightmapImage;
  VkSampler lightmapSampler = VK_NULL_HANDLE;

  AllocatedBuffer blockInfoBuffer;
  AllocatedBuffer raymarchBoxBuffer;
  AllocatedBuffer raymarchGridBuffer;
  AllocatedBuffer raymarchMaskBuffer;
  AllocatedBuffer raymarchVoxelBuffer;
  AllocatedBuffer raymarchLightBuffer;
  AllocatedBuffer uniformBuffer;
  AllocatedBuffer outPixelBuffer;
  AllocatedBuffer readbackBuffer;

  // Path tracer band buffers & pipelines (allocated only when cfg.pathTrace == true)
  AllocatedBuffer ptDiffA;
  AllocatedBuffer ptDiffB;
  AllocatedBuffer ptSpecEmiss;
  AllocatedBuffer ptSpecB;
  AllocatedBuffer ptGbufAlbedo;
  AllocatedBuffer ptGbufNormDepth;

  VkDescriptorSetLayout setLayout = VK_NULL_HANDLE;
  VkPipelineLayout pipelineLayout = VK_NULL_HANDLE;
  VkPipeline pipeline = VK_NULL_HANDLE;
  VkDescriptorPool descPool = VK_NULL_HANDLE;
  VkDescriptorSet descSet = VK_NULL_HANDLE;

  VkDescriptorSetLayout ptResolveSetLayout = VK_NULL_HANDLE;
  VkPipelineLayout ptResolvePipelineLayout = VK_NULL_HANDLE;
  VkPipeline ptResolvePipeline = VK_NULL_HANDLE;
  VkDescriptorSet ptResolveSetA2B = VK_NULL_HANDLE;
  VkDescriptorSet ptResolveSetB2A = VK_NULL_HANDLE;
  VkDescriptorSet ptResolveSpecA2B = VK_NULL_HANDLE;
  VkDescriptorSet ptResolveSpecB2A = VK_NULL_HANDLE;

  ~HeadlessCtx() {
    if (device != VK_NULL_HANDLE) {
      vkDeviceWaitIdle(device);
    }
    auto destroyBuf = [&](AllocatedBuffer& b) {
      if (b.buffer != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
        vmaDestroyBuffer(allocator, b.buffer, b.allocation);
      }
      b = {};
    };
    auto destroyImg = [&](AllocatedImage& img) {
      if (img.view != VK_NULL_HANDLE && device != VK_NULL_HANDLE) {
        vkDestroyImageView(device, img.view, nullptr);
      }
      if (img.image != VK_NULL_HANDLE && allocator != VK_NULL_HANDLE) {
        vmaDestroyImage(allocator, img.image, img.allocation);
      }
      img = {};
    };

    if (device != VK_NULL_HANDLE) {
      if (descPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(device, descPool, nullptr);
      if (ptResolvePipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, ptResolvePipeline, nullptr);
      if (ptResolvePipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, ptResolvePipelineLayout, nullptr);
      if (ptResolveSetLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, ptResolveSetLayout, nullptr);
      if (pipeline != VK_NULL_HANDLE) vkDestroyPipeline(device, pipeline, nullptr);
      if (pipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(device, pipelineLayout, nullptr);
      if (setLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(device, setLayout, nullptr);
      if (blockTexSampler != VK_NULL_HANDLE) vkDestroySampler(device, blockTexSampler, nullptr);
      if (lightmapSampler != VK_NULL_HANDLE) vkDestroySampler(device, lightmapSampler, nullptr);
      if (queryPool != VK_NULL_HANDLE) vkDestroyQueryPool(device, queryPool, nullptr);
      if (fence != VK_NULL_HANDLE) vkDestroyFence(device, fence, nullptr);
      if (cmdPool != VK_NULL_HANDLE) vkDestroyCommandPool(device, cmdPool, nullptr);
    }

    destroyImg(blockTexImage);
    destroyImg(lightmapImage);
    destroyBuf(ptGbufNormDepth);
    destroyBuf(ptGbufAlbedo);
    destroyBuf(ptSpecB);
    destroyBuf(ptSpecEmiss);
    destroyBuf(ptDiffB);
    destroyBuf(ptDiffA);
    destroyBuf(readbackBuffer);
    destroyBuf(outPixelBuffer);
    destroyBuf(uniformBuffer);
    destroyBuf(raymarchLightBuffer);
    destroyBuf(raymarchVoxelBuffer);
    destroyBuf(raymarchMaskBuffer);
    destroyBuf(raymarchGridBuffer);
    destroyBuf(raymarchBoxBuffer);
    destroyBuf(blockInfoBuffer);

    if (allocator != VK_NULL_HANDLE) {
      vmaDestroyAllocator(allocator);
    }
    if (device != VK_NULL_HANDLE) {
      vkDestroyDevice(device, nullptr);
    }
    if (instance != VK_NULL_HANDLE) {
      vkDestroyInstance(instance, nullptr);
    }
  }

  bool createBuffer(VkDeviceSize size,
                    VkBufferUsageFlags usage,
                    VmaMemoryUsage memUsage,
                    VmaAllocationCreateFlags flags,
                    AllocatedBuffer& out,
                    std::string& error) {
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bci.size = size;
    bci.usage = usage;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;

    VmaAllocationCreateInfo aci{};
    aci.usage = memUsage;
    aci.flags = flags;

    const VkResult res = vmaCreateBuffer(allocator, &bci, &aci, &out.buffer, &out.allocation, &out.info);
    if (res != VK_SUCCESS) {
      error = "vmaCreateBuffer failed (" + std::to_string(size) + " bytes): " + vkResultStr(res);
      return false;
    }
    out.size = size;
    return true;
  }

  bool beginCmd(std::string& error) {
    VkResult res = vkResetCommandPool(device, cmdPool, 0);
    if (res != VK_SUCCESS) {
      error = "vkResetCommandPool failed: " + vkResultStr(res);
      return false;
    }
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    res = vkBeginCommandBuffer(cmd, &bi);
    if (res != VK_SUCCESS) {
      error = "vkBeginCommandBuffer failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool submitAndWait(std::string& error) {
    VkResult res = vkEndCommandBuffer(cmd);
    if (res != VK_SUCCESS) {
      error = "vkEndCommandBuffer failed: " + vkResultStr(res);
      return false;
    }
    res = vkResetFences(device, 1, &fence);
    if (res != VK_SUCCESS) {
      error = "vkResetFences failed: " + vkResultStr(res);
      return false;
    }
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    si.commandBufferCount = 1;
    si.pCommandBuffers = &cmd;
    res = vkQueueSubmit(queue, 1, &si, fence);
    if (res != VK_SUCCESS) {
      error = "vkQueueSubmit failed: " + vkResultStr(res);
      return false;
    }
    res = vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX);
    if (res != VK_SUCCESS) {
      error = "vkWaitForFences failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool uploadStorageBuffer(const void* data, VkDeviceSize byteSize, AllocatedBuffer& outBuf, std::string& error) {
    const VkDeviceSize allocBytes = std::max<VkDeviceSize>(byteSize, 64ull);
    if (!createBuffer(allocBytes,
                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                      VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, outBuf, error)) {
      return false;
    }
    constexpr VkDeviceSize kMaxChunkBytes = 64ull * 1024ull * 1024ull;
    const VkDeviceSize stageBytes = std::min<VkDeviceSize>(allocBytes, kMaxChunkBytes);
    AllocatedBuffer staging{};
    if (!createBuffer(stageBytes,
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VMA_MEMORY_USAGE_AUTO,
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                      staging, error)) {
      return false;
    }

    const uint8_t* srcBytes = static_cast<const uint8_t*>(data);
    bool ok = true;
    for (VkDeviceSize offset = 0; offset < allocBytes; offset += stageBytes) {
      const VkDeviceSize chunkBytes = std::min<VkDeviceSize>(stageBytes, allocBytes - offset);
      if (srcBytes != nullptr && offset < byteSize) {
        const VkDeviceSize copyLen = std::min<VkDeviceSize>(chunkBytes, byteSize - offset);
        std::memcpy(staging.info.pMappedData, srcBytes + offset, static_cast<size_t>(copyLen));
        if (copyLen < chunkBytes) {
          std::memset(static_cast<uint8_t*>(staging.info.pMappedData) + copyLen, 0,
                      static_cast<size_t>(chunkBytes - copyLen));
        }
      } else {
        std::memset(staging.info.pMappedData, 0, static_cast<size_t>(chunkBytes));
      }
      vmaFlushAllocation(allocator, staging.allocation, 0, chunkBytes);

      if (!beginCmd(error)) {
        ok = false;
        break;
      }
      const VkBufferCopy cpy{0, offset, chunkBytes};
      vkCmdCopyBuffer(cmd, staging.buffer, outBuf.buffer, 1, &cpy);
      if (offset + chunkBytes >= allocBytes) {
        cmdBufferBarrier(cmd, outBuf.buffer,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
      }
      if (!submitAndWait(error)) {
        ok = false;
        break;
      }
    }
    vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
    return ok;
  }

  bool initComputeDevice(std::string& outGpuName, std::string& error) {
    VkApplicationInfo appInfo{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    appInfo.pApplicationName = "TuffMC Headless Snapshot";
    appInfo.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.pEngineName = "TuffVK";
    appInfo.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    appInfo.apiVersion = VK_API_VERSION_1_3;

    std::vector<const char*> layers;
    bool wantValidation = false;
#if !defined(NDEBUG)
    wantValidation = true;
#endif
    {
      char envBuf[8]{};
      const DWORD envLen = GetEnvironmentVariableA("TUFF_VK_VALIDATION", envBuf, static_cast<DWORD>(sizeof(envBuf)));
      if (envLen == 1 && envBuf[0] == '1') {
        wantValidation = true;
      }
    }
    if (wantValidation) {
      uint32_t layerCount = 0;
      vkEnumerateInstanceLayerProperties(&layerCount, nullptr);
      std::vector<VkLayerProperties> avail(layerCount);
      vkEnumerateInstanceLayerProperties(&layerCount, avail.data());
      for (const auto& lp : avail) {
        if (std::strcmp(lp.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
          layers.push_back("VK_LAYER_KHRONOS_validation");
          break;
        }
      }
    }

    VkInstanceCreateInfo ici{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ici.pApplicationInfo = &appInfo;
    ici.enabledExtensionCount = 0;
    ici.ppEnabledExtensionNames = nullptr;
    ici.enabledLayerCount = static_cast<uint32_t>(layers.size());
    ici.ppEnabledLayerNames = layers.empty() ? nullptr : layers.data();

    VkResult res = vkCreateInstance(&ici, nullptr, &instance);
    if (res != VK_SUCCESS) {
      error = "vkCreateInstance(headless) failed: " + vkResultStr(res);
      return false;
    }

    uint32_t devCount = 0;
    vkEnumeratePhysicalDevices(instance, &devCount, nullptr);
    if (devCount == 0) {
      error = "No Vulkan physical devices found.";
      return false;
    }
    std::vector<VkPhysicalDevice> devices(devCount);
    vkEnumeratePhysicalDevices(instance, &devCount, devices.data());

    struct Candidate {
      VkPhysicalDevice pd = VK_NULL_HANDLE;
      uint32_t qFamily = 0;
      int64_t score = -1;
      bool hasAniso = false;
      float maxAniso = 1.0f;
      VkPhysicalDeviceProperties props{};
    } best{};

    for (VkPhysicalDevice pd : devices) {
      VkPhysicalDeviceProperties props{};
      vkGetPhysicalDeviceProperties(pd, &props);
      if (props.apiVersion < VK_API_VERSION_1_3) {
        continue;
      }

      VkPhysicalDeviceVulkan13Features f13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
      VkPhysicalDeviceFeatures2 f2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
      f2.pNext = &f13;
      vkGetPhysicalDeviceFeatures2(pd, &f2);
      if (!f13.synchronization2) {
        continue;
      }

      uint32_t qfCount = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, nullptr);
      std::vector<VkQueueFamilyProperties> qfs(qfCount);
      vkGetPhysicalDeviceQueueFamilyProperties(pd, &qfCount, qfs.data());

      bool foundQueue = false;
      uint32_t chosenQf = 0;
      for (uint32_t i = 0; i < qfCount; ++i) {
        if ((qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) != 0 && qfs[i].timestampValidBits > 0) {
          chosenQf = i;
          foundQueue = true;
          break;
        }
      }
      if (!foundQueue) {
        continue;
      }

      VkPhysicalDeviceMemoryProperties memProps{};
      vkGetPhysicalDeviceMemoryProperties(pd, &memProps);
      uint64_t vramBytes = 0;
      for (uint32_t h = 0; h < memProps.memoryHeapCount; ++h) {
        if ((memProps.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
          vramBytes += memProps.memoryHeaps[h].size;
        }
      }

      int64_t score = static_cast<int64_t>(vramBytes >> 20);
      if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) {
        score += 1'000'000;
      } else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) {
        score += 10'000;
      }

      if (score > best.score) {
        best.pd = pd;
        best.qFamily = chosenQf;
        best.score = score;
        best.hasAniso = (f2.features.samplerAnisotropy == VK_TRUE);
        best.maxAniso = best.hasAniso ? std::min(16.0f, props.limits.maxSamplerAnisotropy) : 1.0f;
        best.props = props;
      }
    }

    if (best.pd == VK_NULL_HANDLE) {
      error = "No Vulkan 1.3 compute-capable physical device found.";
      return false;
    }

    physicalDevice = best.pd;
    queueFamily = best.qFamily;
    timestampPeriodNs = best.props.limits.timestampPeriod;
    outGpuName = best.props.deviceName;

    VkPhysicalDeviceVulkan13Features enable13{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES};
    enable13.synchronization2 = VK_TRUE;

    VkPhysicalDeviceFeatures enable10{};
    enable10.samplerAnisotropy = best.hasAniso ? VK_TRUE : VK_FALSE;

    VkPhysicalDeviceFeatures2 featChain{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    featChain.features = enable10;
    featChain.pNext = &enable13;

    const float queuePrio = 1.0f;
    VkDeviceQueueCreateInfo qci{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
    qci.queueFamilyIndex = queueFamily;
    qci.queueCount = 1;
    qci.pQueuePriorities = &queuePrio;

    VkDeviceCreateInfo dci{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
    dci.pNext = &featChain;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;

    res = vkCreateDevice(physicalDevice, &dci, nullptr, &device);
    if (res != VK_SUCCESS) {
      error = "vkCreateDevice(headless) failed: " + vkResultStr(res);
      return false;
    }
    vkGetDeviceQueue(device, queueFamily, 0, &queue);

    VmaAllocatorCreateInfo vmaCi{};
    vmaCi.vulkanApiVersion = VK_API_VERSION_1_3;
    vmaCi.physicalDevice = physicalDevice;
    vmaCi.device = device;
    vmaCi.instance = instance;
    res = vmaCreateAllocator(&vmaCi, &allocator);
    if (res != VK_SUCCESS) {
      error = "vmaCreateAllocator(headless) failed: " + vkResultStr(res);
      return false;
    }

    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    cpci.queueFamilyIndex = queueFamily;
    cpci.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    res = vkCreateCommandPool(device, &cpci, nullptr, &cmdPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateCommandPool failed: " + vkResultStr(res);
      return false;
    }

    VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    cbai.commandPool = cmdPool;
    cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai.commandBufferCount = 1;
    res = vkAllocateCommandBuffers(device, &cbai, &cmd);
    if (res != VK_SUCCESS) {
      error = "vkAllocateCommandBuffers failed: " + vkResultStr(res);
      return false;
    }

    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    res = vkCreateFence(device, &fci, nullptr, &fence);
    if (res != VK_SUCCESS) {
      error = "vkCreateFence failed: " + vkResultStr(res);
      return false;
    }

    VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qpci.queryType = VK_QUERY_TYPE_TIMESTAMP;
    qpci.queryCount = 2;
    res = vkCreateQueryPool(device, &qpci, nullptr, &queryPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateQueryPool failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool uploadTextures(const AssetPack& assets,
                      const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
                      std::string& error) {
    const auto& atlas = assets.blockTextures;
    const uint32_t texW = std::max(1u, atlas.width);
    const uint32_t texH = std::max(1u, atlas.height);
    const uint32_t mipLevels = std::max(1u, std::min<uint32_t>(atlas.mipLevels, static_cast<uint32_t>(atlas.mips.size())));
    const uint32_t layerCount = std::max(1u, atlas.layerCount);

    VkImageCreateInfo ici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R8G8B8A8_UNORM;
    ici.extent = {texW, texH, 1};
    ici.mipLevels = mipLevels;
    ici.arrayLayers = layerCount;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    ici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

    VmaAllocationCreateInfo iaci{};
    iaci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkResult res = vmaCreateImage(allocator, &ici, &iaci, &blockTexImage.image, &blockTexImage.allocation, nullptr);
    if (res != VK_SUCCESS) {
      error = "vmaCreateImage(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkImageViewCreateInfo ivci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    ivci.image = blockTexImage.image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    ivci.format = VK_FORMAT_R8G8B8A8_UNORM;
    ivci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    ivci.subresourceRange.baseMipLevel = 0;
    ivci.subresourceRange.levelCount = mipLevels;
    ivci.subresourceRange.baseArrayLayer = 0;
    ivci.subresourceRange.layerCount = layerCount;
    res = vkCreateImageView(device, &ivci, nullptr, &blockTexImage.view);
    if (res != VK_SUCCESS) {
      error = "vkCreateImageView(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkImageCreateInfo lici{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    lici.imageType = VK_IMAGE_TYPE_2D;
    lici.format = VK_FORMAT_R8G8B8A8_UNORM;
    lici.extent = {16, 16, 1};
    lici.mipLevels = 1;
    lici.arrayLayers = 1;
    lici.samples = VK_SAMPLE_COUNT_1_BIT;
    lici.tiling = VK_IMAGE_TILING_OPTIMAL;
    lici.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    lici.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    res = vmaCreateImage(allocator, &lici, &iaci, &lightmapImage.image, &lightmapImage.allocation, nullptr);
    if (res != VK_SUCCESS) {
      error = "vmaCreateImage(lightmap) failed: " + vkResultStr(res);
      return false;
    }

    VkImageViewCreateInfo livci{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
    livci.image = lightmapImage.image;
    livci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    livci.format = VK_FORMAT_R8G8B8A8_UNORM;
    livci.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    livci.subresourceRange.levelCount = 1;
    livci.subresourceRange.layerCount = 1;
    res = vkCreateImageView(device, &livci, nullptr, &lightmapImage.view);
    if (res != VK_SUCCESS) {
      error = "vkCreateImageView(lightmap) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<VkDeviceSize> mipOffsets(mipLevels, 0);
    VkDeviceSize totalAtlasBytes = 0;
    for (uint32_t m = 0; m < mipLevels; ++m) {
      mipOffsets[m] = totalAtlasBytes;
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      totalAtlasBytes += VkDeviceSize(mw) * mh * 4u * layerCount;
    }
    const VkDeviceSize lmBytes = VkDeviceSize(16u * 16u * 4u);

    AllocatedBuffer staging{};
    if (!createBuffer(totalAtlasBytes + lmBytes,
                      VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      VMA_MEMORY_USAGE_AUTO,
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                      staging, error)) {
      return false;
    }

    uint8_t* mapped = static_cast<uint8_t*>(staging.info.pMappedData);
    for (uint32_t m = 0; m < mipLevels; ++m) {
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      const size_t expectedBytes = size_t(mw) * mh * 4u * layerCount;
      if (m < atlas.mips.size() && atlas.mips[m].size() >= expectedBytes) {
        std::memcpy(mapped + mipOffsets[m], atlas.mips[m].data(), expectedBytes);
      } else {
        std::memset(mapped + mipOffsets[m], 0xFF, expectedBytes);
      }
    }
    std::memcpy(mapped + totalAtlasBytes, lightmapRgba.data(), static_cast<size_t>(lmBytes));
    vmaFlushAllocation(allocator, staging.allocation, 0, totalAtlasBytes + lmBytes);

    if (!beginCmd(error)) {
      vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
      return false;
    }

    cmdImageBarrier(cmd, blockTexImage.image,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    mipLevels, layerCount);

    std::vector<VkBufferImageCopy> regions(mipLevels);
    for (uint32_t m = 0; m < mipLevels; ++m) {
      const uint32_t mw = std::max(1u, texW >> m);
      const uint32_t mh = std::max(1u, texH >> m);
      regions[m].bufferOffset = mipOffsets[m];
      regions[m].imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
      regions[m].imageSubresource.mipLevel = m;
      regions[m].imageSubresource.baseArrayLayer = 0;
      regions[m].imageSubresource.layerCount = layerCount;
      regions[m].imageOffset = {0, 0, 0};
      regions[m].imageExtent = {mw, mh, 1};
    }
    vkCmdCopyBufferToImage(cmd, staging.buffer, blockTexImage.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, mipLevels, regions.data());

    cmdImageBarrier(cmd, blockTexImage.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    mipLevels, layerCount);

    cmdImageBarrier(cmd, lightmapImage.image,
                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    1, 1);

    VkBufferImageCopy lmCopy{};
    lmCopy.bufferOffset = totalAtlasBytes;
    lmCopy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    lmCopy.imageSubresource.layerCount = 1;
    lmCopy.imageExtent = {16, 16, 1};
    vkCmdCopyBufferToImage(cmd, staging.buffer, lightmapImage.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &lmCopy);

    cmdImageBarrier(cmd, lightmapImage.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                    1, 1);

    const bool ok = submitAndWait(error);
    vmaDestroyBuffer(allocator, staging.buffer, staging.allocation);
    if (!ok) {
      return false;
    }

    VkPhysicalDeviceProperties devProps{};
    vkGetPhysicalDeviceProperties(physicalDevice, &devProps);
    VkPhysicalDeviceFeatures2 availFeat{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    vkGetPhysicalDeviceFeatures2(physicalDevice, &availFeat);

    VkSamplerCreateInfo sci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    sci.magFilter = VK_FILTER_NEAREST;
    sci.minFilter = VK_FILTER_LINEAR;
    sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_LINEAR;
    sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    sci.anisotropyEnable = availFeat.features.samplerAnisotropy;
    sci.maxAnisotropy = availFeat.features.samplerAnisotropy ? std::min(16.0f, devProps.limits.maxSamplerAnisotropy) : 1.0f;
    sci.minLod = 0.0f;
    sci.maxLod = static_cast<float>(mipLevels - 1);
    res = vkCreateSampler(device, &sci, nullptr, &blockTexSampler);
    if (res != VK_SUCCESS) {
      error = "vkCreateSampler(blockTextures) failed: " + vkResultStr(res);
      return false;
    }

    VkSamplerCreateInfo lsci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    lsci.magFilter = VK_FILTER_LINEAR;
    lsci.minFilter = VK_FILTER_LINEAR;
    lsci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    lsci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lsci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    lsci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    res = vkCreateSampler(device, &lsci, nullptr, &lightmapSampler);
    if (res != VK_SUCCESS) {
      error = "vkCreateSampler(lightmap) failed: " + vkResultStr(res);
      return false;
    }
    return true;
  }

  bool createComputePipeline(const std::filesystem::path& shaderDir, std::string& error) {
    const VkDescriptorSetLayoutBinding bindings[10] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 10;
    dslci.pBindings = bindings;
    VkResult res = vkCreateDescriptorSetLayout(device, &dslci, nullptr, &setLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange pcr{};
    pcr.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    pcr.offset = 0;
    pcr.size = sizeof(SnapshotPushConstants);

    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    res = vkCreatePipelineLayout(device, &plci, nullptr, &pipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout failed: " + vkResultStr(res);
      return false;
    }

    const std::filesystem::path spvPath = resolveSnapshotShaderPath(shaderDir);
    std::vector<uint32_t> code;
    if (!readSpirvWords(spvPath, code, error)) {
      return false;
    }

    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = code.size() * sizeof(uint32_t);
    smci.pCode = code.data();
    VkShaderModule mod = VK_NULL_HANDLE;
    res = vkCreateShaderModule(device, &smci, nullptr, &mod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule failed: " + vkResultStr(res);
      return false;
    }

    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = mod;
    cpci.stage.pName = "main";
    cpci.layout = pipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline);
    vkDestroyShaderModule(device, mod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 7},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 1;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = poolSizes;
    res = vkCreateDescriptorPool(device, &dpci, nullptr, &descPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorPool failed: " + vkResultStr(res);
      return false;
    }

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool;
    dsai.descriptorSetCount = 1;
    dsai.pSetLayouts = &setLayout;
    res = vkAllocateDescriptorSets(device, &dsai, &descSet);
    if (res != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo gridInfo{raymarchGridBuffer.buffer, 0, raymarchGridBuffer.size};
    const VkDescriptorBufferInfo maskInfo{raymarchMaskBuffer.buffer, 0, raymarchMaskBuffer.size};
    const VkDescriptorBufferInfo voxelInfo{raymarchVoxelBuffer.buffer, 0, raymarchVoxelBuffer.size};
    const VkDescriptorBufferInfo blockInfo{blockInfoBuffer.buffer, 0, blockInfoBuffer.size};
    const VkDescriptorBufferInfo boxInfo{raymarchBoxBuffer.buffer, 0, raymarchBoxBuffer.size};
    const VkDescriptorImageInfo texInfo{blockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo lightInfo{raymarchLightBuffer.buffer, 0, raymarchLightBuffer.size};
    const VkDescriptorBufferInfo outInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};

    const VkWriteDescriptorSet writes[10] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &gridInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &maskInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &voxelInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &blockInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &boxInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 6, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &texInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 7, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lmInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 8, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lightInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},
    };
    vkUpdateDescriptorSets(device, 10, writes, 0, nullptr);
    return true;
  }

  bool createPathTracePipelines(const std::filesystem::path& shaderDir, std::string& error) {
    // 1. Path tracer compute pipeline (13 bindings)
    const VkDescriptorSetLayoutBinding ptBindings[13] = {
        {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {6, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {7, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {8, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {9, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {10, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {11, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {12, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    dslci.bindingCount = 13;
    dslci.pBindings = ptBindings;
    VkResult res = vkCreateDescriptorSetLayout(device, &dslci, nullptr, &setLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout(PT) failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PathTracePushConstants)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    plci.setLayoutCount = 1;
    plci.pSetLayouts = &setLayout;
    plci.pushConstantRangeCount = 1;
    plci.pPushConstantRanges = &pcr;
    res = vkCreatePipelineLayout(device, &plci, nullptr, &pipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout(PT) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<uint32_t> ptCode;
    if (!readSpirvWords(resolveShaderPathByName(shaderDir, "pathtrace_snapshot.comp.spv"), ptCode, error)) {
      return false;
    }
    VkShaderModuleCreateInfo smci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    smci.codeSize = ptCode.size() * sizeof(uint32_t);
    smci.pCode = ptCode.data();
    VkShaderModule ptMod = VK_NULL_HANDLE;
    res = vkCreateShaderModule(device, &smci, nullptr, &ptMod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule(PT) failed: " + vkResultStr(res);
      return false;
    }
    VkComputePipelineCreateInfo cpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    cpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci.stage.module = ptMod;
    cpci.stage.pName = "main";
    cpci.layout = pipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, nullptr, &pipeline);
    vkDestroyShaderModule(device, ptMod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines(PT) failed: " + vkResultStr(res);
      return false;
    }

    // 2. Denoise + ACES Filmic resolve pipeline (6 storage buffer bindings)
    const VkDescriptorSetLayoutBinding resBindings[6] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {2, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {3, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {4, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {5, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    };
    VkDescriptorSetLayoutCreateInfo rdsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    rdsl.bindingCount = 6;
    rdsl.pBindings = resBindings;
    res = vkCreateDescriptorSetLayout(device, &rdsl, nullptr, &ptResolveSetLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorSetLayout(PTResolve) failed: " + vkResultStr(res);
      return false;
    }

    VkPushConstantRange rpcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PathTraceResolvePC)};
    VkPipelineLayoutCreateInfo rplci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
    rplci.setLayoutCount = 1;
    rplci.pSetLayouts = &ptResolveSetLayout;
    rplci.pushConstantRangeCount = 1;
    rplci.pPushConstantRanges = &rpcr;
    res = vkCreatePipelineLayout(device, &rplci, nullptr, &ptResolvePipelineLayout);
    if (res != VK_SUCCESS) {
      error = "vkCreatePipelineLayout(PTResolve) failed: " + vkResultStr(res);
      return false;
    }

    std::vector<uint32_t> resCode;
    if (!readSpirvWords(resolveShaderPathByName(shaderDir, "pathtrace_resolve.comp.spv"), resCode, error)) {
      return false;
    }
    VkShaderModuleCreateInfo rsmci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    rsmci.codeSize = resCode.size() * sizeof(uint32_t);
    rsmci.pCode = resCode.data();
    VkShaderModule rMod = VK_NULL_HANDLE;
    res = vkCreateShaderModule(device, &rsmci, nullptr, &rMod);
    if (res != VK_SUCCESS) {
      error = "vkCreateShaderModule(PTResolve) failed: " + vkResultStr(res);
      return false;
    }
    VkComputePipelineCreateInfo rcpci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    rcpci.stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    rcpci.stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    rcpci.stage.module = rMod;
    rcpci.stage.pName = "main";
    rcpci.layout = ptResolvePipelineLayout;
    res = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &rcpci, nullptr, &ptResolvePipeline);
    vkDestroyShaderModule(device, rMod, nullptr);
    if (res != VK_SUCCESS) {
      error = "vkCreateComputePipelines(PTResolve) failed: " + vkResultStr(res);
      return false;
    }

    // 3. Descriptor pool & sets (1 PT set + 4 Resolve ping-pong sets: Diff A<->B, Spec A<->B)
    const VkDescriptorPoolSize poolSizes[3] = {
        {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 34},
        {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 2},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
    dpci.maxSets = 5;
    dpci.poolSizeCount = 3;
    dpci.pPoolSizes = poolSizes;
    res = vkCreateDescriptorPool(device, &dpci, nullptr, &descPool);
    if (res != VK_SUCCESS) {
      error = "vkCreateDescriptorPool(PT) failed: " + vkResultStr(res);
      return false;
    }

    const VkDescriptorSetLayout layouts[5] = {
        setLayout, ptResolveSetLayout, ptResolveSetLayout, ptResolveSetLayout, ptResolveSetLayout};
    VkDescriptorSet sets[5]{};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
    dsai.descriptorPool = descPool;
    dsai.descriptorSetCount = 5;
    dsai.pSetLayouts = layouts;
    res = vkAllocateDescriptorSets(device, &dsai, sets);
    if (res != VK_SUCCESS) {
      error = "vkAllocateDescriptorSets(PT) failed: " + vkResultStr(res);
      return false;
    }
    descSet = sets[0];
    ptResolveSetA2B = sets[1];
    ptResolveSetB2A = sets[2];
    ptResolveSpecA2B = sets[3];
    ptResolveSpecB2A = sets[4];

    const VkDescriptorBufferInfo uboInfo{uniformBuffer.buffer, 0, uniformBuffer.size};
    const VkDescriptorBufferInfo gridInfo{raymarchGridBuffer.buffer, 0, raymarchGridBuffer.size};
    const VkDescriptorBufferInfo maskInfo{raymarchMaskBuffer.buffer, 0, raymarchMaskBuffer.size};
    const VkDescriptorBufferInfo voxelInfo{raymarchVoxelBuffer.buffer, 0, raymarchVoxelBuffer.size};
    const VkDescriptorBufferInfo blockInfo{blockInfoBuffer.buffer, 0, blockInfoBuffer.size};
    const VkDescriptorBufferInfo boxInfo{raymarchBoxBuffer.buffer, 0, raymarchBoxBuffer.size};
    const VkDescriptorImageInfo texInfo{blockTexSampler, blockTexImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorImageInfo lmInfo{lightmapSampler, lightmapImage.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    const VkDescriptorBufferInfo lightInfo{raymarchLightBuffer.buffer, 0, raymarchLightBuffer.size};
    const VkDescriptorBufferInfo diffAInfo{ptDiffA.buffer, 0, ptDiffA.size};
    const VkDescriptorBufferInfo diffBInfo{ptDiffB.buffer, 0, ptDiffB.size};
    const VkDescriptorBufferInfo specAInfo{ptSpecEmiss.buffer, 0, ptSpecEmiss.size};
    const VkDescriptorBufferInfo specBInfo{ptSpecB.buffer, 0, ptSpecB.size};
    const VkDescriptorBufferInfo albInfo{ptGbufAlbedo.buffer, 0, ptGbufAlbedo.size};
    const VkDescriptorBufferInfo ndInfo{ptGbufNormDepth.buffer, 0, ptGbufNormDepth.size};
    const VkDescriptorBufferInfo outInfo{outPixelBuffer.buffer, 0, outPixelBuffer.size};

    const VkWriteDescriptorSet writes[37] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 0, 0, 1, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, nullptr, &uboInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &gridInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &maskInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &voxelInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &blockInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &boxInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 6, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &texInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 7, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &lmInfo, nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 8, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &lightInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 9, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 10, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 11, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, descSet, 12, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},

        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffBInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetA2B, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},

        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffBInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &diffAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSetB2A, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},

        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specBInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecA2B, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},

        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specBInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 2, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &specAInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 3, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &albInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 4, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &ndInfo, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, ptResolveSpecB2A, 5, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, nullptr, &outInfo, nullptr},
    };
    vkUpdateDescriptorSets(device, 37, writes, 0, nullptr);
    return true;
  }

  double queryDeviceLocalUsedMB() const {
    if (!allocator || !physicalDevice) {
      return 0.0;
    }
    VkPhysicalDeviceMemoryProperties memProps{};
    vkGetPhysicalDeviceMemoryProperties(physicalDevice, &memProps);
    VmaBudget budgets[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(allocator, budgets);

    double usedBytes = 0.0;
    for (uint32_t i = 0; i < memProps.memoryHeapCount; ++i) {
      if ((memProps.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
        usedBytes += static_cast<double>(budgets[i].statistics.allocationBytes);
      }
    }
    return usedBytes / (1024.0 * 1024.0);
  }
};

} // namespace

bool runHeadlessRaymarchSnapshots(
    const AssetPack& assets,
    RaymarchWorldData& rmWorld,
    const std::array<uint8_t, 16 * 16 * 4>& lightmapRgba,
    const HeadlessSnapshotConfig& cfg,
    const std::vector<SnapshotView>& views,
    HeadlessSnapshotStats& outStats,
    std::string& outError) {
  outStats = {};
  if (views.empty()) {
    outError = "No snapshot views provided.";
    return false;
  }
  if (cfg.width == 0 || cfg.height == 0) {
    outError = "Invalid snapshot dimensions.";
    return false;
  }
  if (rmWorld.dimSecX == 0 || rmWorld.dimSecY == 0 || rmWorld.dimSecZ == 0 || rmWorld.sectionGrid.empty()) {
    outError = "RaymarchWorldData is empty.";
    return false;
  }

  HeadlessCtx ctx;
  if (!ctx.initComputeDevice(outStats.gpuName, outError)) {
    return false;
  }

  const auto uploadStart = std::chrono::steady_clock::now();

  if (!ctx.uploadTextures(assets, lightmapRgba, outError)) {
    return false;
  }

  const bool hasBrickLights = !rmWorld.brickLights.empty();
  if (!ctx.uploadStorageBuffer(assets.blockInfos.data(),
                               VkDeviceSize(assets.blockInfos.size()) * sizeof(BlockRenderInfo),
                               ctx.blockInfoBuffer, outError) ||
      !ctx.uploadStorageBuffer(assets.bakedQuads.data(),
                               VkDeviceSize(assets.bakedQuads.size()) * sizeof(BakedQuadGpu),
                               ctx.raymarchBoxBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.sectionGrid.data(),
                               VkDeviceSize(rmWorld.sectionGrid.size()) * sizeof(int32_t),
                               ctx.raymarchGridBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickMeta.data(),
                               VkDeviceSize(rmWorld.brickMeta.size()) * sizeof(RaymarchBrickMeta),
                               ctx.raymarchMaskBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickVoxels.data(),
                               VkDeviceSize(rmWorld.brickVoxels.size()) * sizeof(uint32_t),
                               ctx.raymarchVoxelBuffer, outError) ||
      !ctx.uploadStorageBuffer(rmWorld.brickLights.empty() ? nullptr : rmWorld.brickLights.data(),
                               VkDeviceSize(rmWorld.brickLights.size()) * sizeof(uint32_t),
                               ctx.raymarchLightBuffer, outError)) {
    return false;
  }
  // Immediately release CPU-side raymarch arrays now that all GPU buffers are resident!
  rmWorld.clearCpuData();

  // Allocate only a single row-band buffer and stream directly to PNG
  uint32_t maxBandRows = 1080u;
  if (cfg.pathTrace) {
    // Keep 6 vec4 HDR band buffers + output <= ~200 MB VRAM even at 8K/16K!
    const VkDeviceSize bytesPerRow = VkDeviceSize(cfg.width) * 100ull;
    const uint32_t capByVram = static_cast<uint32_t>(std::max<VkDeviceSize>(64ull, (200ull * 1024ull * 1024ull) / std::max<VkDeviceSize>(1ull, bytesPerRow)));
    maxBandRows = std::clamp(capByVram, 64u, 540u);
  }
  const uint32_t bandCapacityRows = std::min<uint32_t>(cfg.height, maxBandRows);
  const VkDeviceSize maxBandBytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows) * 4ull;
  if (!ctx.createBuffer(sizeof(FrameUniforms),
                        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                        VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        ctx.uniformBuffer, outError) ||
      !ctx.createBuffer(maxBandBytes,
                        VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                        VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0,
                        ctx.outPixelBuffer, outError) ||
      !ctx.createBuffer(maxBandBytes,
                        VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                        VMA_MEMORY_USAGE_AUTO,
                        VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
                        ctx.readbackBuffer, outError)) {
    return false;
  }

  if (cfg.pathTrace) {
    const VkDeviceSize vec4BandBytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandCapacityRows) * 16ull;
    if (!ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptDiffA, outError) ||
        !ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptDiffB, outError) ||
        !ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptSpecEmiss, outError) ||
        !ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptSpecB, outError) ||
        !ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptGbufAlbedo, outError) ||
        !ctx.createBuffer(vec4BandBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE, 0, ctx.ptGbufNormDepth, outError)) {
      return false;
    }
    if (!ctx.createPathTracePipelines(cfg.shaderDir, outError)) {
      return false;
    }
  } else {
    if (!ctx.createComputePipeline(cfg.shaderDir, outError)) {
      return false;
    }
  }

  const auto uploadEnd = std::chrono::steady_clock::now();
  outStats.uploadMs = std::chrono::duration<double, std::milli>(uploadEnd - uploadStart).count();
  outStats.vramUsedMB = ctx.queryDeviceLocalUsedMB();

  const uint32_t pcFlags =
      (cfg.enableSunShadow ? 1u : 0u) |
      (hasBrickLights ? 2u : 0u) |
      (cfg.volumetricTranslucent ? 4u : 0u);
  const uint32_t clampedSsaa = (cfg.ssaa >= 4u) ? 4u : ((cfg.ssaa == 2u) ? 2u : 1u);

  const uint32_t groupsX = (cfg.width + 7u) / 8u;

  for (size_t vi = 0; vi < views.size(); ++vi) {
    const SnapshotView& view = views[vi];

    const float clampedPitch = std::clamp(view.camera.pitch, -1.569f, 1.569f);
    const float cy = std::cos(view.camera.yaw);
    const float sy = std::sin(view.camera.yaw);
    const float cp = std::cos(clampedPitch);
    const float sp = std::sin(clampedPitch);
    const glm::vec3 fwd = glm::normalize(glm::vec3(cy * cp, sp, sy * cp));
    const glm::vec3 right = glm::normalize(glm::cross(fwd, glm::vec3(0.0f, 1.0f, 0.0f)));
    const glm::vec3 up = glm::cross(right, fwd);
    const glm::mat4 viewMat = glm::lookAtRH(glm::vec3(0.0f), fwd, glm::vec3(0.0f, 1.0f, 0.0f));

    const float aspect = static_cast<float>(cfg.width) / static_cast<float>(cfg.height);
    const float nearPlane = 0.1f;
    const float farPlane = std::max(view.renderDistanceBlocks * 2.5f, 8192.0f);
    glm::mat4 proj(0.0f);
    if (view.orthographic) {
      const float halfH = std::max(1.0f, view.orthoHalfHeight);
      const float halfW = halfH * aspect;
      proj[0][0] = 1.0f / halfW;
      proj[1][1] = -1.0f / halfH; // Vulkan Y-down clip space
      proj[2][2] = 1.0f / (farPlane - nearPlane);
      proj[3][2] = farPlane / (farPlane - nearPlane);
      proj[3][3] = 1.0f;
    } else {
      const float focalLen = 1.0f / std::tan(glm::radians(view.fovDeg) * 0.5f);
      proj[0][0] = focalLen / aspect;
      proj[1][1] = -focalLen; // Vulkan Y-down clip space
      proj[2][2] = nearPlane / (farPlane - nearPlane);
      proj[2][3] = -1.0f;
      proj[3][2] = (farPlane * nearPlane) / (farPlane - nearPlane);
    }
    const glm::mat4 viewProj = proj * viewMat;
    const glm::mat4 invViewProj = glm::inverse(viewProj);

    FrameUniforms ubo{};
    std::memcpy(ubo.viewProj, &viewProj[0][0], sizeof(ubo.viewProj));
    std::memcpy(ubo.invViewProj, &invViewProj[0][0], sizeof(ubo.invViewProj));
    if (view.orthographic) {
      ubo.frustumPlanes[0][0] = fwd.x;
      ubo.frustumPlanes[0][1] = fwd.y;
      ubo.frustumPlanes[0][2] = fwd.z;
      ubo.frustumPlanes[0][3] = 0.0f;
      ubo.frustumPlanes[1][0] = right.x;
      ubo.frustumPlanes[1][1] = right.y;
      ubo.frustumPlanes[1][2] = right.z;
      ubo.frustumPlanes[1][3] = 0.0f;
      ubo.frustumPlanes[2][0] = up.x;
      ubo.frustumPlanes[2][1] = up.y;
      ubo.frustumPlanes[2][2] = up.z;
      ubo.frustumPlanes[2][3] = 0.0f;
      ubo.lodParams[0] = std::max(1.0f, view.orthoHalfHeight);
      ubo.lodParams[1] = aspect;
    } else {
      extractFrustumPlanes(viewProj, ubo.frustumPlanes);
    }

    const int32_t camSecX = static_cast<int32_t>(std::floor(view.camera.x / 16.0));
    const int32_t camSecY = static_cast<int32_t>(std::floor(view.camera.y / 16.0));
    const int32_t camSecZ = static_cast<int32_t>(std::floor(view.camera.z / 16.0));
    ubo.camSec[0] = camSecX;
    ubo.camSec[1] = camSecY;
    ubo.camSec[2] = camSecZ;
    ubo.camSec[3] = 0;

    ubo.camFract[0] = static_cast<float>(view.camera.x - static_cast<double>(camSecX) * 16.0);
    ubo.camFract[1] = static_cast<float>(view.camera.y - static_cast<double>(camSecY) * 16.0);
    ubo.camFract[2] = static_cast<float>(view.camera.z - static_cast<double>(camSecZ) * 16.0);
    ubo.camFract[3] = view.renderDistanceBlocks;

    glm::vec3 sunDir{}, horizonFog{}, zenith{};
    computeSkyAndFogColors(cfg.timeOfDay, sunDir, horizonFog, zenith);
    if (cfg.customSun) {
      const float az = glm::radians(cfg.sunAzimuthDeg);
      const float el = glm::radians(cfg.sunElevationDeg);
      sunDir = glm::normalize(glm::vec3(std::cos(az) * std::cos(el), std::sin(el), std::sin(az) * std::cos(el)));
    }
    const float fogStart = std::max(16.0f, view.renderDistanceBlocks * 0.72f);
    const float fogEnd = std::max(fogStart + 16.0f, view.renderDistanceBlocks * 0.98f);

    ubo.fogColor[0] = horizonFog.r;
    ubo.fogColor[1] = horizonFog.g;
    ubo.fogColor[2] = horizonFog.b;
    ubo.fogColor[3] = fogStart;
    ubo.skyZenith[0] = zenith.r;
    ubo.skyZenith[1] = zenith.g;
    ubo.skyZenith[2] = zenith.b;
    ubo.skyZenith[3] = fogEnd;
    ubo.sunDir[0] = sunDir.x;
    ubo.sunDir[1] = sunDir.y;
    ubo.sunDir[2] = sunDir.z;
    ubo.sunDir[3] = cfg.timeOfDay;
    ubo.sliceBounds[0] = static_cast<float>(cfg.slice.minY);
    ubo.sliceBounds[1] = static_cast<float>(cfg.slice.maxY);
    ubo.sliceBounds[2] = cfg.slice.enabled ? 1.0f : 0.0f;
    ubo.lodParams[2] = cfg.ptExposure;
    ubo.lodParams[3] = 0.022f; // soft sun angular radius (~1.26 deg)

    std::memcpy(ctx.uniformBuffer.info.pMappedData, &ubo, sizeof(ubo));
    vmaFlushAllocation(ctx.allocator, ctx.uniformBuffer.allocation, 0, sizeof(ubo));

    // Tile vertically into bounded-VRAM bands and stream directly to PNG
    StreamingImageWriter imgWriter;
    if (!imgWriter.begin(view.outputPath, cfg.width, cfg.height)) {
      outError = "Failed to initialize streaming PNG writer: " + view.outputPath.string();
      return false;
    }

    const uint32_t viewFlags = pcFlags | (view.orthographic ? 8u : 0u);
    double gpuMs = 0.0;
    double saveMs = 0.0;
    for (uint32_t yOff = 0u; yOff < cfg.height; yOff += maxBandRows) {
      const uint32_t bandRows = std::min<uint32_t>(maxBandRows, cfg.height - yOff);
      const uint32_t bandGroupsY = (bandRows + 7u) / 8u;
      const VkDeviceSize bandBytes = VkDeviceSize(cfg.width) * VkDeviceSize(bandRows) * 4ull;

      if (cfg.pathTrace) {
        const uint32_t totalSpp = std::max(1u, cfg.ptSpp);
        const uint32_t sppPerSubmit = (VkDeviceSize(cfg.width) * bandRows > 2'500'000ull) ? 2u : 4u;
        const uint32_t ptFlags = (view.orthographic ? 1u : 0u) | (cfg.slice.enabled ? 2u : 0u);

        // Progressive multi-submit Monte Carlo accumulation (never triggers Windows 2s TDR!)
        for (uint32_t sStart = 0u; sStart < totalSpp; sStart += sppPerSubmit) {
          const uint32_t sCnt = std::min(sppPerSubmit, totalSpp - sStart);
          const PathTracePushConstants ptPc{
              rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
              rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ,
              cfg.width, cfg.height, yOff, bandRows,
              sStart, sCnt, std::clamp(cfg.ptBounces, 1u, 8u), ptFlags,
          };
          if (!ctx.beginCmd(outError)) return false;
          vkCmdResetQueryPool(ctx.cmd, ctx.queryPool, 0, 2);
          vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipelineLayout, 0, 1, &ctx.descSet, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ptPc), &ptPc);
          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);
          vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ctx.queryPool, 1);
          if (!ctx.submitAndWait(outError)) return false;
          uint64_t ts[2]{};
          if (vkGetQueryPoolResults(ctx.device, ctx.queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                    VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
            gpuMs += static_cast<double>(ts[1] - ts[0]) * static_cast<double>(ctx.timestampPeriodNs) * 1e-6;
          }
        }

        // SVGF Variance-Guided Denoiser (Pre-pass firefly rejection + 5-pass Diffuse + 3-pass Specular) + ACES Filmic Resolve
        if (!ctx.beginCmd(outError)) return false;
        vkCmdResetQueryPool(ctx.cmd, ctx.queryPool, 0, 2);
        vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);
        vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.ptResolvePipeline);

        const float invSpp = 1.0f / static_cast<float>(totalSpp);
        auto dispatchResolve = [&](VkDescriptorSet dset, VkBuffer writtenBuf, uint32_t mode, uint32_t step, uint32_t flags) {
          const PathTraceResolvePC rPc{cfg.width, bandRows, mode, step, invSpp, cfg.ptExposure, flags, 0u};
          vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.ptResolvePipelineLayout, 0, 1, &dset, 0, nullptr);
          vkCmdPushConstants(ctx.cmd, ctx.ptResolvePipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(rPc), &rPc);
          vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);
          if (writtenBuf != VK_NULL_HANDLE) {
            cmdBufferBarrier(ctx.cmd, writtenBuf,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_READ_BIT);
          }
        };

        if (cfg.ptDenoise) {
          // 1. Diffuse channel: Pre-pass (A->B) + 5 variance-guided A-Trous passes (1,2,4,8,16 -> lands back in A!)
          dispatchResolve(ctx.ptResolveSetA2B, ctx.ptDiffB.buffer, 2u, 1u, 0u);
          const uint32_t diffSteps[5] = {1u, 2u, 4u, 8u, 16u};
          for (int pass = 0; pass < 5; ++pass) {
            const bool bToA = (pass % 2 == 0);
            dispatchResolve(bToA ? ctx.ptResolveSetB2A : ctx.ptResolveSetA2B,
                            bToA ? ctx.ptDiffA.buffer : ctx.ptDiffB.buffer,
                            0u, diffSteps[pass], 0u);
          }
          // 2. Specular/Glass channel: Pre-pass (A->B) + 3 tight A-Trous passes (1,2,4 -> lands back in SpecA!)
          dispatchResolve(ctx.ptResolveSpecA2B, ctx.ptSpecB.buffer, 2u, 1u, 1u);
          const uint32_t specSteps[3] = {1u, 2u, 4u};
          for (int pass = 0; pass < 3; ++pass) {
            const bool bToA = (pass % 2 == 0);
            dispatchResolve(bToA ? ctx.ptResolveSpecB2A : ctx.ptResolveSpecA2B,
                            bToA ? ctx.ptSpecEmiss.buffer : ctx.ptSpecB.buffer,
                            0u, specSteps[pass], 1u);
          }
        }

        // 3. Final ACES Filmic recombine (reads ptDiffA + ptSpecEmiss -> outPixelBuffer)
        dispatchResolve(ctx.ptResolveSetA2B, VK_NULL_HANDLE, 1u, 1u, cfg.ptDenoise ? 0u : 2u);
        vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ctx.queryPool, 1);

        cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferCopy copyRegion{0, 0, bandBytes};
        vkCmdCopyBuffer(ctx.cmd, ctx.outPixelBuffer.buffer, ctx.readbackBuffer.buffer, 1, &copyRegion);
        cmdBufferBarrier(ctx.cmd, ctx.readbackBuffer.buffer,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        if (!ctx.submitAndWait(outError)) return false;
        uint64_t ts[2]{};
        if (vkGetQueryPoolResults(ctx.device, ctx.queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
          gpuMs += static_cast<double>(ts[1] - ts[0]) * static_cast<double>(ctx.timestampPeriodNs) * 1e-6;
        }
      } else {
        const SnapshotPushConstants pc{
            rmWorld.minSecX, rmWorld.minSecY, rmWorld.minSecZ,
            rmWorld.dimSecX, rmWorld.dimSecY, rmWorld.dimSecZ,
            1024u,
            viewFlags,
            cfg.width,
            cfg.height,
            clampedSsaa,
            yOff,
        };
        if (!ctx.beginCmd(outError)) {
          return false;
        }
        vkCmdResetQueryPool(ctx.cmd, ctx.queryPool, 0, 2);
        vkCmdBindPipeline(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipeline);
        vkCmdBindDescriptorSets(ctx.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, ctx.pipelineLayout, 0, 1, &ctx.descSet, 0, nullptr);
        vkCmdPushConstants(ctx.cmd, ctx.pipelineLayout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(pc), &pc);
        vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, ctx.queryPool, 0);
        vkCmdDispatch(ctx.cmd, groupsX, bandGroupsY, 1u);
        vkCmdWriteTimestamp(ctx.cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, ctx.queryPool, 1);

        cmdBufferBarrier(ctx.cmd, ctx.outPixelBuffer.buffer,
                         VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkBufferCopy copyRegion{0, 0, bandBytes};
        vkCmdCopyBuffer(ctx.cmd, ctx.outPixelBuffer.buffer, ctx.readbackBuffer.buffer, 1, &copyRegion);
        cmdBufferBarrier(ctx.cmd, ctx.readbackBuffer.buffer,
                         VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                         VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);

        if (!ctx.submitAndWait(outError)) {
          return false;
        }
        uint64_t ts[2]{};
        if (vkGetQueryPoolResults(ctx.device, ctx.queryPool, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT) == VK_SUCCESS) {
          gpuMs += static_cast<double>(ts[1] - ts[0]) * static_cast<double>(ctx.timestampPeriodNs) * 1e-6;
        }
      }

      vmaInvalidateAllocation(ctx.allocator, ctx.readbackBuffer.allocation, 0, bandBytes);
      const auto saveStart = std::chrono::steady_clock::now();
      const bool bandOk = imgWriter.writeBandRgba(
          static_cast<const uint8_t*>(ctx.readbackBuffer.info.pMappedData), bandRows);
      const auto saveEnd = std::chrono::steady_clock::now();
      saveMs += std::chrono::duration<double, std::milli>(saveEnd - saveStart).count();
      if (!bandOk) {
        outError = "Failed to write snapshot PNG band: " + view.outputPath.string();
        return false;
      }
    }

    const auto finStart = std::chrono::steady_clock::now();
    const bool finOk = imgWriter.finish();
    const auto finEnd = std::chrono::steady_clock::now();
    saveMs += std::chrono::duration<double, std::milli>(finEnd - finStart).count();
    if (!finOk) {
      outError = "Failed to finalize snapshot PNG: " + view.outputPath.string();
      return false;
    }

    outStats.totalGpuRenderMs += gpuMs;
    outStats.totalSaveMs += saveMs;

    const std::string tag = view.label.empty() ? ("View " + std::to_string(vi + 1)) : view.label;
    if (cfg.pathTrace) {
      std::printf("[PathTrace] [%s] %ux%u (%u spp, %u bounces%s): GPU %.2f ms, PNG save %.2f ms -> %s\n",
                  tag.c_str(), cfg.width, cfg.height, cfg.ptSpp, cfg.ptBounces,
                  cfg.ptDenoise ? ", A-Trous" : "", gpuMs, saveMs, view.outputPath.string().c_str());
    } else {
      std::printf("[HeadlessSnapshot] [%s] %ux%u (%ux%u SSAA): GPU %.2f ms, PNG save %.2f ms -> %s\n",
                  tag.c_str(), cfg.width, cfg.height, clampedSsaa, clampedSsaa,
                  gpuMs, saveMs, view.outputPath.string().c_str());
    }
  }

  return true;
}

} // namespace tuff::vkc
