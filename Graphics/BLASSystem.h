#pragma once

#include "Graphics/Mesh.h"
#include "Graphics/Vulkan/DeviceVulkan.h"
#include <deque>
#include <string>
#include <vector>

namespace Columbus
{

	// design idea:
	// Owns every BLAS on the device, beside GPUResources (DeviceVulkan::BLASes). Whoever has
	// geometry to trace requests a BLAS and keeps the handle; the TLAS build asks for the
	// structure behind it with Get, which can be null: the instance isn't traced then.
	//
	// Meshes request theirs in GPUResources::AddMesh, from one LOD's positions in the geometry
	// pool (as stored: 16-bit positions are decoded by the build's transform). BLAS builds can't
	// read 8-bit cluster indices, so the triangle list is a temporary 32-bit one. Deformed
	// instances (GPUScene) are refitted every frame and keep their list resident.
	//
	// Builds go through the device's upload queue (DeviceVulkan::Uploads), many at a time and
	// without waiting: whatever is submitted after a request can trace it. A BLAS is built in
	// memory for the worst case, and what it really needs is known once the GPU is done: BeginFrame
	// then copies it into that much and swaps it in, some every frame. Refitted ones stay as they
	// are. The structure behind a handle changes, so don't keep what Get returns across frames.
	//
	// A budget per frame for builds, and a BLAS per resident LOD, belong here.
	//
	// Main thread only.

	struct HBLASRequest
	{
		u64  Positions = 0; // device address
		bool FloatPositions = false; // float3 16 bytes apart, or s16x4: centre + p * step
		Vector3 PositionCentre = Vector3(0.0f);
		Vector3 PositionStep   = Vector3(1.0f);
		u32  VertexCount = 0;

		std::vector<u32> Indices;       // needed for the build only, or
		u64  ResidentIndices = 0;       // device address, for refits
		u32  ResidentIndexCount = 0;

		bool AllowRefit = false; // needs ResidentIndices
		std::string Name;
	};

	class BLASSystem
	{
	public:
		BLASSystem(DeviceVulkan* Device) : Device(Device) {}
		~BLASSystem();

		void BeginFrame();

		// An invalid handle without ray tracing support or triangles
		HGPUBLAS Add(const HBLASRequest& Request);
		void     Remove(HGPUBLAS& Handle); // frames in flight may still trace it; resets the handle

		AccelerationStructure* Get(HGPUBLAS Handle) const; // nullptr when there is none (yet)
		u64                    GetSize(HGPUBLAS Handle) const;

	private:
		DeviceVulkan* Device = nullptr;
		TStableSparseArray<AccelerationStructure*> Structures;

		struct HCompaction
		{
			HGPUBLAS    BLAS;
			std::string Name;
		};
		std::deque<HCompaction> Compactions; // to do, in the order they were built
	};

}
