# The vegetation's shaders (sdk/runtime/gpu/shaders/vegetation/*.hlsl) put into the program, as cmake/ParticleShaders.cmake
# does the particles': each constant below is its files one after the other, compiled when the game runs
# (gpu/vegetation.cpp; kClassify and kMossMaterial go into the terrain's pixel shaders, shaders.cpp).
# tools/vegetation_validation/check_shaders.py compiles them all from this list.
set(VEGETATION_SHADER_DIR ${SDK}/runtime/gpu/shaders/vegetation)
set(VEGETATION_SHADERS
    "kHead=VegetationCommon"
    "kBody=VegetationField,VegetationGround,VegetationBiome"
    "kCompute=VegetationWindCS,VegetationDamageCS,VegetationInteractionCS,GrassCanopyCS,VegetationCullCS,VegetationHiZCS,VegetationFieldCS,VegetationScatterCS,VegetationBudgetCS"
    "kGraph=VegetationWorkGraph"
    "kMesh=VegetationMesh"
    "kNear=GrassNearMS"
    "kMedium=GrassMediumMS"
    "kFar=GrassFarMS"
    "kMossLeaf=MossMicroLeafMS"
    "kFlower=FlowerMS"
    "kFern=FernMS"
    "kShrub=ShrubMS"
    "kIvy=IvyMS"
    "kReed=ReedMS"
    "kShell=MossShellMS"
    "kLighting=GrassLightingPS"
    "kMotion=GrassMotionPS"
    "kShellPS=MossShellPS"
    "kGround=VegetationShadowPS"
    "kCaptureHead=VegetationCapture"
    "kClassify=VegetationClassifyPS"
    "kCapture=VegetationCaptureVS"
    "kMossMaterial=MossMaterial"
)
set(VEGETATION_GEN "#pragma once\n// made by cmake/VegetationShaders.cmake from sdk/runtime/gpu/shaders/vegetation: edit those\nnamespace gpu::vegetation::hlsl {\n")
foreach(entry IN LISTS VEGETATION_SHADERS)
    string(REPLACE "=" ";" pair "${entry}")
    list(GET pair 0 name)
    list(GET pair 1 files)
    string(REPLACE "," ";" files "${files}")
    string(APPEND VEGETATION_GEN "inline constexpr const char* ${name} =")
    foreach(f IN LISTS files)
        set(path ${VEGETATION_SHADER_DIR}/${f}.hlsl)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${path})
        file(READ ${path} text)
        string(REPLACE "\r" "" text "${text}")
        string(APPEND VEGETATION_GEN "\n// ${f}.hlsl\nR\"HLSL(${text})HLSL\"")
    endforeach()
    string(APPEND VEGETATION_GEN "\n;\n")
endforeach()
string(APPEND VEGETATION_GEN "}  // namespace gpu::vegetation::hlsl\n")
file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/vegetation_shaders/vegetation_shaders.gen.h CONTENT "${VEGETATION_GEN}" @ONLY)
target_include_directories(RedSkies PRIVATE ${CMAKE_BINARY_DIR}/vegetation_shaders)
