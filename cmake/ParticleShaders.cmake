# The particle system's shaders (sdk/runtime/gpu/shaders/particles/*.hlsl) put into the program: each constant below is
# its files one after the other, compiled when the game runs (d3d12.cpp ModernSource, volume_fx.cpp). A changed .hlsl
# configures and builds again by itself. tools/particle_validation/check_shaders.py compiles them all from this list.
set(PARTICLE_SHADER_DIR ${SDK}/runtime/gpu/shaders/particles)
set(PARTICLE_SHADERS
    "kHead=ParticleConstants"
    "kNoise=ParticleNoiseCS"
    "kBody=ParticleCommon,ParticleVolume"
    "kSim=ParticleSimCommon,ParticleCompactCS,ParticleCullCS,ParticleEmitCS,ParticleBudgetCS,ParticleRibbonCS,ParticleSpawnCS,ParticleSortCS,ParticleCollisionCS,ParticleSimulateCS"
    "kDraw=ParticleVS,ParticlePS,ParticleQuadPS,ParticleMotionPS,ParticleMeshPS,ParticleCompositePS,ParticleDistortionPS"
    "kFluid=SparseFluidCommon,SparseFluidAllocateCS,SparseFluidAdvectCS,SparseFluidCombustionCS,SparseFluidPressureCS"
    "kVolume=SparseVolumeCommon,SparseVolumeAllocateCS,SparseVolumeInjectCS,VolumeSample,VolumeLightingCS,VolumeIntegrateCS,VolumeTemporalCS"
    "kVolumeDraw=SparseVolumeCommon,VolumeUpsamplePS"
)
set(PARTICLE_GEN "#pragma once\n// made by cmake/ParticleShaders.cmake from sdk/runtime/gpu/shaders/particles: edit those\nnamespace gpu::modern_particles {\n")
foreach(entry IN LISTS PARTICLE_SHADERS)
    string(REPLACE "=" ";" pair "${entry}")
    list(GET pair 0 name)
    list(GET pair 1 files)
    string(REPLACE "," ";" files "${files}")
    string(APPEND PARTICLE_GEN "inline constexpr const char* ${name} =")
    foreach(f IN LISTS files)
        set(path ${PARTICLE_SHADER_DIR}/${f}.hlsl)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${path})
        file(READ ${path} text)
        string(REPLACE "\r" "" text "${text}")
        string(APPEND PARTICLE_GEN "\n// ${f}.hlsl\nR\"HLSL(${text})HLSL\"")
    endforeach()
    string(APPEND PARTICLE_GEN "\n;\n")
endforeach()
string(APPEND PARTICLE_GEN "}  // namespace gpu::modern_particles\n")
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/particle_shaders/particle_shaders.gen.h CONTENT "${PARTICLE_GEN}" @ONLY)
target_include_directories(RedSkies PRIVATE ${CMAKE_BINARY_DIR}/particle_shaders)
