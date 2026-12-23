# Crimson Skies: High Road to Revenge (original Xbox), statically recompiled

cmake_minimum_required(VERSION 3.25)
# the release version: the launcher shows it;
# tools/make_release.ps1 packs this version
project(crimsonskies VERSION 1.27.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# the SDK: sdk/ here, two folders up inside the SDK's templates, a checkout beside this repository, else downloaded
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/sdk/cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/sdk)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../../cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../..)
elseif(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/../XboxXBE-Recomp/cmake/XbeRecomp.cmake)
    set(SDK ${CMAKE_CURRENT_SOURCE_DIR}/../XboxXBE-Recomp)
else()
    include(FetchContent)
    FetchContent_Declare(xbe_sdk GIT_REPOSITORY https://github.com/TGP482/XboxXBE-Recomp.git GIT_TAG main)
    FetchContent_MakeAvailable(xbe_sdk)
    set(SDK ${xbe_sdk_SOURCE_DIR})
endif()
include(${SDK}/cmake/XbeRecomp.cmake)

file(GLOB XBE_HOST_SOURCES CONFIGURE_DEPENDS src/*/*.cpp)
list(FILTER XBE_HOST_SOURCES EXCLUDE REGEX "/src/game/")

# partitions as xbe_symbols wrote them into config/game.toml
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS config/game.toml)
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/config/game.toml)
    file(STRINGS config/game.toml GAME_PARTITIONS REGEX "^partitions *=")
    string(REGEX MATCH "[0-9]+" GAME_PARTITIONS "${GAME_PARTITIONS}")
endif()
# no config yet: build.bat writes it with xbe_symbols, the change reconfigures
if(NOT GAME_PARTITIONS)
    set(GAME_PARTITIONS 8)
endif()

# target name = GAME_EXE in build.bat, xbe = GAME_XBE
add_xbe_image(RedSkies default.xbe game.toml ${GAME_PARTITIONS} game)

# the pre-game launcher (src/common/launcher.cpp) draws with ImGui on Direct3D 11, before the game's window
target_sources(RedSkies PRIVATE ${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp)
set_source_files_properties(${imgui_SOURCE_DIR}/backends/imgui_impl_dx11.cpp PROPERTIES COMPILE_OPTIONS "-w")
target_link_libraries(RedSkies PRIVATE d3d11 comdlg32 winhttp bcrypt shell32)
target_compile_definitions(RedSkies PRIVATE CS_VERSION="${PROJECT_VERSION}")
target_sources(RedSkies PRIVATE vendor/bc7enc/bc7enc.cpp)
target_include_directories(RedSkies PRIVATE vendor/bc7enc)
target_sources(RedSkies PRIVATE res/RedSkies.rc)
set_source_files_properties(res/RedSkies.rc PROPERTIES COMPILE_DEFINITIONS
    "CS_VERSION_NUM=${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
# RecompLauncher's achievements (src/common/achievements.cpp): the Recomp Achievements library, events only
add_subdirectory(vendor/rl_achievements/sdk EXCLUDE_FROM_ALL)
target_link_libraries(RedSkies PRIVATE rl_achievements)
# the subtitles (subtitles/subtitles_<language>.txt, read by sdk/runtime/gpu/subtitles.cpp), beside the exe
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/subtitles)
    add_custom_command(TARGET RedSkies POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/subtitles" "$<TARGET_FILE_DIR:RedSkies>/subtitles")
endif()
# Effekseer 1.8 for the modern particle system's effect files (sdk/runtime/gpu/effekseer_layer.cpp): build.bat fetches
# and builds it into vendor/effekseer/install (Release, the DLL runtime); without it the GPU particles draw every effect
set(EFFEKSEER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/effekseer/install)
if(EXISTS ${EFFEKSEER_DIR}/lib/Effekseer.lib AND NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    # its headers from its source tree: the installed DX12 renderer's include one another by paths of that tree
    set(EFFEKSEER_SRC ${CMAKE_CURRENT_SOURCE_DIR}/vendor/effekseer/src/Dev/Cpp)
    if(EXISTS ${EFFEKSEER_SRC}/Effekseer/Effekseer.h)
        target_include_directories(RedSkies SYSTEM PRIVATE ${EFFEKSEER_SRC}/Effekseer ${EFFEKSEER_SRC}/EffekseerRendererDX12
            ${EFFEKSEER_SRC}/EffekseerRendererLLGI ${EFFEKSEER_SRC}/EffekseerRendererCommon)
    else()
        target_include_directories(RedSkies SYSTEM PRIVATE ${EFFEKSEER_DIR}/include)
    endif()
    target_link_libraries(RedSkies PRIVATE
        ${EFFEKSEER_DIR}/lib/EffekseerRendererDX12.lib ${EFFEKSEER_DIR}/lib/EffekseerRendererLLGI.lib
        ${EFFEKSEER_DIR}/lib/LLGI.lib ${EFFEKSEER_DIR}/lib/EffekseerRendererCommon.lib ${EFFEKSEER_DIR}/lib/Effekseer.lib
        d3d12 dxgi d3dcompiler)
    target_compile_definitions(RedSkies PRIVATE XBE_HAVE_EFFEKSEER=1)
    message(STATUS "Effekseer: found in ${EFFEKSEER_DIR}")
else()
    message(STATUS "Effekseer: not found (build.bat fetches it): the modern particles play no effect files")
endif()
# the modern particle system's effect files (effects/<family>.efkefc), beside the exe
if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/effects)
    add_custom_command(TARGET RedSkies POST_BUILD COMMAND ${CMAKE_COMMAND} -E copy_directory
        "${CMAKE_CURRENT_SOURCE_DIR}/effects" "$<TARGET_FILE_DIR:RedSkies>/effects")
endif()

# Local refinement scripts only. Never stage generated game assets or model weights.
configure_file(tools/setup.ps1 refine/setup.ps1 COPYONLY)
foreach(script refine cuda_dlls skies_materials skies_ai material_models mesh_surfaces build_model_details build_rock_pack build_native_lod_aliases extract_xiso validate_mesh_packs)
    configure_file(tools/${script}.py refine/${script}.py COPYONLY)
endforeach()
