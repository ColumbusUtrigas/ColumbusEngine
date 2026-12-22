#include <Physics/Rigidbody.h>
#include "Profiling/Profiling.h"
#include <Graphics/Mesh.h>
#include <System/Log.h>

#include <BulletCollision/CollisionShapes/btScaledBvhTriangleMeshShape.h>
#include <BulletCollision/CollisionShapes/btShapeHull.h>
#include <BulletCollision/NarrowPhaseCollision/btRaycastCallback.h>

#include <mutex>
#include <shared_mutex>

namespace Columbus
{
	static const char* GetBulletShapeTypeName(int ShapeType)
	{
		switch (ShapeType)
		{
		case BOX_SHAPE_PROXYTYPE: return "Box";
		case SPHERE_SHAPE_PROXYTYPE: return "Sphere";
		case CAPSULE_SHAPE_PROXYTYPE: return "Capsule";
		case CONE_SHAPE_PROXYTYPE: return "Cone";
		case CYLINDER_SHAPE_PROXYTYPE: return "Cylinder";
		case CONVEX_HULL_SHAPE_PROXYTYPE: return "ConvexHull";
		case TRIANGLE_MESH_SHAPE_PROXYTYPE: return "TriangleMesh";
		case SCALED_TRIANGLE_MESH_SHAPE_PROXYTYPE: return "ScaledTriangleMesh";
		case FAST_CONCAVE_MESH_PROXYTYPE: return "TriangleMesh"; // CollisionMeshShape
		case COMPOUND_SHAPE_PROXYTYPE: return "Compound";
		default: return "Unknown";
		}
	}

	Rigidbody::Rigidbody(btCollisionShape* InShape)
	{
		btDefaultMotionState* MotionState = new btDefaultMotionState(btTransform(btQuaternion(0, 0, 0, 1), btVector3(0, 0, 0)));
		mRigidbody = new btRigidBody(btRigidBody::btRigidBodyConstructionInfo(1, MotionState, InShape, btVector3(0, 0, 0)));

		SetAngularDamping(AngularDamping);
		SetLinearDamping(LinearDamping);
		SetAngularTreshold(AngularTreshold);
		SetLinearTreshold(LinearTreshold);

		SetMotionType(MotionType);
	}

	void Rigidbody::SetCollisionSettings(const HCollisionSettings& Settings)
	{
		SetMass(Settings.Mass);
		SetRestitution(Settings.Restitution);
		SetFriction(Settings.Friction);
		SetRollingFriction(Settings.RollingFriction);
		SetAngularDamping(Settings.AngularDamping);
		SetAngularTreshold(Settings.AngularTreshold);
		SetAngularFactor(Settings.AngularFactor);
		SetLinearTreshold(Settings.LinearTreshold);
		SetLinearDamping(Settings.LinearDamping);
		SetLinearFactor(Settings.LinearFactor);
		SetCCD(Settings.bEnableCCD, Settings.CCDMotionThreshold, Settings.CCDSweptSphereRadius);
		SetMotionType(Settings.MotionType);
		SetCollisionFilter(ResolveCollisionFilter(Settings.Collision, Settings.MotionType));
	}

