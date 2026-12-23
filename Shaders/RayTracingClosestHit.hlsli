#pragma pack_matrix(row_major)

#include "RayTracingShadowVisibility.hlsli"
#include "Water.hlsli"

float2 BaryLerp(float2 a, float2 b, float2 c, float3 barycentrics)
{
    return a * barycentrics.x + b * barycentrics.y + c * barycentrics.z;
}

float3 BaryLerp(float3 a, float3 b, float3 c, float3 barycentrics)
{
    return a * barycentrics.x + b * barycentrics.y + c * barycentrics.z;
}

float4 BaryLerp(float4 a, float4 b, float4 c, float3 barycentrics)
{
    return a * barycentrics.x + b * barycentrics.y + c * barycentrics.z;
}

[shader("closesthit")]
void ClosestHit(inout RayPayload payload, BuiltInTriangleIntersectionAttributes attrib)
{
#if LIGHTWEIGHT_SHADOW_HITS || USE_SHARC
	if (IsOpaqueShadowRay())
	{
		payload.HitDistance = RayTCurrent();
		return;
	}
#endif

    float3 barycentrics = float3(1.0f - attrib.barycentrics.x - attrib.barycentrics.y, attrib.barycentrics.x, attrib.barycentrics.y);
	
    uint ObjectId = InstanceID();

    GPUSceneMeshCompact Mesh = GPUScene::GPUSceneMeshes[NonUniformResourceIndex(InstanceID())];

    GPUScene::Vertex vert1, vert2, vert3;
    const uint64_t OceanBuffer = GPUScene::GPUSceneScene[0].OceanBuffer;
    const bool IsOcean = OCEAN_SLOT(Mesh.Flags) != 0 && OceanBuffer != 0;
    if (IsOcean)
    {
        // Its waves, in the world already
        LoadOceanTriangle(OceanBuffer, OCEAN_SLOT(Mesh.Flags), PrimitiveIndex(), vert1, vert2, vert3);
        Mesh.Transform    = float4x4(1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1);
        Mesh.NormalMatrix = Mesh.Transform;
    }
    else
    {
        const MeshTriangle Triangle = GPUScene::LoadHitTriangle(Mesh, PrimitiveIndex());
        vert1 = GPUScene::FetchVertex(Triangle, 0);
        vert2 = GPUScene::FetchVertex(Triangle, 1);
        vert3 = GPUScene::FetchVertex(Triangle, 2);
    }

    float2 uv = BaryLerp(vert1.UV, vert2.UV, vert3.UV, barycentrics);
    float3 position1 = mul(Mesh.Transform, float4(vert1.Position, 1)).xyz;
    float3 position2 = mul(Mesh.Transform, float4(vert2.Position, 1)).xyz;
    float3 position3 = mul(Mesh.Transform, float4(vert3.Position, 1)).xyz;

    float3 geometricNormal = normalize(cross(position2 - position1, position3 - position1));

#if USE_SHARC || defined(CACHE_DIFFUSE_MATERIAL_HIT)
    const float3 Normal = dot(geometricNormal, -WorldRayDirection()) < 0 ? -geometricNormal : geometricNormal;
    const GPUMaterialDiffuseData Material = GPUScene::SampleDiffuseMaterial(Mesh.MaterialId, uv);
    payload.Colour = Material.Albedo;

#if USE_SHARC
    const float3 Position = WorldRayOrigin() + WorldRayDirection() * RayTCurrent();
    float3 Lighting;
    QueryCachedDiffuseLighting(Position, Normal, Lighting);
    payload.Colour *= Lighting; // Missing lighting stays black; never invoke hit lighting.

    // Water in a reflection. The cache has none on it, light goes through: it is lit by the sky and mirrors it
    if (Mesh.MaterialId != -1 && GPUScene::GPUSceneMaterials[NonUniformResourceIndex(Mesh.MaterialId)].ShadingMode == MATERIAL_SHADING_WATER)
    {
        const float3 Mirrored = Sky::Atmosphere(Position, reflect(WorldRayDirection(), Normal), normalize(GPUScene::GPUSceneScene[0].SunDirection.xyz), GPUScene::GPUSceneScene[0].Sky, false);
        const float  Fresnel  = 0.02 + 0.98 * pow(1 - saturate(dot(Normal, -WorldRayDirection())), 5);
        payload.Colour = Mirrored * lerp(Material.Albedo, 1.0.xxx, Fresnel);
    }
#endif

    payload.Emissive          = Material.Emissive;
    payload.HitDistance       = RayTCurrent();
    payload.Normal            = Normal;
    payload.ObjectId          = ObjectId;
    payload.RoughnessMetallic = float2(1, 0);

#ifdef PAYLOAD_HAS_GEOMETRIC_NORMAL
    payload.GeometricNormal = Normal;
#endif
#ifdef PAYLOAD_HAS_LAYERS
    payload.Layers       = DefaultMaterialLayers();
    payload.Tangent      = ComputeTangentsFromVector(Normal)[0];
    payload.Bitangent    = ComputeTangentsFromVector(Normal)[1];
    payload.VertexNormal = Normal;
#endif
    return;
#else

    float3x3 normalMatrix = (float3x3)0;
    // filling the matrix by rows
    normalMatrix[0] = Mesh.NormalMatrix[0].xyz;
    normalMatrix[1] = Mesh.NormalMatrix[1].xyz;
    normalMatrix[2] = Mesh.NormalMatrix[2].xyz;
    normalMatrix = transpose(normalMatrix);

    float3 normal = normalize(mul(BaryLerp(vert1.Normal, vert2.Normal, vert3.Normal, barycentrics), normalMatrix));
    float4 tangentAndSign = BaryLerp(vert1.TangentAndSign, vert2.TangentAndSign, vert3.TangentAndSign, barycentrics);
    float3 tangent = normalize(mul(tangentAndSign.xyz, normalMatrix));
    tangent = normalize(tangent - normal * dot(normal, tangent));
    float tangentSign = tangentAndSign.w >= 0.0 ? 1.0 : -1.0;
    float3 bitangent = normalize(cross(normal, tangent)) * tangentSign;

    int matid = Mesh.MaterialId;

#ifdef PAYLOAD_HAS_RAY_CONE
    // texture detail from the ray's footprint (GPUScene.hlsli MaterialCoordsRayCone); without a cone
    // (GI, probes) the finest resident mip, and no streaming feedback
    GPUScene::TextureFeedbackSet((payload.Feedback & 1u) != 0);
    const float3x4 ObjectToWorld = ObjectToWorld3x4();
    GPUScene::MaterialCoords Coords = GPUScene::MaterialCoordsRayCone(uv, payload.ConeWidth + payload.ConeSpread * RayTCurrent(), WorldRayDirection(),
        mul(ObjectToWorld, float4(vert1.Position, 1)), mul(ObjectToWorld, float4(vert2.Position, 1)), mul(ObjectToWorld, float4(vert3.Position, 1)),
        vert1.UV, vert2.UV, vert3.UV);
    GPUMaterialSampledData Material = GPUScene::SampleMaterial(matid, Coords);
#else
    GPUMaterialSampledData Material = GPUScene::SampleMaterial(matid, uv);
#endif
    float3x3 TBN = float3x3(tangent, bitangent, normal);
    float3 shadingNormal = normalize(mul(Material.Normal, TBN));

    if (dot(geometricNormal, -WorldRayDirection()) < 0.0)
    {
        geometricNormal = -geometricNormal;
        normal = -normal;
        shadingNormal = -shadingNormal;
        tangent = -tangent;
        bitangent = -bitangent;
    }

    if (dot(shadingNormal, geometricNormal) < 0.0)
    {
        shadingNormal = geometricNormal;
    }

    payload.Colour = Material.Albedo;
    payload.Emissive = Material.Emissive;
    payload.HitDistance = RayTCurrent();
    payload.Normal = shadingNormal;
#ifdef PAYLOAD_HAS_GEOMETRIC_NORMAL
    payload.GeometricNormal = geometricNormal;
#endif
    payload.ObjectId = ObjectId;
    payload.RoughnessMetallic = float2(Material.Roughness, Material.Metallic);
#ifdef PAYLOAD_HAS_ALPHA_MASK
    payload.Alpha = Material.Alpha;
    payload.ShadingMode = Material.ShadingMode;
    payload.AlphaCutoff = Material.AlphaCutoff;
#endif
#ifdef PAYLOAD_HAS_LAYERS
    payload.Layers       = Material.Layers;
    payload.Tangent      = IsOcean ? float3(uv.x, 0, uv.y) : tangent; // the ocean's place at rest
    payload.Bitangent    = bitangent;
    payload.VertexNormal = normal;
#endif
    
#ifdef CLOSEST_HIT_REPORT_FACE
    payload.IsFrontFace = HitKind() == HIT_KIND_TRIANGLE_FRONT_FACE;
#endif
#endif
}
