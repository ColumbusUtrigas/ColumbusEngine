#pragma once

#include <Core/Blob.h>
#include <Core/Reflection.h>
#include <Physics/CollisionLayers.h>
#include <Scene/Transform.h>
#include <Math/Vector3.h>
#include <memory>
#include <vector>

#include <btBulletDynamicsCommon.h>

namespace Columbus
{

	enum class ECollisionShape
	{
		None,
		Box,
		Sphere,
		Capsule,
		Cone,
		Cylinder,
		ConvexHull,
		TriMesh,
		Compound,
	};

	enum class ECollisionMotionType
	{
		Static,
		Kinematic,
		Dynamic,
	};

	struct HCollisionShapeDesc
	{
		ECollisionShape Type = ECollisionShape::None;
		Transform LocalTransform;

		float Radius = 0.5f; // Radius is used for Sphere, Cone, Capsule, Cylinder
		float Height = 1.5f; // Height is used for Cone, Capsule, Cylinder
		float Margin = 0.01f; // Collision skin in meters for Bullet convex shapes

		Vector3 Size = Vector3(1, 1, 1); // Size is used for Box

		std::vector<HCollisionShapeDesc> ChildShapes; // only used for Compound
	};

	// settings for the mesh collisions
	struct HCollisionSettings
	{
		ECollisionMotionType MotionType = ECollisionMotionType::Static;
		float   Mass            = 1.0f;
		float   Restitution     = 0.0f;
		float   Friction        = 0.5f;
		float   RollingFriction = 0.0f;
		float   AngularDamping  = 0.2f;
		float   AngularTreshold = 0.25f;
		Vector3 AngularFactor   = Vector3(1, 1, 1);
		float   LinearTreshold  = 0.2f;
		float   LinearDamping   = 0.2f;
		Vector3 LinearFactor    = Vector3(1, 1, 1);
		bool    bEnableCCD      = false;
		float   CCDMotionThreshold = 0.05f;
		float   CCDSweptSphereRadius = 0.02f;

		// What it is, what it collides with, which queries find it (CollisionLayers.h)
		HCollisionFilter Collision;
		// Of a sound passing through it, how much gets through (if it blocks sound): 0 none, 1 all
		float SoundTransmission = 0.6f;

		HCollisionShapeDesc Shape;
	};

	struct Mesh2;

	// Collision of a mesh, cooked from its CPU geometry when the asset is saved, so loading only
	// reads it. All of it is unscaled: every object using the mesh shares it and adds its own scale.
	struct MeshCollisionData
	{
		u32 BuildVersion = 0;      // MeshCollisionBuildVersion when cooked
		u32 SourceVertexCount = 0; // of all primitives when cooked. An in-place edit that keeps the
		u32 SourceIndexCount  = 0; // counts must reset the data (GenerateLightmapUVs)

		Blob TriMeshTree;                // bounding volume tree over the triangles; moved into the shared tree when first used
		std::vector<Vector3> HullPoints; // simplified convex hull; only of a mesh colliding as one
	};

	// A mesh's triangles and their tree, shared by the shapes of every object using the mesh
	struct HCollisionTriMesh;

	// helper functions
	namespace Physics
	{
		using namespace Columbus;
		void CombineAllPointsFromMesh(Columbus::Mesh2* Mesh, std::vector<float>& OutPoints);

		// Brings the mesh's collision data up to date with its geometry; what is current is kept.
		// False: all of it was.
		bool CookMeshCollision(Mesh2& Mesh);

		// The shape may use the mesh's CPU geometry, so it mustn't outlive the mesh. Null for no collision.
		btCollisionShape* CreatePhysicsShapeFromDesc(const HCollisionShapeDesc& Desc, Mesh2* Mesh);
		// With the shapes inside it. After the bodies using it are gone.
		void DestroyPhysicsShape(btCollisionShape* Shape);
	}
}

// reflection declarations
CREFLECT_DECLARE_ENUM  (Columbus::ECollisionShape, "24B03462-DAA7-40E9-B2C2-0858CA66566F");
CREFLECT_DECLARE_ENUM  (Columbus::ECollisionMotionType, "8B65DF4E-3828-4D8C-B4B8-9EEA34734EE5");
CREFLECT_DECLARE_STRUCT(Columbus::HCollisionShapeDesc, 2, "53FBBA2B-82CD-42A0-AE4F-E1B6C2A53409");
CREFLECT_DECLARE_STRUCT(Columbus::MeshCollisionData, 1, "3E0B7A51-6C2F-4D19-A8E4-91D5F27C60B3");
CREFLECT_DECLARE_STRUCT(Columbus::HCollisionSettings,  3, "D64028D3-5872-476F-AB40-F74A0A835B53");