	void Rigidbody::Activate()
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
		}
	}

	void Rigidbody::ApplyCentralForce(Vector3 Force)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
			mRigidbody->applyCentralForce(btVector3(Force.X, Force.Y, Force.Z));
		}
	}

	void Rigidbody::ApplyCentralImpulse(Vector3 Impulse)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
			mRigidbody->applyCentralImpulse(btVector3(Impulse.X, Impulse.Y, Impulse.Z));
		}
	}

	void Rigidbody::ApplyForce(Vector3 Force, Vector3 RelPos)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
			mRigidbody->applyForce(btVector3(Force.X, Force.Y, Force.Z), btVector3(RelPos.X, RelPos.Y, RelPos.Z));
		}
	}

	void Rigidbody::ApplyImpulse(Vector3 Impulse, Vector3 RelPos)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
			mRigidbody->applyImpulse(btVector3(Impulse.X, Impulse.Y, Impulse.Z), btVector3(RelPos.X, RelPos.Y, RelPos.Z));
		}
	}

	void Rigidbody::ApplyTorque(Vector3 Torque)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
			mRigidbody->applyTorque(btVector3(Torque.X, Torque.Y, Torque.Z));
		}
	}

	void Rigidbody::ApplyTorqueImpulse(Vector3 Torque)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
			mRigidbody->applyTorqueImpulse(btVector3(Torque.X, Torque.Y, Torque.Z));
		}
	}

	void Rigidbody::SetMotionType(ECollisionMotionType InMotionType)
	{
		if (mRigidbody != nullptr)
		{
			MotionType = InMotionType;

			int Flags = mRigidbody->getCollisionFlags();
			Flags &= ~btCollisionObject::CF_STATIC_OBJECT;
			Flags &= ~btCollisionObject::CF_KINEMATIC_OBJECT;

			if (MotionType == ECollisionMotionType::Static)
			{
				mRigidbody->setMassProps(0, btVector3(0, 0, 0));
				mRigidbody->setCollisionFlags(Flags | btCollisionObject::CF_STATIC_OBJECT);
				SetAngularVelocity(Vector3(0, 0, 0));
				SetLinearVelocity(Vector3(0, 0, 0));
			}
			else if (MotionType == ECollisionMotionType::Kinematic)
			{
				mRigidbody->setMassProps(0, btVector3(0, 0, 0));
				mRigidbody->setCollisionFlags(Flags | btCollisionObject::CF_KINEMATIC_OBJECT);
				mRigidbody->setActivationState(DISABLE_DEACTIVATION);
				SetAngularVelocity(Vector3(0, 0, 0));
				SetLinearVelocity(Vector3(0, 0, 0));
			}
			else
			{
				mRigidbody->setCollisionFlags(Flags);
				SetMass(Mass);
				mRigidbody->setActivationState(ACTIVE_TAG);
				mRigidbody->activate();
			}

			mRigidbody->updateInertiaTensor();
		}
	}

	void Rigidbody::SetTransform(Transform InTransform)
	{
		// Things tell their bodies their place at every update; nothing else moves static ones
		const Quaternion& A = InTransform.Rotation;
		const Quaternion& B = Trans.Rotation;
		if (CollisionWorld != nullptr && MotionType == ECollisionMotionType::Static && InTransform.Position == Trans.Position && InTransform.Scale == Trans.Scale
			&& A.X == B.X && A.Y == B.Y && A.Z == B.Z && A.W == B.W)
			return;

		if (mRigidbody != nullptr)
		{
			btTransform bTrans;
			Vector3 pos = InTransform.Position;

			Quaternion Q = InTransform.Rotation;
			btQuaternion bQuat(-Q.X, -Q.Y, -Q.Z, Q.W);
			btVector3 scale = btVector3(InTransform.Scale.X, InTransform.Scale.Y, InTransform.Scale.Z);

			bTrans.setOrigin(btVector3(pos.X, pos.Y, pos.Z));
			bTrans.setRotation(bQuat);

			//if (mRigidbody->isKinematicObject())
			mRigidbody->setWorldTransform(bTrans);
			if (mRigidbody->getMotionState() != nullptr)
			{
				mRigidbody->getMotionState()->setWorldTransform(bTrans);
			}
			mRigidbody->proceedToTransform(bTrans);

			mRigidbody->getCollisionShape()->setLocalScaling(scale);

			Trans = InTransform;

			// the world only keeps those of active bodies up to date itself
			if (CollisionWorld != nullptr)
				CollisionWorld->updateSingleAabb(mRigidbody);
		}
	}

	void Rigidbody::SetMass(float InMass)
	{
		if (mRigidbody != nullptr)
		{
			Mass = InMass;
			
			if (MotionType == ECollisionMotionType::Dynamic)
			{
				btVector3 Inertia;
				mRigidbody->getCollisionShape()->calculateLocalInertia(InMass, Inertia);
				mRigidbody->setMassProps(InMass, Inertia);
				mRigidbody->updateInertiaTensor();
			}
		}
	}

	void Rigidbody::SetRestitution(float InRestitution)
	{
		if (mRigidbody != nullptr)
		{
			Restitution = InRestitution;
			mRigidbody->setRestitution(InRestitution);
		}
	}

	void Rigidbody::SetFriction(float InFriction)
	{
		if (mRigidbody != nullptr)
		{
			Friction = InFriction;
			mRigidbody->setFriction(InFriction);
		}
	}

	void Rigidbody::SetRollingFriction(float InFriction)
	{
		if (mRigidbody != nullptr)
		{
			RollingFriction = InFriction;
			mRigidbody->setRollingFriction(InFriction);
		}
	}

	void Rigidbody::SetAngularDamping(float InDamping)
	{
		if (mRigidbody != nullptr)
		{
			AngularDamping = InDamping;
			mRigidbody->setDamping(LinearDamping, AngularDamping);
		}
	}

	void Rigidbody::SetAngularTreshold(float InTreshold)
	{
		if (mRigidbody != nullptr)
		{
			AngularTreshold = InTreshold;
			mRigidbody->setSleepingThresholds(LinearTreshold, AngularTreshold);
		}
	}

	void Rigidbody::SetAngularFactor(Vector3 InFactor)
	{
		if (mRigidbody != nullptr)
		{
			AngularFactor = InFactor;
			mRigidbody->setAngularFactor(btVector3(InFactor.X, InFactor.Y, InFactor.Z));
		}
	}

	void Rigidbody::SetAngularVelocity(Vector3 Velocity)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
			mRigidbody->setAngularVelocity(btVector3(Math::Radians(Velocity.X), Math::Radians(Velocity.Y), Math::Radians(Velocity.Z)));
		}
	}

	void Rigidbody::SetLinearDamping(float InDamping)
	{
		if (mRigidbody != nullptr)
		{
			LinearDamping = InDamping;
			mRigidbody->setDamping(LinearDamping, AngularDamping);
		}
	}

	void Rigidbody::SetLinearTreshold(float InTreshold)
	{
		if (mRigidbody != nullptr)
		{
			LinearTreshold = InTreshold;
			mRigidbody->setSleepingThresholds(LinearTreshold, AngularTreshold);
		}
	}

	void Rigidbody::SetLinearFactor(Vector3 InFactor)
	{
		if (mRigidbody != nullptr)
		{
			LinearFactor = InFactor;
			mRigidbody->setLinearFactor(btVector3(InFactor.X, InFactor.Y, InFactor.Z));
		}
	}

	void Rigidbody::SetLinearVelocity(Vector3 Velocity)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->activate();
			mRigidbody->setLinearVelocity(btVector3(Velocity.X, Velocity.Y, Velocity.Z));
		}
	}

	void Rigidbody::SetCCD(bool bInEnableCCD, float InMotionThreshold, float InSweptSphereRadius)
	{
		if (mRigidbody != nullptr)
		{
			bEnableCCD = bInEnableCCD;
			CCDMotionThreshold = InMotionThreshold;
			CCDSweptSphereRadius = InSweptSphereRadius;

			if (bEnableCCD)
			{
				btCollisionShape* Shape = mRigidbody->getCollisionShape();
				if (Shape != nullptr && !Shape->isConvex())
				{
					Log::Error("[Physics] CCD is enabled on a non-convex Bullet shape (%s, type %i). Bullet CCD motion clamping will not run for this body.",
						GetBulletShapeTypeName(Shape->getShapeType()), Shape->getShapeType());
				}

				mRigidbody->setCcdMotionThreshold(CCDMotionThreshold);
				mRigidbody->setCcdSweptSphereRadius(CCDSweptSphereRadius);
			}
			else
			{
				mRigidbody->setCcdMotionThreshold(0.0f);
				mRigidbody->setCcdSweptSphereRadius(0.0f);
			}
		}
	}

	void Rigidbody::SetGravity(Vector3 Gravity)
	{
		if (mRigidbody != nullptr)
		{
			mRigidbody->setGravity(btVector3(Gravity.X, Gravity.Y, Gravity.Z));
			mRigidbody->applyGravity();
		}
	}

	bool Rigidbody::IsStatic() const
	{
		return MotionType == ECollisionMotionType::Static;
	}

	bool Rigidbody::IsKinematic() const
	{
		return MotionType == ECollisionMotionType::Kinematic;
	}

	bool Rigidbody::IsDynamic() const
	{
		return MotionType == ECollisionMotionType::Dynamic;
	}

	ECollisionMotionType Rigidbody::GetMotionType() const
	{
		return MotionType;
	}

	Transform Rigidbody::GetTransform() const
	{
		Transform Result;

		if (mRigidbody != nullptr)
		{
			btTransform bTrans;

			bTrans = mRigidbody->getWorldTransform();
			//mRigidbody->getMotionState()->getWorldTransform(bTrans);

			Result.Position = Vector3(bTrans.getOrigin().getX(), bTrans.getOrigin().getY(), bTrans.getOrigin().getZ());
			Result.Rotation = Quaternion(-bTrans.getRotation().getX(), -bTrans.getRotation().getY(), -bTrans.getRotation().getZ(), bTrans.getRotation().getW());
			Result.Scale = Trans.Scale;
			Result.Update();

			(Transform)this->Trans = Result;
		}

		return Result;
	}

	float Rigidbody::GetMass() const
	{
		return Mass;
	}

	float Rigidbody::GetRestitution() const
	{
		return Restitution;
	}

	float Rigidbody::GetFriction() const
	{
		return Friction;
	}

	float Rigidbody::GetRollingFriction() const
	{
		return RollingFriction;
	}

	float Rigidbody::GetAngularDamping() const
	{
		return AngularDamping;
	}

	float Rigidbody::GetAngularTreshold() const
	{
		return AngularTreshold;
	}

	Vector3 Rigidbody::GetAngularFactor() const
	{
		return AngularFactor;
	}

	Vector3 Rigidbody::GetAngularVelocity() const
	{
		if (mRigidbody != nullptr)
		{
			btVector3 Velocity = mRigidbody->getAngularVelocity();
			return Vector3(Velocity.getX(), Velocity.getY(), Velocity.getZ());
		}

		return Vector3(0, 0, 0);
	}

	float Rigidbody::GetLinearDamping() const
	{
		return LinearDamping;
	}

	float Rigidbody::GetLinearTreshold() const
	{
		return LinearTreshold;
	}

	Vector3 Rigidbody::GetLinearFactor() const
	{
		return LinearFactor;
	}

	Vector3 Rigidbody::GetLinearVelocity() const
	{
		if (mRigidbody != nullptr)
		{
			btVector3 Velocity = mRigidbody->getLinearVelocity();
			return Vector3(Velocity.getX(), Velocity.getY(), Velocity.getZ());
		}

		return Vector3(0, 0, 0);
	}

	Vector3 Rigidbody::GetGravity() const
	{
		if (mRigidbody != nullptr)
		{
			btVector3 Gravity = mRigidbody->getGravity();
			return Vector3(Gravity.getX(), Gravity.getY(), Gravity.getZ());
		}

		return Vector3(0, 0, 0);
	}

	Rigidbody::~Rigidbody()
	{
		delete mRigidbody->getMotionState();
		delete mRigidbody;
	}

}

