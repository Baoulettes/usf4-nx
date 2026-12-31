# Compilateur de shaders embarqué (XenosRecomp + glslang). Nécessite ENABLE_HLSL et ENABLE_OPT côté SDK.
set(_root "${CMAKE_CURRENT_SOURCE_DIR}/..")
set(_gen "${CMAKE_CURRENT_BINARY_DIR}/generated-shader-compiler")
set(_common "${_root}/shaders/XenosRecomp/shader_common.h")
file(READ "${_common}" _hex HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," _hex "${_hex}")
file(CONFIGURE OUTPUT "${_gen}/usf4_shader_common.inc"
     CONTENT "static const unsigned char kShaderCommon[] = {${_hex}};\n" @ONLY)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_common}")

find_package(ZLIB REQUIRED)
add_library(usf4_shader_compiler STATIC
    src/me/native/usf4_shader_compile.cpp
    "${_root}/shaders/XenosRecomp/shader_recompiler.cpp"
    "${REXSDK_DIR}/thirdparty/glslang/StandAlone/ResourceLimits.cpp")
target_compile_features(usf4_shader_compiler PRIVATE cxx_std_20)
target_compile_definitions(usf4_shader_compiler PRIVATE MASSEFFECT_RECOMP FMT_HEADER_ONLY XXH_INLINE_ALL)
target_compile_options(usf4_shader_compiler PRIVATE -w -fexceptions -frtti
    "SHELL:-include ${_root}/shaders/XenosRecomp/pch_min.h")
target_include_directories(usf4_shader_compiler PRIVATE
    "${_gen}" "${_root}/shaders" "${_root}/shaders/XenosRecomp"
    "${REXSDK_DIR}/thirdparty/glslang" "${REXSDK_DIR}/thirdparty/fmt/include" "${REXSDK_DIR}/thirdparty/xxHash")
target_link_libraries(usf4_shader_compiler PRIVATE glslang SPIRV)

target_sources(usf4 PRIVATE src/me/native/usf4_shader_build.cpp)
target_link_libraries(usf4 PRIVATE usf4_shader_compiler ZLIB::ZLIB)
