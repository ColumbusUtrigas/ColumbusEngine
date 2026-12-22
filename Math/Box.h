#pragma once

#include <Math/Vector3.h>
#include <Math/Matrix.h>
#include <utility>
#include <span>

namespace Columbus
{

	// axis-aligned bounding box
	class Box
	{
	public:
		Vector3 Min;
		Vector3 Max;
	public:
		Box() : Min(0), Max(0) {}
		Box(const Vector3& InMin, const Vector3& InMax) : Min(InMin), Max(InMax) {}

		Vector3 CalcCenter() const { return (Min + Max) / 2; }
		Vector3 CalcSize() const { return (Max - Min); }

		// Finite, ordered bounds. Invalid bounds are retained by conservative culling.
		bool IsValid() const;

		// Affine center/extents transform supports negative scale and shear.
		Box CalcTransformedBox(const Matrix& Transformation) const;

		// Signed morph deltas followed by normalized skinning influences; retains the unweighted fallback.
		// Bounds of a mesh with these rest bounds once morphed and skinned. BoneBounds tightens it:
		// [0] the rest bounds of vertices no bone moves, [1 + b] of those bone b moves (invalid: none).
		Box CalcDeformedBox(std::span<const Box> MorphBounds, std::span<const float> MorphWeights, std::span<const Matrix> SkinMatrices, std::span<const Box> BoneBounds = {}) const;

		Box operator+(const Vector3& Other) const
		{
			return Box(Min + Other, Max + Other);
		}

		Box operator*(const Vector3& Other) const
		{
			return Box(Min * Other, Max * Other);
		}

		Box operator*(const Matrix& Other) const
		{
			return Box((Vector4(Min, 1) * Other).XYZ(), (Vector4(Max, 1) * Other).XYZ());
		}

		// TODO: move to Geometry?
		bool Intersects(const Vector3& Origin, const Vector3& Direction)
		{
			float tmin = (Min.X - Origin.X) / Direction.X;
			float tmax = (Max.X - Origin.X) / Direction.X;

			if (tmin > tmax) std::swap(tmin, tmax); 

			float tymin = (Min.Y - Origin.Y) / Direction.Y; 
			float tymax = (Max.Y - Origin.Y) / Direction.Y; 

			if (tymin > tymax) std::swap(tymin, tymax); 

			if ((tmin > tymax) || (tymin > tmax)) 
				return false; 

			if (tymin > tmin) 
				tmin = tymin; 

			if (tymax < tmax) 
				tmax = tymax; 

			float tzmin = (Min.Z - Origin.Z) / Direction.Z;
			float tzmax = (Max.Z - Origin.Z) / Direction.Z;

			if (tzmin > tzmax) std::swap(tzmin, tzmax); 

			if ((tmin > tzmax) || (tzmin > tmax)) 
				return false; 

			if (tzmin > tmin) 
				tmin = tzmin; 

			if (tzmax < tmax) 
				tmax = tzmax; 

			return true; 
		}

		~Box() {}
	};

}

CREFLECT_DECLARE_STRUCT(Columbus::Box, 1, "BBE6BA13-403E-40B4-A1E9-BE03340D395A");