// helper functions
namespace Columbus::Physics
{

	using namespace Columbus;

	void CombineAllPointsFromMesh(Mesh2* Mesh, std::vector<float>& OutPoints)
	{
		for (const MeshPrimitive& Prim : Mesh->Primitives)
		{
			for (const Vector3& Vert : Prim.CPU.Vertices)
			{
				OutPoints.push_back(Vert.X);
				OutPoints.push_back(Vert.Y);
				OutPoints.push_back(Vert.Z);
			}
		}
	}

	// ---- Cooked mesh collision ----------------------------------------------------------------

	static constexpr u32 MeshCollisionBuildVersion = 1;

	// Bullet's quantised tree, saved without the pointers its own serialisation leaves in
	class CollisionTree : public btOptimizedBvh
	{
		struct SavedHeader
		{
			float BoundsMin[3];
			float BoundsMax[3];
			float Quantization[3];
			i32   NodeCount;
			i32   SubtreeCount;
		};

		struct SavedSubtree
		{
			u16 BoundsMin[3];
			u16 BoundsMax[3];
			i32 RootNode;
			i32 Size;
		};

		static_assert(sizeof(btQuantizedBvhNode) == 16);
	public:
		void Save(Blob& Out) const
		{
			SavedHeader Header{};
			for (int i = 0; i < 3; i++)
			{
				Header.BoundsMin[i]    = m_bvhAabbMin[i];
				Header.BoundsMax[i]    = m_bvhAabbMax[i];
				Header.Quantization[i] = m_bvhQuantization[i];
			}
			Header.NodeCount    = m_curNodeIndex;
			Header.SubtreeCount = m_SubtreeHeaders.size();

			const size_t NodesSize = size_t(Header.NodeCount) * sizeof(btQuantizedBvhNode);
			Out.Clear();
			Out.Bytes.resize(sizeof(Header) + NodesSize + size_t(Header.SubtreeCount) * sizeof(SavedSubtree));
			u8* Bytes = Out.Data();
			memcpy(Bytes, &Header, sizeof(Header));
			memcpy(Bytes + sizeof(Header), &m_quantizedContiguousNodes[0], NodesSize);
			for (int i = 0; i < Header.SubtreeCount; i++)
			{
				const btBvhSubtreeInfo& Subtree = m_SubtreeHeaders[i];
				SavedSubtree Saved{};
				memcpy(Saved.BoundsMin, Subtree.m_quantizedAabbMin, sizeof(Saved.BoundsMin));
				memcpy(Saved.BoundsMax, Subtree.m_quantizedAabbMax, sizeof(Saved.BoundsMax));
				Saved.RootNode = Subtree.m_rootNodeIndex;
				Saved.Size     = Subtree.m_subtreeSize;
				memcpy(Bytes + sizeof(Header) + NodesSize + i * sizeof(Saved), &Saved, sizeof(Saved));
			}
		}

