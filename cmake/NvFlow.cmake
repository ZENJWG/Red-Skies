# NVIDIA Flow 2.2 (vendor/nvflow/flow, BSD-3, fetched by build.bat): the sparse fire and smoke simulation behind
# sdk/runtime/gpu/flow_fluid.cpp. Optional: without the Flow sources or a slang to compile its shaders, RedSkies
# builds without it and the fluid boxes keep the built-in solver (particle_volume.h). build.bat downloads Flow's
# pinned compilers when missing: slang v2025.6.1 into vendor/nvflow/slang, dxc 1.7.2308 into vendor/nvflow/dxc;
# without them the Vulkan SDK's slang and dxcompiler (VULKAN_SDK) are used.
#
# Flow's own build (premake + packman) is replaced here, with its layout kept: its shader tool calls the compiler
# at ../../../_build/windows-x86_64/release from its working folder, and the project files name their include
# folders ../../../include, so both tools run three folders inside the Flow tree (_compiler/redskies/<project>).

set(NVFLOW_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/nvflow/flow)
set(RS_NVFLOW OFF)
if(NOT EXISTS ${NVFLOW_DIR}/source/nvflow/NvFlow.cpp)
    message(STATUS "NVIDIA Flow: vendor/nvflow/flow not fetched, building without it")
    return()
endif()
set(NVFLOW_VENDOR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/nvflow)
set(NVFLOW_VK_SDK "$ENV{VULKAN_SDK}")
file(TO_CMAKE_PATH "${NVFLOW_VK_SDK}" NVFLOW_VK_SDK)
if(EXISTS ${NVFLOW_VENDOR}/slang/include/slang.h AND EXISTS ${NVFLOW_VENDOR}/slang/lib/slang.lib)
    set(NVFLOW_SLANG_INC ${NVFLOW_VENDOR}/slang/include)
    set(NVFLOW_SLANG_LIB ${NVFLOW_VENDOR}/slang/lib/slang.lib)
    set(NVFLOW_SLANG_BIN ${NVFLOW_VENDOR}/slang/bin)
elseif(NVFLOW_VK_SDK AND EXISTS ${NVFLOW_VK_SDK}/Include/slang/slang.h AND EXISTS ${NVFLOW_VK_SDK}/Lib/slang.lib)
    set(NVFLOW_SLANG_INC ${NVFLOW_VK_SDK}/Include/slang)
    set(NVFLOW_SLANG_LIB ${NVFLOW_VK_SDK}/Lib/slang.lib)
    set(NVFLOW_SLANG_BIN ${NVFLOW_VK_SDK}/Bin)
else()
    message(STATUS "NVIDIA Flow: no slang (run build.bat, or install the Vulkan SDK), building without it")
    return()
endif()
if(EXISTS ${NVFLOW_VENDOR}/dxc/bin/x64/dxcompiler.dll)
    set(NVFLOW_DXC_BIN ${NVFLOW_VENDOR}/dxc/bin/x64)
else()
    set(NVFLOW_DXC_BIN ${NVFLOW_SLANG_BIN})
endif()
set(RS_NVFLOW ON)
message(STATUS "NVIDIA Flow: on (slang ${NVFLOW_SLANG_BIN}, dxc ${NVFLOW_DXC_BIN})")

set(NVFLOW_TOOLS ${NVFLOW_DIR}/_build/windows-x86_64/release)
set(NVFLOW_GEN ${CMAKE_CURRENT_BINARY_DIR}/nvflow_generated)
file(MAKE_DIRECTORY ${NVFLOW_TOOLS} ${NVFLOW_GEN} ${NVFLOW_DIR}/_compiler/redskies/nvflow ${NVFLOW_DIR}/_compiler/redskies/nvflowext
    ${NVFLOW_DIR}/external/dxc/bin)

# Flow's code is C++11 without exceptions or RTTI and builds clean under MSVC only: its warnings are not ours
set(NVFLOW_OPTIONS -w -fno-exceptions -fno-rtti -ffast-math)

