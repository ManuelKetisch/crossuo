# SPDX-License-Identifier: AGPL-3.0-or-later

include(ShaderCross)

set(xuogpu_src
  RenderGPUDevice.h
  RenderGPUDevice.cpp
  RenderGPUExecute.h
  RenderGPUExecute.cpp
  HD2DGpuPipelines.h
  HD2DGpuPipelines.cpp
  DioramaGBuffer.h
  DioramaGBuffer.cpp
  MotionVectorPass.h
  MotionVectorPass.cpp
  DioramaMaterialTable.h
  DioramaMaterialTable.cpp
  DioramaWorldMesh.h
  DioramaWorldMesh.cpp
  DioramaWorldPass.h
  DioramaWorldPass.cpp
  ShadowMapPass.h
  ShadowMapPass.cpp
  FroxelVolumetricFog.h
  FroxelVolumetricFog.cpp
  DioramaAoGiPass.h
  DioramaAoGiPass.cpp
  DeferredPbrLighting.h
  DeferredPbrLighting.cpp
  GpuParticleCompute.h
  GpuParticleCompute.cpp
  IUpscaler.h
  UpscalerRegistry.cpp
  UpscalerFSR.cpp
  UpscalerDLSS.cpp
)

set(xuogpu_extra_deps)
set(xuogpu_generated_include_dir)
set(xuogpu_has_metallib 0)
set(xuogpu_has_diorama_motion_metallib 0)
set(xuogpu_has_diorama_world_metallib 0)
set(xuogpu_has_diorama_lighting_metallib 0)
set(xuogpu_has_diorama_particles_metallib 0)
set(xuogpu_has_diorama_fsr1_metallib 0)