		bool Load(const Blob& In)
		{
			SavedHeader Header;
			if (In.Size() < sizeof(Header))
				return false;
			memcpy(&Header, In.Data(), sizeof(Header));
			if (Header.NodeCount <= 0 || Header.SubtreeCount <= 0)
				return false;

			const size_t NodesSize = size_t(Header.NodeCount) * sizeof(btQuantizedBvhNode);
			if (In.Size() != sizeof(Header) + NodesSize + size_t(Header.SubtreeCount) * sizeof(SavedSubtree))
				return false;

			m_bvhAabbMin      = btVector3(Header.BoundsMin[0], Header.BoundsMin[1], Header.BoundsMin[2]);
			m_bvhAabbMax      = btVector3(Header.BoundsMax[0], Header.BoundsMax[1], Header.BoundsMax[2]);
			m_bvhQuantization = btVector3(Header.Quantization[0], Header.Quantization[1], Header.Quantization[2]);
			m_useQuantization = true;
			m_curNodeIndex    = Header.NodeCount;

			m_quantizedContiguousNodes.resizeNoInitialize(Header.NodeCount);
			memcpy(&m_quantizedContiguousNodes[0], In.Data() + sizeof(Header), NodesSize);

			m_SubtreeHeaders.resize(Header.SubtreeCount);
			m_subtreeHeaderCount = Header.SubtreeCount;
			for (int i = 0; i < Header.SubtreeCount; i++)
			{
				SavedSubtree Saved;
				memcpy(&Saved, In.Data() + sizeof(Header) + NodesSize + i * sizeof(Saved), sizeof(Saved));
				btBvhSubtreeInfo& Subtree = m_SubtreeHeaders[i];
				memcpy(Subtree.m_quantizedAabbMin, Saved.BoundsMin, sizeof(Saved.BoundsMin));
				memcpy(Subtree.m_quantizedAabbMax, Saved.BoundsMax, sizeof(Saved.BoundsMax));
				Subtree.m_rootNodeIndex = Saved.RootNode;
				Subtree.m_subtreeSize   = Saved.Size;
			}
			return true;
		}
	};

