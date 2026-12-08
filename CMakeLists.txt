cmake_minimum_required(VERSION 3.20)
project(tuff_dda_renderer LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(MSVC)
  set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

if(NOT WIN32)
  message(FATAL_ERROR "tuff_dda_renderer currently targets Windows (WIC PNG writer + Vulkan 1.3).")
endif()

# Prefer SIMD-accelerated zlib-ng (AVX2/SSE4.2) when available, else fall back to standard ZLIB
set(DDA_USE_ZLIB_NG OFF)
if(EXISTS "C:/vcpkg/vcpkg/installed/x64-windows-static/include/zlib-ng.h" AND
   EXISTS "C:/vcpkg/vcpkg/installed/x64-windows-static/lib/zlibstatic-ng.lib")
  set(DDA_ZLIB_NG_INCLUDE_DIR "C:/vcpkg/vcpkg/installed/x64-windows-static/include")
  set(DDA_ZLIB_NG_LIBRARY "C:/vcpkg/vcpkg/installed/x64-windows-static/lib/zlibstatic-ng.lib")
  set(DDA_USE_ZLIB_NG ON)
  message(STATUS "dda_renderer: using SIMD-accelerated zlib-ng (${DDA_ZLIB_NG_LIBRARY})")
elseif(NOT DEFINED ZLIB_ROOT AND EXISTS "C:/vcpkg/vcpkg/installed/x64-windows-static/include/zlib.h")
  set(ZLIB_INCLUDE_DIR "C:/vcpkg/vcpkg/installed/x64-windows-static/include" CACHE PATH "")
  set(ZLIB_LIBRARY "C:/vcpkg/vcpkg/installed/x64-windows-static/lib/zlib.lib" CACHE FILEPATH "")
endif()

# Locate Vulkan SDK (for Vulkan 1.3 Compute headers/lib, GLM, VMA, and glslc)
if(DEFINED ENV{VULKAN_SDK} AND EXISTS "$ENV{VULKAN_SDK}/Include/vulkan/vulkan.h")
  set(DDA_VULKAN_SDK "$ENV{VULKAN_SDK}")
elseif(EXISTS "D:/VulkanSDK/1.4.321.1/Include/vulkan/vulkan.h")
  set(DDA_VULKAN_SDK "D:/VulkanSDK/1.4.321.1")
else()
  message(FATAL_ERROR "Vulkan SDK not found. Set VULKAN_SDK or install Vulkan SDK.")
endif()
file(TO_CMAKE_PATH "${DDA_VULKAN_SDK}" DDA_VULKAN_SDK)
find_program(DDA_GLSLC_EXECUTABLE NAMES glslc HINTS "${DDA_VULKAN_SDK}/Bin" REQUIRED)

if(NOT DDA_USE_ZLIB_NG)
  find_package(ZLIB REQUIRED)
endif()
find_package(Threads REQUIRED)

# Optional Intel Open Image Denoise (OIDN 2.x with CUDA GPU + CPU backends)
set(DDA_USE_OIDN OFF)
if(NOT DEFINED OIDN_ROOT)
  if(EXISTS "F:/tuff_dda_render/third_party/oidn-2.5.1.x64.windows/include/OpenImageDenoise/oidn.h")
    set(OIDN_ROOT "F:/tuff_dda_render/third_party/oidn-2.5.1.x64.windows")
  endif()
endif()
if(DEFINED OIDN_ROOT AND
   EXISTS "${OIDN_ROOT}/include/OpenImageDenoise/oidn.h" AND
   EXISTS "${OIDN_ROOT}/lib/OpenImageDenoise.lib")
  file(TO_CMAKE_PATH "${OIDN_ROOT}" DDA_OIDN_ROOT)
  set(DDA_USE_OIDN ON)
  message(STATUS "dda_renderer: enabling Intel OIDN neural denoiser (${DDA_OIDN_ROOT})")
endif()

# Compile GPU DDA + Path Tracer + Denoise/Resolve compute shaders
set(DDA_SHADER_LIST
  raymarch_snapshot.comp
  adaptive_classify.comp
  smaa_post.comp
  pathtrace_snapshot.comp
  pathtrace_resolve.comp
  entity_seed.vert
  entity_seed.frag
  entity_instanced.vert
  entity_instanced.frag
)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/shaders")
set(DDA_SHADER_SPVS)
foreach(SH ${DDA_SHADER_LIST})
  set(SH_SRC "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${SH}")
  set(SH_SPV "${CMAKE_CURRENT_BINARY_DIR}/shaders/${SH}.spv")
  add_custom_command(
    OUTPUT "${SH_SPV}"
    COMMAND "${DDA_GLSLC_EXECUTABLE}" --target-env=vulkan1.3 -O "${SH_SRC}" -o "${SH_SPV}"
    DEPENDS "${SH_SRC}"
    COMMENT "Compiling Vulkan 1.3 SPIR-V shader ${SH}"
    VERBATIM
  )
  list(APPEND DDA_SHADER_SPVS "${SH_SPV}")
endforeach()
add_custom_target(dda_shaders DEPENDS ${DDA_SHADER_SPVS})

# Static library exposing include/dda_renderer/api.hpp
add_library(dda_renderer_lib STATIC
  src/api.cpp
  src/assets.cpp
  src/entity_mesher.cpp
  src/model_baker.cpp
  src/schematic_loader.cpp
  src/streaming_litematic.cpp
  src/headless_snapshot.cpp
  src/cpu_snapshot.cpp
  src/vma_impl.cpp
)
add_dependencies(dda_renderer_lib dda_shaders)
target_include_directories(dda_renderer_lib
  PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_include_directories(dda_renderer_lib SYSTEM PRIVATE
  "${DDA_VULKAN_SDK}/Include"
)
target_compile_definitions(dda_renderer_lib PRIVATE
  UNICODE
  _UNICODE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
)
if(DDA_USE_ZLIB_NG)
  target_include_directories(dda_renderer_lib SYSTEM PRIVATE "${DDA_ZLIB_NG_INCLUDE_DIR}")
  target_compile_definitions(dda_renderer_lib PRIVATE TUFF_USE_ZLIB_NG=1)
  target_link_libraries(dda_renderer_lib PUBLIC "${DDA_ZLIB_NG_LIBRARY}")
else()
  target_link_libraries(dda_renderer_lib PUBLIC ZLIB::ZLIB)
endif()
if(DDA_USE_OIDN)
  target_include_directories(dda_renderer_lib SYSTEM PRIVATE "${DDA_OIDN_ROOT}/include")
  target_compile_definitions(dda_renderer_lib PUBLIC TUFF_ENABLE_OIDN=1)
  target_link_libraries(dda_renderer_lib PUBLIC "${DDA_OIDN_ROOT}/lib/OpenImageDenoise.lib")
endif()
target_link_libraries(dda_renderer_lib PUBLIC
  Threads::Threads
  "${DDA_VULKAN_SDK}/Lib/vulkan-1.lib"
  ole32
  windowscodecs
  gdi32
  psapi
)
if(MSVC)
  target_compile_options(dda_renderer_lib PRIVATE /W4 /utf-8)
  set_source_files_properties(src/vma_impl.cpp PROPERTIES COMPILE_OPTIONS "/W0;/utf-8")
endif()

# Embed all compiled SPIR-V shaders directly into tuff_dda_render.exe via Win32 RCDATA resources
file(TO_CMAKE_PATH "${CMAKE_CURRENT_BINARY_DIR}/shaders" DDA_SHADERS_DIR_RC)
set(DDA_EMBEDDED_RC "${CMAKE_CURRENT_BINARY_DIR}/embedded_shaders.rc")
configure_file(
  "${CMAKE_CURRENT_SOURCE_DIR}/src/embedded_shaders.rc.in"
  "${DDA_EMBEDDED_RC}"
  @ONLY
)
set_source_files_properties("${DDA_EMBEDDED_RC}" PROPERTIES OBJECT_DEPENDS "${DDA_SHADER_SPVS}")

# Minimal standalone single-file CLI executable
add_executable(tuff_dda_render src/main.cpp "${DDA_EMBEDDED_RC}")
target_link_libraries(tuff_dda_render PRIVATE dda_renderer_lib shell32 delayimp)
target_compile_definitions(tuff_dda_render PRIVATE UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN)
if(MSVC)
  target_compile_options(tuff_dda_render PRIVATE /W4 /utf-8)
  target_link_options(tuff_dda_render PRIVATE "/DELAYLOAD:vulkan-1.dll")
  if(DDA_USE_OIDN)
    target_link_options(tuff_dda_render PRIVATE "/DELAYLOAD:OpenImageDenoise.dll")
  endif()
endif()
add_custom_command(TARGET tuff_dda_render POST_BUILD
  COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:tuff_dda_render>/shaders"
  COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_CURRENT_BINARY_DIR}/shaders"
          "$<TARGET_FILE_DIR:tuff_dda_render>/shaders"
)
