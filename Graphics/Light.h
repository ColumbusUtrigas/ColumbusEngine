#pragma once

#include <Core/Reflection.h>
#include <Core/Types.h>

namespace Columbus
{

	enum class LightType : u32
	{
		Directional	= 0,
		Point		= 1,
		Spot		= 2,
		Rectangle	= 3,
		Disc        = 4,
		Line        = 5,

		Count       = 6
	};

	enum class ELightFlags : u32
	{
		TwoSided = 1 << 0, Shadow = 1 << 1,
		RayTracedShadow = 1 << 2, // Shadow enabled without this bit selects raster maps.
		BakeMixed = 1 << 3, // indirect lighting is in the lightmaps
		BakeBaked = 1 << 4, // direct and indirect lighting are in the lightmaps
		ContactShadow = 1 << 5, // screen space contact shadows, see ContactShadows.cpp; cleared per frame for ray traced shadows
	};
	IMPLEMENT_ENUM_CLASS_BITOPS(ELightFlags);

	// How a light contributes once lightmaps are baked.
	enum class ELightBakeMode : u32
	{
		Realtime = 0, // ignored by the lightmap bake; lightmapped surfaces get no indirect light from it
		Mixed	= 1, // direct at runtime, indirect baked
		Baked	= 2, // direct and indirect baked; direct is still realtime on surfaces without a lightmap
	};

	static const char* LightTypeToString(LightType type)
	{
		switch (type)
		{
		case LightType::Directional: return "Directional";
		case LightType::Point:       return "Point";
		case LightType::Spot:        return "Spot";
		case LightType::Rectangle:   return "Rectangle";
		default: return "Unkown";
		}
	}

}

CREFLECT_DECLARE_ENUM(Columbus::LightType, "CA1472F6-750C-4647-9FAC-B49252236033");
CREFLECT_DECLARE_ENUM(Columbus::ELightBakeMode, "B32D5401-235C-4A63-8559-B32132BD8BE9");