	static bool HasTriangles(const MeshPrimitive& Primitive)
	{
		return !Primitive.CPU.Vertices.empty() && Primitive.CPU.Indices.size() >= 3;
	}

	// The mesh's triangles where they are, one part per primitive that has any
	static void AddMeshTriangles(const Mesh2& Mesh, btTriangleIndexVertexArray& Out)
	{
		btVector3 Min(FLT_MAX, FLT_MAX, FLT_MAX);
		btVector3 Max(-FLT_MAX, -FLT_MAX, -FLT_MAX);
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
		{
			if (!HasTriangles(Primitive))
				continue;

			btIndexedMesh Part;
			Part.m_numTriangles        = int(Primitive.CPU.Indices.size() / 3);
			Part.m_triangleIndexBase   = reinterpret_cast<const unsigned char*>(Primitive.CPU.Indices.data());
			Part.m_triangleIndexStride = 3 * sizeof(u32);
			Part.m_numVertices         = int(Primitive.CPU.Vertices.size());
			Part.m_vertexBase          = reinterpret_cast<const unsigned char*>(Primitive.CPU.Vertices.data());
			Part.m_vertexStride        = sizeof(Vector3);
			Out.addIndexedMesh(Part, PHY_INTEGER);

			for (const Vector3& Vertex : Primitive.CPU.Vertices)
			{
				Min.setMin(btVector3(Vertex.X, Vertex.Y, Vertex.Z));
				Max.setMax(btVector3(Vertex.X, Vertex.Y, Vertex.Z));
			}
		}
		Out.setPremadeAabb(Min, Max);
	}

	static bool UsesConvexHull(const HCollisionShapeDesc& Desc)
	{
		return Desc.Type == ECollisionShape::ConvexHull ||
			(Desc.Type == ECollisionShape::Compound && std::any_of(Desc.ChildShapes.begin(), Desc.ChildShapes.end(), UsesConvexHull));
	}

	static std::vector<Vector3> BuildHullPoints(Mesh2& Mesh)
	{
		std::vector<float> Points;
		CombineAllPointsFromMesh(&Mesh, Points);
		if (Points.empty())
			return {};

		btConvexHullShape Source(Points.data(), int(Points.size() / 3), sizeof(float) * 3);
		Source.setMargin(0);
		btShapeHull Hull(&Source);
		Hull.buildHull(0);

		std::vector<Vector3> Result;
		for (int i = 0; i < Hull.numVertices(); i++)
		{
			const btVector3& Point = Hull.getVertexPointer()[i];
			Result.push_back(Vector3(Point.x(), Point.y(), Point.z()));
		}

		// a flat mesh has no volume to build a hull of: its outermost points
		if (Result.empty())
		{
			for (int Direction = 0; Direction < 27; Direction++)
			{
				const btVector3 D(float(Direction % 3 - 1), float(Direction / 3 % 3 - 1), float(Direction / 9 - 1));
				const btVector3 P = Source.localGetSupportingVertexWithoutMargin(D);
				const Vector3 Point(P.x(), P.y(), P.z());
				if (std::find(Result.begin(), Result.end(), Point) == Result.end())
					Result.push_back(Point);
			}
		}
		return Result;
	}

	// Resets the data unless it is of the mesh as it is now
	static void ResetStaleCollision(Mesh2& Mesh)
	{
		MeshCollisionData& Data = Mesh.Collision;
		u32 VertexCount = 0, IndexCount = 0;
		for (const MeshPrimitive& Primitive : Mesh.Primitives)
		{
			VertexCount += u32(Primitive.CPU.Vertices.size());
			IndexCount  += u32(Primitive.CPU.Indices.size());
		}

		if (Data.BuildVersion != MeshCollisionBuildVersion || Data.SourceVertexCount != VertexCount || Data.SourceIndexCount != IndexCount)
		{
			Data = {};
			Data.BuildVersion      = MeshCollisionBuildVersion;
			Data.SourceVertexCount = VertexCount;
			Data.SourceIndexCount  = IndexCount;
		}
	}

	static void CookTriMeshTree(Mesh2& Mesh)
	{
		btTriangleIndexVertexArray Triangles;
		AddMeshTriangles(Mesh, Triangles);
		if (Triangles.getNumSubParts() == 0)
			return;

		btVector3 Min, Max;
		Triangles.getPremadeAabb(&Min, &Max);
		CollisionTree Tree;
		Tree.build(&Triangles, true, Min, Max);
		Tree.Save(Mesh.Collision.TriMeshTree);
	}

