#pragma once

// Visibility buffer: the only geometry pass. One R32UInt texel per pixel, 1 + (visible cluster
// slot << 7 | cluster triangle), see MeshClusters.hlsli; 0 where nothing was drawn. Meshes and
// procedural foliage alike. Every later pass that needs the surface
// rebuilds it here: the triangle's corners are fetched and intersected with the pixel (Burns and
// Hunt 2013, Schied and Dachsbacher 2015), so interpolants and texture gradients are exact.
//
// Include GPUScene.hlsli (with bindings), Common.hlsli, BRDF.hlsli and Lightmaps/LightmapSH.hlsli
// first.
//
// Vertex animation must be reproducible here: the corners are fetched from the mesh buffers, so a
// deform done in a vertex shader would have to be applied again to the three corners.

#define VISBUFFER_EMPTY 0u

uint EncodeVisBuffer(uint ClusterSlot, uint Triangle)
{
    return 1u + ((ClusterSlot << CLUSTER_SLOT_SHIFT) | Triangle);
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Barycentrics

struct VisBufferBarycentrics
{
    float3 Lambda;
    float3 Ddx; // change over one pixel to the right
    float3 Ddy; // change over one pixel down
};

// Perspective-correct barycentrics of a pixel and their one-pixel differences, from the
// clip-space corners. Uses 2D homogeneous rasterisation (Olano and Greer 1997): no division by
// the corners' w, so triangles crossing the camera plane stay exact. The differences match the
// hardware's quad derivatives.
VisBufferBarycentrics ComputeVisBufferBarycentrics(float4 C0, float4 C1, float4 C2, float2 PixelNdc, float2 PixelStepNdc)
{
    const float3 E0 = cross(C1.xyw, C2.xyw);
    const float3 E1 = cross(C2.xyw, C0.xyw);
    const float3 E2 = cross(C0.xyw, C1.xyw);

    const float3 Q  = float3(dot(E0, float3(PixelNdc, 1)), dot(E1, float3(PixelNdc, 1)), dot(E2, float3(PixelNdc, 1)));
    const float3 Qx = Q + float3(E0.x, E1.x, E2.x) * PixelStepNdc.x;
    const float3 Qy = Q + float3(E0.y, E1.y, E2.y) * PixelStepNdc.y;

    VisBufferBarycentrics Result;
    Result.Lambda = Q / dot(Q, 1);
    Result.Ddx    = Qx / dot(Qx, 1) - Result.Lambda;
    Result.Ddy    = Qy / dot(Qy, 1) - Result.Lambda;
    return Result;
}

float  InterpolateVis(float3 W, float  A0, float  A1, float  A2) { return A0 * W.x + A1 * W.y + A2 * W.z; }
float2 InterpolateVis(float3 W, float2 A0, float2 A1, float2 A2) { return A0 * W.x + A1 * W.y + A2 * W.z; }
float3 InterpolateVis(float3 W, float3 A0, float3 A1, float3 A2) { return A0 * W.x + A1 * W.y + A2 * W.z; }
float4 InterpolateVis(float3 W, float4 A0, float4 A1, float4 A2) { return A0 * W.x + A1 * W.y + A2 * W.z; }

///////////////////////////////////////////////////////////////////////////////////////////////
// Lightmaps

// One tile of SampleLightmapSH: four bilinear taps at the B-spline tap centres H0/H1, weighted G0/G1
float3 SampleLightmapSHTile(int Texture, float2 Offset, float2 InvTextureSize, float2 H0, float2 H1, float2 G0, float2 G1)
{
    const float3 S00 = GPUScene::Textures[NonUniformResourceIndex(Texture)].SampleLevel(GPUScene::TextureSampler(Texture), (Offset + float2(H0.x, H0.y)) * InvTextureSize, 0).rgb;
    const float3 S10 = GPUScene::Textures[NonUniformResourceIndex(Texture)].SampleLevel(GPUScene::TextureSampler(Texture), (Offset + float2(H1.x, H0.y)) * InvTextureSize, 0).rgb;
    const float3 S01 = GPUScene::Textures[NonUniformResourceIndex(Texture)].SampleLevel(GPUScene::TextureSampler(Texture), (Offset + float2(H0.x, H1.y)) * InvTextureSize, 0).rgb;
    const float3 S11 = GPUScene::Textures[NonUniformResourceIndex(Texture)].SampleLevel(GPUScene::TextureSampler(Texture), (Offset + float2(H1.x, H1.y)) * InvTextureSize, 0).rgb;
    return G0.y * (G0.x * S00 + G1.x * S10) + G1.y * (G0.x * S01 + G1.x * S11);
}

// Cubic B-spline filtered lightmap tiles, from four bilinear taps per tile (Sigg and Hadwiger,
// GPU Gems 2 ch. 20). Smoother than bilinear: no visible texel grid or diamond pattern at low
// lightmap density. Taps stay inside the tile so neighbouring tiles never bleed in.
void SampleLightmapSH(int Texture, uint AtlasSize, float2 AtlasUV, out float3 Band0, out float3 Direction)
{
    const float2 InvTextureSize = 1.0 / float2(AtlasSize * LIGHTMAP_SH_TILES, AtlasSize);

    const float2 Position = AtlasUV * AtlasSize - 0.5;
    const float2 Base = floor(Position);
    const float2 F = Position - Base;
    const float2 F2 = F * F;
    const float2 F3 = F2 * F;
    const float2 W0 = (1.0 - 3.0 * F + 3.0 * F2 - F3) / 6.0;
    const float2 W1 = (4.0 - 6.0 * F2 + 3.0 * F3) / 6.0;
    const float2 W2 = (1.0 + 3.0 * F + 3.0 * F2 - 3.0 * F3) / 6.0;
    const float2 W3 = F3 / 6.0;
    const float2 G0 = W0 + W1;
    const float2 G1 = W2 + W3;
    // Texel-space tap centres (texel i spans [i, i + 1]).
    const float2 H0 = clamp(Base - 0.5 + W1 / G0, 0.5, AtlasSize - 0.5);
    const float2 H1 = clamp(Base + 1.5 + W3 / G1, 0.5, AtlasSize - 0.5);

    Band0     = SampleLightmapSHTile(Texture, LightmapSHTileOffset(0, AtlasSize), InvTextureSize, H0, H1, G0, G1);
    Direction = LightmapSHDecodeDirection(SampleLightmapSHTile(Texture, LightmapSHTileOffset(1, AtlasSize), InvTextureSize, H0, H1, G0, G1));
}

// Lightmap atlas UV of a mesh vertex (affine, so it can be applied before or after interpolation).
float2 LightmapAtlasUV(GPUSceneMeshCompact Mesh, float2 UV2)
{
    const float4 ScaleOffset = Mesh.LightmapScaleOffset();
    return UV2 * ScaleOffset.xy + ScaleOffset.zw;
}

// Lightmap density view: instances get distinct tints from their square's position in the atlas.
float3 LightmapDensityTint(GPUSceneMeshCompact Mesh)
{
    const uint2 Square = uint2(Mesh.LightmapScaleOffset().zw * Mesh.LightmapAtlasSize() + 0.5);
    const uint  Hash   = Random::Hash(Square.x * 7919u + Square.y * 104729u + Mesh.LightmapTexture() * 15485863u);
    return 0.35 + 0.65 * float3(Hash & 255u, (Hash >> 8) & 255u, (Hash >> 16) & 255u) / 255.0;
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Surface reconstruction

// A visibility buffer texel's surface, rebuilt as the mesh's vertices interpolate across it.
struct VisBufferSurface
{
    uint   MaterialId;

    float3 Position; // world space
    float3 PositionDdx; // change over one pixel to the right
    float3 PositionDdy;

    float3 Normal; // world space vertex frame, interpolated, not normalised
    float3 Tangent;
    float3 Bitangent;
    float3 FaceNormal; // world space, facing the camera

    GPUScene::MaterialCoords Uv1;

    float4 ClipspacePos;
    float4 ClipspacePosPrev;
    float  ViewDepthMotion;
    bool   MotionHistoryValid;
    uint   DecalLayers; // HDecalLayers the mesh receives

    float2 LightmapUV; // atlas UV
    uint   LightmapAtlasSize; // 0 without a lightmap
    int    LightmapTexture; // bindless atlas texture, -1 when not baked
    float3 LightmapTint;
};

VisBufferSurface LoadVisBufferSurface(uint Id, uint2 Pixel, float2 ViewSize)
{
    uint         MeshIndex;
    MeshTriangle Triangle;
    const GPUSceneMeshCompact Mesh = GPUScene::LoadVisBufferMesh(Id, MeshIndex, Triangle);
    const GPUViewCamera CameraCur  = GPUScene::GPUSceneScene[0].CameraCur;
    const GPUViewCamera CameraPrev = GPUScene::GPUSceneScene[0].CameraPrev;

    const float3x3 NormalMatrix      = MeshNormalMatrix(Mesh.Transform);
    const float3x4 PreviousTransform = GPUScene::LoadPreviousTransform(MeshIndex, Mesh);

    float3 World[3];
    float4 Clip[3];
    float3 Motion[3]; // to where it was last frame
    float3 Normal[3];
    float3 Tangent[3];
    float3 Bitangent[3];
    float2 Uv1[3];
    float2 Uv2[3];

    [unroll]
    for (uint Corner = 0; Corner < 3; Corner++)
    {
        const GPUScene::Vertex Vertex = GPUScene::FetchVertex(Triangle, Corner);

        World[Corner]       = mul(Mesh.Transform, float4(Vertex.Position, 1));
        Clip[Corner]        = mul(CameraCur.ViewProjectionMatrix, float4(World[Corner], 1)) * float4(1, -1, 1, 1);
        Motion[Corner]      = mul(PreviousTransform, float4(Vertex.PrevPosition, 1)) - World[Corner];
        Normal[Corner]      = normalize(mul(NormalMatrix, Vertex.Normal));
        Tangent[Corner]     = normalize(mul(NormalMatrix, Vertex.TangentAndSign.xyz));
        Bitangent[Corner]   = cross(Normal[Corner], Tangent[Corner]) * Vertex.TangentAndSign.w;
        Uv1[Corner]         = Vertex.UV;
        Uv2[Corner]         = LightmapAtlasUV(Mesh, Vertex.UV2);
    }

    const float2 PixelNdc     = (float2(Pixel) + 0.5) / ViewSize * 2.0 - 1.0;
    const float2 PixelStepNdc = 2.0 / ViewSize;
    const VisBufferBarycentrics B = ComputeVisBufferBarycentrics(Clip[0], Clip[1], Clip[2], PixelNdc, PixelStepNdc);

    VisBufferSurface Result;
    Result.MaterialId = Mesh.MaterialId();

    Result.Position    = InterpolateVis(B.Lambda, World[0], World[1], World[2]);
    Result.PositionDdx = InterpolateVis(B.Ddx, World[0], World[1], World[2]);
    Result.PositionDdy = InterpolateVis(B.Ddy, World[0], World[1], World[2]);

    Result.Normal    = InterpolateVis(B.Lambda, Normal[0], Normal[1], Normal[2]);
    Result.Tangent   = InterpolateVis(B.Lambda, Tangent[0], Tangent[1], Tangent[2]);
    Result.Bitangent = InterpolateVis(B.Lambda, Bitangent[0], Bitangent[1], Bitangent[2]);

    float3 FaceNormal = normalize(cross(World[1] - World[0], World[2] - World[0]));
    if (dot(FaceNormal, CameraCur.CameraPosition.xyz - World[0]) < 0)
    {
        FaceNormal = -FaceNormal;
    }
    Result.FaceNormal = FaceNormal;

    Result.Uv1 = GPUScene::MaterialCoordsGrad(
        InterpolateVis(B.Lambda, Uv1[0], Uv1[1], Uv1[2]),
        InterpolateVis(B.Ddx, Uv1[0], Uv1[1], Uv1[2]),
        InterpolateVis(B.Ddy, Uv1[0], Uv1[1], Uv1[2]));

    // Both frames from the one point, so that what rounding does to it far from the origin is no
    // motion. A mesh that stands still moves by exactly 0.
    const float4 Position     = float4(Result.Position, 1);
    const float4 PositionPrev = float4(Result.Position + InterpolateVis(B.Lambda, Motion[0], Motion[1], Motion[2]), 1);
    Result.ClipspacePos       = mul(CameraCur.ViewProjectionMatrix, Position) * float4(1, -1, 1, 1);
    Result.ClipspacePosPrev   = mul(CameraPrev.ViewProjectionMatrix, PositionPrev) * float4(1, -1, 1, 1);
    Result.ViewDepthMotion    = mul(CameraCur.ViewMatrix, Position).z - mul(CameraPrev.ViewMatrix, PositionPrev).z;
    Result.MotionHistoryValid = (Mesh.Flags() & GPUSCENE_MESH_FLAG_MOTION_VALID) != 0;
    Result.DecalLayers        = (Mesh.Flags() >> GPUSCENE_MESH_DECAL_LAYERS_SHIFT) & 0xFF;

    Result.LightmapUV        = InterpolateVis(B.Lambda, Uv2[0], Uv2[1], Uv2[2]);
    Result.LightmapAtlasSize = Mesh.LightmapAtlasSize();
    Result.LightmapTexture   = Mesh.LightmapAtlasSize() != 0 ? Mesh.LightmapTexture() : -1;
    Result.LightmapTint      = LightmapDensityTint(Mesh);

    return Result;
}

// Interpolated surface frame: tangent, bitangent, normal (rows)
float3x3 VisBufferTBN(VisBufferSurface Surface)
{
    return float3x3(normalize(Surface.Tangent), normalize(Surface.Bitangent), normalize(Surface.Normal));
}

float3 VisBufferShadingNormal(inout VisBufferSurface Surface, float3 TangentNormal, int MaterialFlags, float3 View)
{
    const bool TwoSided = (MaterialFlags & GPUMATERIAL_FLAG_TWO_SIDED) != 0;

    // Mirror the frame across the triangle plane. Negating the entire frame
    // turns the upward component of bent grass normals down on the back face.
    if (TwoSided && dot(Surface.Normal, Surface.FaceNormal) < 0)
    {
        Surface.Normal    = reflect(Surface.Normal, Surface.FaceNormal);
        Surface.Tangent   = reflect(Surface.Tangent, Surface.FaceNormal);
        Surface.Bitangent = reflect(Surface.Bitangent, Surface.FaceNormal);
    }

    float3 Normal = normalize(mul(TangentNormal, VisBufferTBN(Surface)));

    // At grazing angles a bent or mapped normal can still cross the view
    // horizon. Keep it on the visible side without flipping between lobes.
    if (TwoSided)
    {
        Normal = normalize(Normal + View * max(0.0f, 0.01f - dot(Normal, View)));
    }

    return Normal;
}

// XY is unjittered NDC motion; Z is previous minus current linear view depth. Invalid previous
// geometry has a finite FP16 sentinel. W is unused.
float4 VisBufferVelocity(VisBufferSurface Surface)
{
    const bool PreviousValid = Surface.MotionHistoryValid && Surface.ClipspacePosPrev.w > 0;
    float2 Velocity = 0;

    if (PreviousValid)
    {
        float2 NdcCurrent = Surface.ClipspacePos.xy / Surface.ClipspacePos.w;
        float2 NdcPrev    = Surface.ClipspacePosPrev.xy / Surface.ClipspacePosPrev.w;

        // remove jitter
        NdcCurrent -= GPUScene::GPUSceneScene[0].CameraCur.Jittering  * float2(1, -1);
        NdcPrev    -= GPUScene::GPUSceneScene[0].CameraPrev.Jittering * float2(1, -1);

        Velocity = NdcCurrent - NdcPrev;
    }

    const float DepthMotion = PreviousValid && abs(Surface.ViewDepthMotion) < MOTION_DEPTH_INVALID ? Surface.ViewDepthMotion : MOTION_DEPTH_INVALID;
    return float4(Velocity, DepthMotion, 0);
}

// Baked irradiance / pi for the shading normal, or false without a lightmap
// Irradiance at the normal and at its back (thin transmission), from one fetch of the SH
bool SampleVisBufferLightmap(VisBufferSurface Surface, float3 WorldNormal, out float3 Irradiance, out float3 BackIrradiance)
{
    Irradiance     = 0;
    BackIrradiance = 0;
    if (Surface.LightmapTexture < 0)
    {
        return false;
    }

    float3 Band0, Direction;
    SampleLightmapSH(Surface.LightmapTexture, Surface.LightmapAtlasSize, Surface.LightmapUV, Band0, Direction);
    Irradiance     = EvaluateLightmapSH(Band0, Direction, WorldNormal);
    BackIrradiance = EvaluateLightmapSH(Band0, Direction, -WorldNormal);
    return true;
}

// Lightmap density view: a checker of lightmap texels, tinted per instance; dark grey without one
float3 VisBufferLightmapDensity(VisBufferSurface Surface)
{
    if (Surface.LightmapAtlasSize == 0)
    {
        return float3(0.03, 0.03, 0.03);
    }

    const uint2 Texel = uint2(max(Surface.LightmapUV * Surface.LightmapAtlasSize, 0));
    return Surface.LightmapTint * (((Texel.x + Texel.y) & 1u) != 0 ? 1.0 : 0.55);
}

///////////////////////////////////////////////////////////////////////////////////////////////
// Geometry debug views

// Flat colours that still show the shape: lit from the camera
float3 ShadeDebugColour(float3 Colour, float3 Normal, float3 View)
{
    return Colour * (0.35 + 0.65 * abs(dot(Normal, View)));
}

// LOD drawn: green 0, through yellow and orange to red 3, magenta, blue, cyan, white 7. The mesh
// editor's LOD table uses the same colours (GetMeshLODDebugColour).
float3 VisBufferLODColour(uint Id)
{
    static const float3 Colours[MESH_MAX_LODS] = {
        float3(0.10, 0.70, 0.15), float3(0.80, 0.80, 0.08), float3(0.95, 0.42, 0.05), float3(0.90, 0.18, 0.18),
        float3(0.80, 0.10, 0.80), float3(0.25, 0.40, 1.00), float3(0.05, 0.75, 0.85), float3(0.90, 0.90, 0.90),
    };
    return Colours[GPUScene::LoadVisBufferCluster(Id).y >> MESH_CLUSTER_LOD_SHIFT];
}

// A colour per cluster, slightly different per triangle
float3 VisBufferClusterColour(uint Id)
{
    const uint2 Record   = GPUScene::LoadVisBufferCluster(Id);
    const uint  Hash     = Random::Hash(Record.x * 7919u ^ Random::Hash(Record.y + 1u));
    const uint  Triangle = Random::Hash((Id - 1u) & CLUSTER_TRIANGLE_MASK) & 255u;
    const float3 Colour  = 0.08 + 0.92 * float3(Hash & 255u, (Hash >> 8) & 255u, (Hash >> 16) & 255u) / 255.0;
    return Colour * (0.8 + 0.2 * Triangle / 255.0);
}
