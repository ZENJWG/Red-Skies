# NVIDIA PhysX 5 (CPU) and NVIDIA Blast (vendor/nvflow/physx and vendor/nvflow/blast, BSD-3, the PhysX repository
# build.bat already fetches for Flow): the rigid body debris and the structural destruction behind
# sdk/runtime/gpu/debris_physx.cpp. Optional: without the sources RedSkies builds without them and the debris keeps
# the swept collision of gpu/debris_world.cpp.
#
# Their own builds (PhysX's CMake presets, Blast's premake and packman) are replaced here: the CPU parts of each are
# compiled as static libraries with the game's own compiler, flags and runtime (clang, /MD), so nothing is downloaded
# and no CUDA is needed. GPU rigid bodies are not built: the debris is a few hundred bodies at most, on any GPU vendor.

set(PHYSX_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/nvflow/physx)
set(BLAST_DIR ${CMAKE_CURRENT_SOURCE_DIR}/vendor/nvflow/blast)
set(RS_PHYSX OFF)
if(NOT EXISTS ${PHYSX_DIR}/source/physx/src/NpPhysics.cpp OR NOT EXISTS ${BLAST_DIR}/source/sdk/lowlevel/NvBlastActor.cpp)
    message(STATUS "PhysX and Blast: vendor/nvflow/physx or blast not fetched (run build.bat), building without them")
    return()
endif()
set(RS_PHYSX ON)
message(STATUS "PhysX and Blast: on (CPU)")

# --- PhysX: foundation, common and geometry (with cooking), the low level, the scene, queries and extensions -------
set(PX_SRC ${PHYSX_DIR}/source)
file(GLOB PHYSX_SOURCES
    ${PX_SRC}/foundation/*.cpp ${PX_SRC}/foundation/windows/*.cpp
    ${PX_SRC}/common/src/*.cpp
    ${PX_SRC}/task/src/*.cpp
    ${PX_SRC}/physx/src/*.cpp
    ${PX_SRC}/scenequery/src/*.cpp
    ${PX_SRC}/physxextensions/src/*.cpp)
file(GLOB_RECURSE PHYSX_SOURCES_DEEP
    ${PX_SRC}/geomutils/src/*.cpp
    ${PX_SRC}/lowlevel/*.cpp
    ${PX_SRC}/lowlevelaabb/*.cpp
    ${PX_SRC}/lowleveldynamics/*.cpp
    ${PX_SRC}/simulationcontroller/*.cpp)
list(APPEND PHYSX_SOURCES ${PHYSX_SOURCES_DEEP})
# (no PVD, no serialization: its metadata is a separate library, and nothing here saves a scene)
list(FILTER PHYSX_SOURCES EXCLUDE REGEX "/(unix|linux|omnipvd|serialization)/")
list(FILTER PHYSX_SOURCES EXCLUDE REGEX "/physxextensions/src/(ExtPvd|ExtDefaultStreams|ExtSerialization|ExtCollection|ExtRaycastCCD|ExtCustomSceneQuerySystem)")
# every folder of headers the libraries include one another's by name
file(GLOB_RECURSE PHYSX_HEADERS ${PX_SRC}/*.h)
# (and the folders above them: some are included by a path, omnipvd/CmOmniPvdAutoGenSetData.h)
set(PHYSX_INCLUDES ${PHYSX_DIR}/include ${PHYSX_DIR}/pvdruntime/include ${PX_SRC}/common/include ${PX_SRC}/physx/src
    ${PX_SRC}/physxextensions/src)
foreach(h ${PHYSX_HEADERS})
    get_filename_component(d ${h} DIRECTORY)
    if(NOT d MATCHES "/(gpu[a-z]*|cudamanager|physxgpu|unix|linux|compiler|physxvehicle|physxcharacterkinematic)(/|$)")
        list(APPEND PHYSX_INCLUDES ${d})
    endif()
endforeach()
list(REMOVE_DUPLICATES PHYSX_INCLUDES)
set(PHYSX_DEFINES WIN32 WIN64 NDEBUG _CRT_SECURE_NO_DEPRECATE _CRT_NONSTDC_NO_DEPRECATE _WINSOCK_DEPRECATED_NO_WARNINGS
    PX_PUBLIC_RELEASE=1 DISABLE_CUDA_PHYSX PX_PHYSX_STATIC_LIB PX_SUPPORT_PVD=0 PX_SUPPORT_OMNI_PVD=0 PX_NVTX=0)

add_library(rs_physx STATIC EXCLUDE_FROM_ALL ${PHYSX_SOURCES})
target_include_directories(rs_physx PRIVATE ${PHYSX_INCLUDES})
# (its defines kept to itself: the one game file using it, debris_physx.cpp, gets them by CMakeLists.txt)
target_compile_definitions(rs_physx PRIVATE ${PHYSX_DEFINES})
# PhysX is not our code: its warnings are not ours; it builds without exceptions (its allocator names types by RTTI)
target_compile_options(rs_physx PRIVATE -w -fno-exceptions -fno-strict-aliasing)

# --- Blast: the low level (assets, families, actors, splitting) and its damage shaders ----------------------------
file(GLOB BLAST_SOURCES
    ${BLAST_DIR}/source/sdk/lowlevel/*.cpp
    ${BLAST_DIR}/source/sdk/globals/*.cpp
    ${BLAST_DIR}/source/sdk/common/*.cpp
    ${BLAST_DIR}/source/sdk/extensions/shaders/*.cpp)
add_library(rs_blast STATIC EXCLUDE_FROM_ALL ${BLAST_SOURCES})
target_include_directories(rs_blast PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/cmake/shim
    ${BLAST_DIR}/source/sdk/common ${BLAST_DIR}/source/sdk/lowlevel ${BLAST_DIR}/source/sdk/globals
    ${BLAST_DIR}/source/sdk/extensions/shaders ${BLAST_DIR}/source/shared/NsFoundation/include
    ${BLAST_DIR}/source/shared/NsFoundation/include/platform/windows ${BLAST_DIR}/source/shared/utils
    ${BLAST_DIR}/include/shared/NvFoundation)
set(BLAST_INCLUDES ${BLAST_DIR}/include/lowlevel ${BLAST_DIR}/include/globals ${BLAST_DIR}/include/extensions/shaders
    ${BLAST_DIR}/include/shared/NvFoundation)
target_include_directories(rs_blast PRIVATE ${BLAST_INCLUDES})
target_compile_definitions(rs_blast PRIVATE NDEBUG _CRT_SECURE_NO_WARNINGS)
# (its damage accelerator uses std::pow without <cmath>)
target_compile_options(rs_blast PRIVATE -w -fno-strict-aliasing -include cmath)