	bool CookMeshCollision(Mesh2& Mesh)
	{
		PROFILE_SCOPE("Cook collision", Loading);
		ResetStaleCollision(Mesh);
		const bool bTree = Mesh.Collision.TriMeshTree.Empty() && std::any_of(Mesh.Primitives.begin(), Mesh.Primitives.end(), HasTriangles);
		const bool bHull = Mesh.Collision.HullPoints.empty() && UsesConvexHull(Mesh.DefaultCollisionSettings.Shape);
		if (bTree)
			CookTriMeshTree(Mesh);
		if (bHull)
			Mesh.Collision.HullPoints = BuildHullPoints(Mesh);
		return bTree || bHull;
	}
}

namespace Columbus
{
	struct HCollisionTriMesh
	{
		btTriangleIndexVertexArray Triangles;
		Physics::CollisionTree     Tree;
		btBvhTriangleMeshShape     Shape;
		std::vector<const void*>   Source; // the mesh's arrays it was made over

		explicit HCollisionTriMesh(const Mesh2& Mesh) : Shape(AddTriangles(Mesh, Triangles), true, false), Source(GetSource(Mesh))
		{
			Shape.setMargin(0); // each object's shape adds its own
		}

		static std::vector<const void*> GetSource(const Mesh2& Mesh)
		{
			std::vector<const void*> Result;
			for (const MeshPrimitive& Primitive : Mesh.Primitives)
			{
				Result.push_back(Primitive.CPU.Vertices.data());
				Result.push_back(Primitive.CPU.Indices.data());
			}
			return Result;
		}
	private:
		static btStridingMeshInterface* AddTriangles(const Mesh2& Mesh, btTriangleIndexVertexArray& Triangles)
		{
			Physics::AddMeshTriangles(Mesh, Triangles);
			return &Triangles;
		}
	};
}

namespace Columbus::Physics
{
	// Meshes' collision data, made when first asked for, by any thread
	static std::shared_mutex GMeshCollisionMutex;

	static std::shared_ptr<HCollisionTriMesh> GetCollisionTriMesh(Mesh2& Mesh)
	{
		if (std::none_of(Mesh.Primitives.begin(), Mesh.Primitives.end(), HasTriangles))
			return nullptr;

		// a copied or edited mesh has its geometry elsewhere
		const auto IsCurrent = [&] { return Mesh.CollisionTriMesh != nullptr && Mesh.CollisionTriMesh->Source == HCollisionTriMesh::GetSource(Mesh); };
		{
			std::shared_lock Lock(GMeshCollisionMutex);
			if (IsCurrent())
				return Mesh.CollisionTriMesh;
		}

		std::unique_lock Lock(GMeshCollisionMutex);
		if (IsCurrent())
			return Mesh.CollisionTriMesh; // another thread was first

		ResetStaleCollision(Mesh);
		auto Result = std::make_shared<HCollisionTriMesh>(Mesh);
		if (!Result->Tree.Load(Mesh.Collision.TriMeshTree))
		{
			CookTriMeshTree(Mesh);
			if (!Result->Tree.Load(Mesh.Collision.TriMeshTree))
				return nullptr;
		}
		Result->Shape.setOptimizedBvh(&Result->Tree);
		Mesh.Collision.TriMeshTree = {}; // saving the mesh cooks it again

		Mesh.CollisionTriMesh = Result;
		return Result;
	}

	// An object's collision with a mesh: the shared tree and the object's own scale. Bullet's scaled
	// shape, except that it casts rays itself: Bullet's shortcut for that type returns the normals of
	// the unscaled triangles, wrong under non-uniform scale.
	class CollisionMeshShape : public btScaledBvhTriangleMeshShape
	{
		std::shared_ptr<HCollisionTriMesh> TriMesh;

		struct ScaledCallback : public btTriangleCallback
		{
			btTriangleCallback& Callback;
			btVector3 Scale;

			ScaledCallback(btTriangleCallback& InCallback, const btVector3& InScale) : Callback(InCallback), Scale(InScale) {}

			void processTriangle(btVector3* Triangle, int Part, int Index) override
			{
				btVector3 Scaled[3] = { Triangle[0] * Scale, Triangle[1] * Scale, Triangle[2] * Scale };
				Callback.processTriangle(Scaled, Part, Index);
			}
		};
	public:
		BT_DECLARE_ALIGNED_ALLOCATOR();

		explicit CollisionMeshShape(std::shared_ptr<HCollisionTriMesh> InTriMesh)
			: btScaledBvhTriangleMeshShape(&InTriMesh->Shape, btVector3(1, 1, 1)), TriMesh(std::move(InTriMesh))
		{
			// A concave type Bullet has no special case for, so it comes to processAllTriangles for
			// everything. Not CUSTOM_CONCAVE_SHAPE_TYPE: Bullet takes that for a btSdfCollisionShape.
			m_shapeType = FAST_CONCAVE_MESH_PROXYTYPE;
		}

		void processAllTriangles(btTriangleCallback* Callback, const btVector3& Min, const btVector3& Max) const override
		{
			if (const auto* Ray = dynamic_cast<const btTriangleRaycastCallback*>(Callback))
			{
				// along the ray, not everything in its box
				const btVector3& Scale = getLocalScaling();
				ScaledCallback Scaled(*Callback, Scale);
				TriMesh->Shape.performRaycast(&Scaled, Ray->m_from / Scale, Ray->m_to / Scale);
				return;
			}
			btScaledBvhTriangleMeshShape::processAllTriangles(Callback, Min, Max);
		}

