file(GLOB_RECURSE SHADER_SOURCES *.hlsl *.glsl *.hlsli)
file(GLOB_RECURSE SHADER_HEADERS CONFIGURE_DEPENDS *.hlsli ../Lib/SHARC/include/*.h)
set_source_files_properties(
    RadianceCache/RadianceCacheTrace.hlsl
    RadianceCache/RadianceCacheResolve.hlsl
    RadianceCache/RadianceCacheVisualise.hlsl
    PROPERTIES NATIVE_16BIT_TYPES ON
)
set_source_files_properties(
    RayTracedReflections/RayTraceReflections.hlsl
    RayTracedGlobalIllumination/RayTracedGI.hlsl
    VolumetricFog/FogAirSun.hlsl
    VolumetricFog/FogSky.hlsl
    PROPERTIES NATIVE_16BIT_TYPES_CONDITION USE_SHARC
)
group_files_by_directory(SRCS ${SHADER_SOURCES})

# disable visual studio's default shader compilation that fails my thing
set_source_files_properties(SOURCE ${SHADER_SOURCES} PROPERTIES VS_SETTINGS "ExcludedFromBuild=true")

compile_shader_hlsl(Tonemap.hlsl main:vs,main:ps SHADER_BINARIES)
compile_shader_hlsl(ComputeColourGradingLUT.hlsl main:cs SHADER_BINARIES)

compile_shader_hlsl(RadianceCache/RadianceCacheTrace.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES)
compile_shader_hlsl(RadianceCache/RadianceCacheResolve.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RadianceCache/RadianceCacheVisualise.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES)

compile_shader_hlsl(RayTracedShadows/DenoiserShadowsPrepare.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedShadows/DenoiserShadowsTileClassification.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedShadows/DenoiserShadowsFilter.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedShadows/DenoiserShadowsArgs.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(RayTracedShadows/RayTraceShadows.hlsl RayGen:rgen,Miss:rmiss,AnyHit:rahit,ClosestHit:rchit SHADER_BINARIES FUSED 0 1 PACKED 0 1)


compile_shader_hlsl_permutation_ranges(RayTracedReflections/RayTraceReflections.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES USE_SHARC 0 1)
compile_shader_hlsl_permutation_ranges(RayTracedReflections/ScreenTraceDepth.hlsl main:cs SHADER_BINARIES FROM_DEPTH 0 1)
compile_shader_hlsl(RayTracedReflections/ScreenTraceReflections.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedReflections/ScreenTraceMisses.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedReflections/ReflectionsCombine.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedReflections/ReflectionsBlend.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedReflections/ReflectionsBlur.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedReflections/ReflectionsAverage.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(ReflectionCaptures/ReflectionCaptureBake.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES)
compile_shader_hlsl(ReflectionCaptures/ReflectionCaptureConvolve.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(ReflectionCaptures/ReflectionCaptureBall.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES)

compile_shader_hlsl_permutation_ranges(RayTracedGlobalIllumination/RayTracedGI.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES USE_SHARC 0 1)
compile_shader_hlsl(RayTracedGlobalIllumination/Downsample.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(RayTracedGlobalIllumination/Upsample.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(RayTracedGlobalIllumination/Spatial.hlsl main:cs SHADER_BINARIES WATER_LIGHT 0 1)
compile_shader_hlsl(RayTracedGlobalIllumination/Temporal.hlsl main:cs SHADER_BINARIES)

compile_shader_hlsl_permutation_ranges(TiledLightsPrepare.hlsl main:cs SHADER_BINARIES WATER 0 1)
compile_shader_hlsl(MemsetTexture.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(DeformMesh.hlsl main:cs SHADER_BINARIES PASS 0 1)

compile_shader_glsl(FSR1/FSR1CS.glsl main:cs SHADER_BINARIES)
compile_shader_glsl(FSR1/FSR1PS.glsl main:vs,main:ps SHADER_BINARIES)

compile_shader_hlsl(Lightmaps/LightmapBakeTrace.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(Lightmaps/LightmapBake.hlsl main:cs SHADER_BINARIES MODE 0 5)

compile_shader_hlsl(IrradianceVolume/IrradianceVolumeTrace.hlsl RGS:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES)
compile_shader_hlsl(IrradianceVolume/IrradianceVolumeRelocateClassify.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(IrradianceVolume/IrradianceVolumeApply.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(IrradianceVolume/IrradianceVolumeVisualise.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES)

# Opaque depth draws have no fragment stage; both variants share vertex/coverage code.
compile_shader_hlsl_permutation_ranges(ShadowDepth.hlsl VSMain:vs,PSMain:ps:ALPHA_MASKED=1 SHADER_BINARIES ALPHA_MASKED 0 1 CLUSTERS 0 1)
compile_shader_hlsl_permutation_ranges(ClusterCulling.hlsl main:cs SHADER_BINARIES PASS 0 4)
compile_shader_hlsl_permutation_ranges(HZB.hlsl main:cs SHADER_BINARIES PASS 0 1)
compile_shader_hlsl_permutation_ranges(VisibilityBufferPass.hlsl VSMain:vs,PSMain:ps SHADER_BINARIES ALPHA_MASKED 0 1 OVERDRAW_STATS 0 1)
compile_shader_hlsl_permutation_ranges(Foliage/FoliageGenerate.hlsl main:cs SHADER_BINARIES FINALIZE 0 1)
compile_shader_hlsl_permutation_ranges(ThinGBuffer.hlsl main:cs SHADER_BINARIES GEOMETRIC_NORMALS 0 1 FRONT_SURFACE 0 1)
compile_shader_hlsl(ForwardTransparent.hlsl VSMain:vs,PSMain:ps SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(WaterSurface.hlsl VSMain:vs,PSMain:ps SHADER_BINARIES FRONT_PASS 0 2)
compile_shader_hlsl_permutation_ranges(WaterShading.hlsl main:cs SHADER_BINARIES LOCAL_LIGHTS 0 1)
compile_shader_hlsl_permutation_ranges(WaterWaves.hlsl main:cs SHADER_BINARIES WAVES_PASS 0 5 WAVES_SHAPE 0 1)
compile_shader_hlsl_permutation_ranges(WaterOcean.hlsl main:cs SHADER_BINARIES OCEAN_PASS 0 1)
compile_shader_hlsl(WaterMapTrace.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(RefractionBlur.hlsl main:cs SHADER_BINARIES BLUR_KERNEL 0 3)
compile_shader_hlsl(Particles.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES)
compile_shader_hlsl(Sky.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES)
compile_shader_hlsl(SkyLut.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(Clouds.hlsl main:cs SHADER_BINARIES CLOUD_PASS 0 2)
compile_shader_hlsl_permutation_ranges(VolumetricFog/FogGrid.hlsl main:cs SHADER_BINARIES FOG_PASS 0 5)
compile_shader_hlsl(VolumetricFog/FogAirSun.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES)
compile_shader_hlsl(VolumetricFog/FogLight.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(VolumetricFog/FogSky.hlsl RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES USE_SHARC 0 1)
compile_shader_hlsl_permutation_ranges(VolumetricFog/FogApply.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES GLOW 0 1)
compile_shader_hlsl(TAA.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl(Debug.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES)
compile_shader_hlsl(UI.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(Visualisation.hlsl Vertex:vs,Pixel:ps SHADER_BINARIES TILED_LIGHTS 0 1)
compile_shader_hlsl(ContactShadows/ContactShadowsSun.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(ShadingClassify.hlsl main:cs SHADER_BINARIES USE_TILED_LIGHTS 0 1)
compile_shader_hlsl(TextureFeedback.hlsl main:cs SHADER_BINARIES)
compile_shader_hlsl_permutation_ranges(ShadingPass.hlsl main:cs SHADER_BINARIES USE_TILED_LIGHTS 0 1 SHADING_TIER 0 2 HEAVY_LIGHTS 0 1 DECALS 0 1)
compile_shader_hlsl(PathTrace.hlsl   RayGen:rgen,Miss:rmiss,ClosestHit:rchit SHADER_BINARIES)

add_custom_target(Shaders DEPENDS ${SHADER_BINARIES} SOURCES ${SHADER_SOURCES})
set_target_properties(Shaders PROPERTIES FOLDER "Engine")

# Binaries of shaders that were renamed or deleted are pruned, and the target directory is mirrored
# rather than copied over, so stale shaders never ship or load.
string(REPLACE ";" "\n" SHADER_BINARIES_LINES "${SHADER_BINARIES}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/ShaderBinaries.txt" "${SHADER_BINARIES_LINES}\n")

add_custom_command(TARGET Shaders POST_BUILD
	COMMAND ${CMAKE_COMMAND} "-DDIR=${SPIRV_OUTPUT_DIR}" "-DLIST_FILE=${CMAKE_CURRENT_BINARY_DIR}/ShaderBinaries.txt" -P "${CMAKE_CURRENT_SOURCE_DIR}/../Tools/PruneFiles.cmake"
	COMMAND ${CMAKE_COMMAND} -E echo "Copying compiled shaders into target directory"
	COMMAND ${CMAKE_COMMAND} -E remove_directory "${BINARIES_DIR}/$<CONFIG>/PrecompiledShaders/"
	COMMAND ${CMAKE_COMMAND} -E copy_directory "${BINARIES_DIR}/PrecompiledShaders/" "${BINARIES_DIR}/$<CONFIG>/PrecompiledShaders/"
)