file(GLOB NVFLOW_SHARED ${NVFLOW_DIR}/shared/*.cpp)

# the shader compiler (slang: SPIR-V for Vulkan, DXIL through dxcompiler for D3D12) and the tool that runs it
file(GLOB NVFLOW_COMPILER_SOURCES ${NVFLOW_DIR}/source/nvflowshadercompiler/*.cpp)
add_executable(nvflowshadercompiler EXCLUDE_FROM_ALL ${NVFLOW_SHARED} ${NVFLOW_COMPILER_SOURCES})
target_include_directories(nvflowshadercompiler PRIVATE ${NVFLOW_DIR}/shared ${NVFLOW_DIR}/include/nvflow
    ${NVFLOW_DIR}/include/nvflow/shaders ${NVFLOW_SLANG_INC})
target_compile_options(nvflowshadercompiler PRIVATE -w)
target_compile_definitions(nvflowshadercompiler PRIVATE NDEBUG _CRT_SECURE_NO_WARNINGS)
target_link_libraries(nvflowshadercompiler PRIVATE ${NVFLOW_SLANG_LIB})
set_target_properties(nvflowshadercompiler PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${NVFLOW_TOOLS}
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${NVFLOW_TOOLS} RUNTIME_OUTPUT_DIRECTORY_DEBUG ${NVFLOW_TOOLS})
foreach(dll slang.dll slang-compiler.dll slang-glslang.dll slang-glsl-module.dll slang-rt.dll)
    if(EXISTS ${NVFLOW_SLANG_BIN}/${dll})
        add_custom_command(TARGET nvflowshadercompiler POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${NVFLOW_SLANG_BIN}/${dll}" "${NVFLOW_TOOLS}/${dll}")
    endif()
endforeach()
foreach(dll dxcompiler.dll dxil.dll)
    if(EXISTS ${NVFLOW_DXC_BIN}/${dll})
        add_custom_command(TARGET nvflowshadercompiler POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_if_different
            "${NVFLOW_DXC_BIN}/${dll}" "${NVFLOW_DIR}/external/dxc/bin/${dll}")
    endif()
endforeach()

file(GLOB NVFLOW_TOOL_SOURCES ${NVFLOW_DIR}/source/nvflowshadertool/*.cpp)
add_executable(nvflowshadertool EXCLUDE_FROM_ALL ${NVFLOW_SHARED} ${NVFLOW_TOOL_SOURCES})
target_include_directories(nvflowshadertool PRIVATE ${NVFLOW_DIR}/shared ${NVFLOW_DIR}/include/nvflow)
target_compile_options(nvflowshadertool PRIVATE -w)
target_compile_definitions(nvflowshadertool PRIVATE NDEBUG _CRT_SECURE_NO_WARNINGS)
set_target_properties(nvflowshadertool PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${NVFLOW_TOOLS}
    RUNTIME_OUTPUT_DIRECTORY_RELEASE ${NVFLOW_TOOLS} RUNTIME_OUTPUT_DIRECTORY_DEBUG ${NVFLOW_TOOLS})
add_dependencies(nvflowshadertool nvflowshadercompiler)

# the generated shader headers of one Flow shader project (its folder's name, the .nfproj in it), into
# nvflow_generated/<name>/shaders; the tool rebuilds only changed shaders
function(nvflow_shaders project dir nfproj)
    file(GLOB_RECURSE inputs ${dir}/shaders/* ${NVFLOW_DIR}/include/nvflow/shaders/*)
    set(stamp ${NVFLOW_GEN}/${project}.stamp)
    file(MAKE_DIRECTORY ${NVFLOW_DIR}/_compiler/redskies/${project})
    add_custom_command(OUTPUT ${stamp}
        COMMAND "${NVFLOW_TOOLS}/nvflowshadertool.exe" "${NVFLOW_GEN}" "${dir}/${nfproj}"
        COMMAND ${CMAKE_COMMAND} -E touch ${stamp}
        WORKING_DIRECTORY ${NVFLOW_DIR}/_compiler/redskies/${project}
        DEPENDS nvflowshadertool ${dir}/${nfproj} ${inputs}
        COMMENT "NVIDIA Flow: compiling ${project} shaders" VERBATIM)
    add_custom_target(${project}_shaders DEPENDS ${stamp})
endfunction()
nvflow_shaders(nvflow ${NVFLOW_DIR}/source/nvflow NvFlow.nfproj)
nvflow_shaders(nvflowext ${NVFLOW_DIR}/source/nvflowext NvFlowExt.nfproj)
# Red Skies' own Flow shader (the boxes' export, sdk/runtime/gpu/nvflow_export), built into the exe's flow_fluid.cpp
nvflow_shaders(nvflow_export ${CMAKE_CURRENT_SOURCE_DIR}/sdk/runtime/gpu/nvflow_export RedSkiesFlow.nfproj)

file(GLOB NVFLOW_CORE_SOURCES ${NVFLOW_DIR}/source/nvflow/*.cpp)
add_library(nvflow SHARED EXCLUDE_FROM_ALL ${NVFLOW_SHARED} ${NVFLOW_CORE_SOURCES})
add_dependencies(nvflow nvflow_shaders)
target_include_directories(nvflow PRIVATE ${NVFLOW_DIR}/shared ${NVFLOW_DIR}/include/nvflow
    ${NVFLOW_DIR}/include/nvflow/shaders ${NVFLOW_GEN} ${NVFLOW_GEN}/nvflow)
target_compile_options(nvflow PRIVATE ${NVFLOW_OPTIONS})
target_compile_definitions(nvflow PRIVATE NDEBUG _CRT_SECURE_NO_WARNINGS)

file(GLOB NVFLOW_EXT_SOURCES ${NVFLOW_DIR}/source/nvflowext/*.cpp ${NVFLOW_DIR}/source/nvflowext/vulkan/*.cpp
    ${NVFLOW_DIR}/source/nvflowext/cpu/*.cpp ${NVFLOW_DIR}/source/nvflowext/opt/*.cpp)
add_library(nvflowext SHARED EXCLUDE_FROM_ALL ${NVFLOW_SHARED} ${NVFLOW_EXT_SOURCES})
add_dependencies(nvflowext nvflowext_shaders)
target_include_directories(nvflowext PRIVATE ${NVFLOW_DIR}/shared ${NVFLOW_DIR}/include/nvflow
    ${NVFLOW_DIR}/include/nvflow/shaders ${NVFLOW_GEN} ${NVFLOW_GEN}/nvflowext ${NVFLOW_DIR}/include/nvflowext
    ${NVFLOW_DIR}/include/nvflowext/shaders ${NVFLOW_DIR}/external/vulkan)
target_compile_options(nvflowext PRIVATE ${NVFLOW_OPTIONS})
target_compile_definitions(nvflowext PRIVATE NDEBUG _CRT_SECURE_NO_WARNINGS)