xuo_shadercross_probe(XUO_METAL_SHADERS_READY)
if(XUO_METAL_SHADERS_READY)
  set(_metal_shader_dir "${CMAKE_SOURCE_DIR}/external/gfx/shaders/metal")
  set(_diorama_shader_dir "${CMAKE_CURRENT_SOURCE_DIR}/shaders")
  set(_metal_gen_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")

  # Tier A HD-2D offline Metal shaders (hd2d_world.metal, hd2d_post.metal)
  set(_hd2d_metal_header "${_metal_gen_dir}/hd2d_metal_shaders.h")
  xuo_compile_and_embed_metal_shaders(
    OUTPUT_HEADER "${_hd2d_metal_header}"
    WORK_DIR "${_metal_gen_dir}"
    SHADERS
      "kHD2DWorldMetallib=${_metal_shader_dir}/hd2d_world.metal"
      "kHD2DPostMetallib=${_metal_shader_dir}/hd2d_post.metal"
  )

  # Phase 6 Tier B offline Metal compute shaders (MOD-039 motion_vectors.metal)
  set(_diorama_motion_header "${_metal_gen_dir}/diorama_motion_vectors_metal.h")
  xuo_compile_and_embed_metal_shaders(
    OUTPUT_HEADER "${_diorama_motion_header}"
    WORK_DIR "${_metal_gen_dir}"
    SHADERS
      "kDioramaMotionVectorsMetallib=${_diorama_shader_dir}/motion_vectors.metal"
  )

  # Phase 6 Tier B offline Metal 4-MRT diorama geometry shader (MOD-040 diorama_world.metal)
  set(_diorama_world_header "${_metal_gen_dir}/diorama_world_metal.h")
  xuo_compile_and_embed_metal_shaders(
    OUTPUT_HEADER "${_diorama_world_header}"
    WORK_DIR "${_metal_gen_dir}"
    SHADERS
      "kDioramaWorldMetallib=${_diorama_shader_dir}/diorama_world.metal"
  )

  # Phase 6 Tier B offline Metal shadows, froxel fog & deferred PBR shaders (MOD-041)
  set(_diorama_lighting_header "${_metal_gen_dir}/diorama_lighting_metal.h")
  xuo_compile_and_embed_metal_shaders(
    OUTPUT_HEADER "${_diorama_lighting_header}"
    WORK_DIR "${_metal_gen_dir}"
    SHADERS
      "kDioramaShadowsMetallib=${_diorama_shader_dir}/diorama_shadows.metal"
      "kDioramaFroxelFogMetallib=${_diorama_shader_dir}/froxel_fog.metal"
      "kDioramaAoGiMetallib=${_diorama_shader_dir}/diorama_gtao_gi.metal"
      "kDioramaDeferredPbrMetallib=${_diorama_shader_dir}/deferred_pbr.metal"
  )

  # Phase 6 Tier B offline Metal 100k indirect GPU particle shaders (MOD-042)
  set(_diorama_particles_header "${_metal_gen_dir}/diorama_particles_metal.h")
  xuo_compile_and_embed_metal_shaders(
    OUTPUT_HEADER "${_diorama_particles_header}"
    WORK_DIR "${_metal_gen_dir}"
    SHADERS
      "kDioramaParticlesSimMetallib=${_diorama_shader_dir}/particles_sim.metal"
      "kDioramaParticlesRenderMetallib=${_diorama_shader_dir}/particles_render.metal"
  )

  # Phase 6 Tier B offline Metal pure-SDL_GPU compute FSR 1.0 Pre-AA + EASU + RCAS shaders (MOD-043)
  set(_diorama_fsr1_header "${_metal_gen_dir}/diorama_fsr1_metal.h")
  xuo_compile_and_embed_metal_shaders(
    OUTPUT_HEADER "${_diorama_fsr1_header}"
    WORK_DIR "${_metal_gen_dir}"
    SHADERS
      "kFsr1EasuMetallib=${_diorama_shader_dir}/fsr1_easu.metal"
      "kFsr1RcasMetallib=${_diorama_shader_dir}/fsr1_rcas.metal"
  )

  list(APPEND xuogpu_extra_deps
    "${_hd2d_metal_header}"
    "${_diorama_motion_header}"
    "${_diorama_world_header}"
    "${_diorama_lighting_header}"
    "${_diorama_particles_header}"
    "${_diorama_fsr1_header}"
  )
  set(xuogpu_generated_include_dir "${_metal_gen_dir}")
  set(xuogpu_has_metallib 1)
  set(xuogpu_has_diorama_motion_metallib 1)
  set(xuogpu_has_diorama_world_metallib 1)
  set(xuogpu_has_diorama_lighting_metallib 1)
  set(xuogpu_has_diorama_particles_metallib 1)
  set(xuogpu_has_diorama_fsr1_metallib 1)
endif()

add_library(xuogpu STATIC ${xuogpu_src} ${xuogpu_extra_deps})

target_compile_definitions(xuogpu PUBLIC XUO_SDL_GPU=1)
if(xuogpu_has_metallib)
  target_compile_definitions(xuogpu PRIVATE XUO_HD2D_HAS_METALLIB=1)
endif()
if(xuogpu_has_diorama_motion_metallib)
  target_compile_definitions(xuogpu PRIVATE XUO_DIORAMA_HAS_MOTION_METALLIB=1)
endif()
if(xuogpu_has_diorama_world_metallib)
  target_compile_definitions(xuogpu PRIVATE XUO_DIORAMA_HAS_WORLD_METALLIB=1)
endif()
if(xuogpu_has_diorama_lighting_metallib)
  target_compile_definitions(xuogpu PRIVATE XUO_DIORAMA_HAS_LIGHTING_METALLIB=1)
endif()
if(xuogpu_has_diorama_particles_metallib)
  target_compile_definitions(xuogpu PRIVATE XUO_DIORAMA_HAS_PARTICLES_METALLIB=1)
endif()
if(xuogpu_has_diorama_fsr1_metallib)
  target_compile_definitions(xuogpu PRIVATE XUO_DIORAMA_HAS_FSR1_METALLIB=1)
endif()
target_include_directories(xuogpu PUBLIC
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${XUO_DIR}
  ${COMMON_INCLUDE}
  ${EXTERNALGFX_INCLUDE}
  ${GLM_INCLUDE_DIR}
)
if(xuogpu_generated_include_dir)
  target_include_directories(xuogpu PRIVATE "${xuogpu_generated_include_dir}")
endif()
target_link_libraries(xuogpu PUBLIC
  ${SDL3_LIBRARIES}
  ${GLM_LIBRARIES}
  ${COMMON_PROJECT}
)