		void getAabb(const btTransform& Transform, btVector3& Min, btVector3& Max) const override
		{
			btScaledBvhTriangleMeshShape::getAabb(Transform, Min, Max);
			const btVector3 Margin(getMargin(), getMargin(), getMargin());
			Min -= Margin;
			Max += Margin;
		}

		void setLocalScaling(const btVector3& Scale) override
		{
			// queries divide by it
			btVector3 Safe = Scale;
			for (int i = 0; i < 3; i++)
				if (fabsf(Safe[i]) < 1e-5f)
					Safe[i] = 1e-5f;
			btScaledBvhTriangleMeshShape::setLocalScaling(Safe);
		}

		void calculateLocalInertia(btScalar, btVector3& Inertia) const override { Inertia.setZero(); }
	};

	// ---- Shapes -------------------------------------------------------------------------------

	void DestroyPhysicsShape(btCollisionShape* Shape)
	{
		if (Shape == nullptr)
			return;

		if (Shape->isCompound())
		{
			btCompoundShape* Compound = static_cast<btCompoundShape*>(Shape);
			for (int ChildIndex = 0; ChildIndex < Compound->getNumChildShapes(); ChildIndex++)
				DestroyPhysicsShape(Compound->getChildShape(ChildIndex));
		}

		delete Shape;
	}

	btCollisionShape* CreatePhysicsShapeFromDesc(const HCollisionShapeDesc& Desc, Mesh2* Mesh)
	{
		PROFILE_SCOPE("Create collision shape", Loading);
		auto ToBulletTransformNoScale = [](const Transform& InTransform) -> btTransform
		{
			btTransform Result;
			Result.setIdentity();
			Result.setOrigin(btVector3(InTransform.Position.X, InTransform.Position.Y, InTransform.Position.Z));
			Result.setRotation(btQuaternion(-InTransform.Rotation.X, -InTransform.Rotation.Y, -InTransform.Rotation.Z, InTransform.Rotation.W));
			return Result;
		};

		auto ToBulletScale = [](const Transform& InTransform) -> btVector3
		{
			return btVector3(fabsf(InTransform.Scale.X), fabsf(InTransform.Scale.Y), fabsf(InTransform.Scale.Z));
		};

		std::function<btCollisionShape*(const HCollisionShapeDesc&, bool)> CreateShapeInternal =
			[&](const HCollisionShapeDesc& InDesc, bool bIgnoreOwnPlacement) -> btCollisionShape*
		{
			btCollisionShape* Shape = nullptr;

			switch (InDesc.Type)
			{
			case ECollisionShape::None: break;
			case ECollisionShape::Box:
				Shape = new btBoxShape(btVector3(InDesc.Size.X * 0.5f, InDesc.Size.Y * 0.5f, InDesc.Size.Z * 0.5f));
				break;
			case ECollisionShape::Sphere:
				Shape = new btSphereShape(InDesc.Radius);
				break;
			case ECollisionShape::Capsule:
				Shape = new btCapsuleShape(InDesc.Radius, InDesc.Height);
				break;
			case ECollisionShape::Cone:
				Shape = new btConeShape(InDesc.Radius, InDesc.Height);
				break;
			case ECollisionShape::Cylinder:
				Shape = new btCylinderShape(btVector3(InDesc.Radius, InDesc.Height * 0.5f, InDesc.Radius));
				break;
			case ECollisionShape::ConvexHull:
			{
				std::unique_lock Lock(GMeshCollisionMutex);
				ResetStaleCollision(*Mesh);
				std::vector<Vector3>& Points = Mesh->Collision.HullPoints;
				if (Points.empty())
					Points = BuildHullPoints(*Mesh);
				if (!Points.empty())
					Shape = new btConvexHullShape(&Points[0].X, int(Points.size()), sizeof(Vector3));
				break;
			}
			case ECollisionShape::TriMesh:
				if (std::shared_ptr<HCollisionTriMesh> TriMesh = GetCollisionTriMesh(*Mesh))
					Shape = new CollisionMeshShape(std::move(TriMesh));
				break;
			case ECollisionShape::Compound:
			{
				Shape = new btCompoundShape(true, (int)InDesc.ChildShapes.size());
				for (const HCollisionShapeDesc& Child : InDesc.ChildShapes)
				{
					btTransform bTransform = ToBulletTransformNoScale(Child.LocalTransform);
					if (btCollisionShape* ChildShape = CreateShapeInternal(Child, true))
						static_cast<btCompoundShape*>(Shape)->addChildShape(bTransform, ChildShape);
				}
				break;
			}
			}

			if (Shape != nullptr)
			{
				Shape->setMargin(InDesc.Margin);
				Shape->setLocalScaling(ToBulletScale(InDesc.LocalTransform));
			}

			if (Shape != nullptr && !bIgnoreOwnPlacement)
			{
				const bool bHasPlacement =
					fabsf(InDesc.LocalTransform.Position.X) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Position.Y) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Position.Z) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Rotation.X) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Rotation.Y) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Rotation.Z) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Rotation.W - 1.0f) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Scale.X - 1.0f) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Scale.Y - 1.0f) >= 0.0001f ||
					fabsf(InDesc.LocalTransform.Scale.Z - 1.0f) >= 0.0001f;

				if (bHasPlacement)
				{
					btCompoundShape* Wrapper = new btCompoundShape(true, 1);
					Wrapper->addChildShape(ToBulletTransformNoScale(InDesc.LocalTransform), Shape);
					Shape = Wrapper;
				}
			}

			return Shape;
		};

		return CreateShapeInternal(Desc, false);
	}

} // namespace Columbus::Physics


