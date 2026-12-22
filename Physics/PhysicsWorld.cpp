#include <Physics/PhysicsWorld.h>
#include <Profiling/Profiling.h>

IMPLEMENT_CPU_PROFILING_COUNTER("Physics Update", "Physics", CPUCounter_PhysicsStep);

#define PHYSICS_MULTITHREADED 1

#if PHYSICS_MULTITHREADED
#include <BulletDynamics/Dynamics/btDiscreteDynamicsWorldMt.h>
#include <BulletCollision/CollisionDispatch/btCollisionDispatcherMt.h>
#endif

namespace Columbus
{

	PhysicsWorld::PhysicsWorld()
	{
#if PHYSICS_MULTITHREADED
		btITaskScheduler* TaskScheduler = btCreateDefaultTaskScheduler();
		btSetTaskScheduler(TaskScheduler);
#endif

		mBroadphase = new btDbvtBroadphase();
		mCollisionConfiguration = new btDefaultCollisionConfiguration();

#if PHYSICS_MULTITHREADED
		mDispatcher = new btCollisionDispatcherMt(mCollisionConfiguration);
		mSolver = new btConstraintSolverPoolMt(8);
		mWorld = new btDiscreteDynamicsWorldMt(mDispatcher, mBroadphase, (btConstraintSolverPoolMt*)mSolver, NULL, mCollisionConfiguration);
#else
		mDispatcher = new btCollisionDispatcher(mCollisionConfiguration);
		mSolver = new btSequentialImpulseConstraintSolver();
		mWorld = new btDiscreteDynamicsWorld(mDispatcher, mBroadphase, mSolver, mCollisionConfiguration);
#endif
		// Bullet would compute every body's bounding box in every substep, of static ones too.
		// Rigidbody::SetTransform updates those that are moved.
		mWorld->setForceUpdateAllAabbs(false);
	}

	void PhysicsWorld::SetGravity(Vector3 aGravity)
	{
		mWorld->setGravity(btVector3(aGravity.X, aGravity.Y, aGravity.Z));
	}

	void PhysicsWorld::AddRigidbody(Rigidbody* aRigidbody)
	{
		aRigidbody->CollisionWorld = mWorld;
		if (aRigidbody->HasCollisionFilter())
		{
			const HCollisionFilterBits Filter = aRigidbody->GetCollisionFilter();
			mWorld->addRigidBody(aRigidbody->mRigidbody, int(Filter.Layers), int(Filter.CollidesWith));
			return;
		}
		mWorld->addRigidBody(aRigidbody->mRigidbody);
	}

	void PhysicsWorld::AddRigidbody(Rigidbody* aRigidbody, int Group, int Mask)
	{
		aRigidbody->CollisionWorld = mWorld;
		mWorld->addRigidBody(aRigidbody->mRigidbody, Group, Mask);
	}

	void PhysicsWorld::RemoveRigidbody(Rigidbody* aRigidbody)
	{
		aRigidbody->CollisionWorld = nullptr;
		mWorld->removeRigidBody(aRigidbody->mRigidbody);
	}

	void PhysicsWorld::AddRigidbody(btRigidBody* aRigidbody)
	{
		mWorld->addRigidBody(aRigidbody);
	}

	void PhysicsWorld::RemoveRigidbody(btRigidBody* aRigidbody)
	{
		mWorld->removeRigidBody(aRigidbody);
	}

	void PhysicsWorld::Step(float aDeltaTime, int aSubSteps)
	{
		PROFILE_CPU(CPUCounter_PhysicsStep, Simulation);

		float fixedDelta = 1.0f / 600.f;
		float maxDt = aSubSteps * fixedDelta;
		float dt = Math::Min(maxDt, aDeltaTime);

		mWorld->stepSimulation(dt, aSubSteps, fixedDelta);
	}

	void PhysicsWorld::ClearForces()
	{
		mWorld->clearForces();
	}

	PhysicsWorld::~PhysicsWorld()
	{
		delete mWorld;
		delete mSolver;
		delete mCollisionConfiguration;
		delete mDispatcher;
		delete mBroadphase;
	}

}