// reflection stuff

using namespace Columbus;

CREFLECT_ENUM_BEGIN(ECollisionShape, "")
	CREFLECT_ENUM_FIELD(ECollisionShape::None,       0)
	CREFLECT_ENUM_FIELD(ECollisionShape::Box,        1)
	CREFLECT_ENUM_FIELD(ECollisionShape::Sphere,     2)
	CREFLECT_ENUM_FIELD(ECollisionShape::Capsule,    3)
	CREFLECT_ENUM_FIELD(ECollisionShape::Cone,       4)
	CREFLECT_ENUM_FIELD(ECollisionShape::Cylinder,   5)
	CREFLECT_ENUM_FIELD(ECollisionShape::ConvexHull, 6)
	CREFLECT_ENUM_FIELD(ECollisionShape::TriMesh,    7)
	CREFLECT_ENUM_FIELD(ECollisionShape::Compound,   8)
CREFLECT_ENUM_END()

CREFLECT_ENUM_BEGIN(ECollisionMotionType, "")
	CREFLECT_ENUM_FIELD(ECollisionMotionType::Static,    0)
	CREFLECT_ENUM_FIELD(ECollisionMotionType::Kinematic, 1)
	CREFLECT_ENUM_FIELD(ECollisionMotionType::Dynamic,   2)
CREFLECT_ENUM_END()

CREFLECT_STRUCT_BEGIN(HCollisionShapeDesc, "")
	CREFLECT_STRUCT_FIELD(ECollisionShape, Type, "")
	CREFLECT_STRUCT_FIELD(Transform, LocalTransform, "")
	CREFLECT_STRUCT_FIELD(float, Radius, "")
	CREFLECT_STRUCT_FIELD(float, Height, "")
	CREFLECT_STRUCT_FIELD(float, Margin, "SliderMin(0) SliderMax(0.1)")
	CREFLECT_STRUCT_FIELD(Vector3, Size, "ColourChannels")
	CREFLECT_STRUCT_FIELD_ARRAY(HCollisionShapeDesc, ChildShapes, "")
CREFLECT_STRUCT_END()

CREFLECT_STRUCT_BEGIN(HCollisionSettings, "")
	CREFLECT_STRUCT_FIELD(ECollisionMotionType, MotionType, "")
	CREFLECT_STRUCT_FIELD(float,   Mass, "")
	CREFLECT_STRUCT_FIELD(float,   Restitution, "SliderMin(0) SliderMax(2)")
	CREFLECT_STRUCT_FIELD(float,   Friction,    "SliderMin(0) SliderMax(2)")
	CREFLECT_STRUCT_FIELD(float,   RollingFriction, "SliderMin(0) SliderMax(1)")
	CREFLECT_STRUCT_FIELD(float,   AngularDamping,  "SliderMin(0) SliderMax(1)")
	CREFLECT_STRUCT_FIELD(float,   AngularTreshold, "SliderMin(0) SliderMax(5)")
	CREFLECT_STRUCT_FIELD(Vector3, AngularFactor, "ColourChannels")
	CREFLECT_STRUCT_FIELD(float,   LinearTreshold, "SliderMin(0) SliderMax(5)")
	CREFLECT_STRUCT_FIELD(float,   LinearDamping,  "SliderMin(0) SliderMax(1)")
	CREFLECT_STRUCT_FIELD(Vector3, LinearFactor, "ColourChannels")
	CREFLECT_STRUCT_FIELD(bool,    bEnableCCD, "")
	CREFLECT_STRUCT_FIELD(float,   CCDMotionThreshold, "SliderMin(0) SliderMax(1)")
	CREFLECT_STRUCT_FIELD(float,   CCDSweptSphereRadius, "SliderMin(0) SliderMax(0.5)")
	CREFLECT_STRUCT_FIELD(HCollisionFilter, Collision, "")
	CREFLECT_STRUCT_FIELD(float,   SoundTransmission, "Min(0) Max(1) SliderMin(0) SliderMax(1) Tooltip(Of a sound passing through it, how much gets through when it blocks sound (its collision has the Sound layer): 0 none, 1 all)")
	CREFLECT_STRUCT_FIELD(HCollisionShapeDesc, Shape, "")
CREFLECT_STRUCT_END()
