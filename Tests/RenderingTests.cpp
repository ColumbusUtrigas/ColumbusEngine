#include "TestFramework.h"

#include "Graphics/Core/ShadowAtlasAllocator.h"
#include "Graphics/Core/ShaderDebugText.h"
#include "Graphics/RenderPasses/RadianceCache.h"
#include "Math/Matrix.h"
#include "Math/Frustum.h"
#include "Math/Geometry.h"
#include <array>
#include <limits>
#include <cstring>
#include <filesystem>
#include "ShaderBytecode/ShaderBytecode.h"
#include "Lib/SPIRV-Reflect/spirv_reflect.h"
#include "Lib/SPIRV-Reflect/include/spirv/unified1/spirv.h"
#include "Graphics/World.h"
#include "Core/Serialisation.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <new>
#include <vector>


static void TestBufferDescriptors()
{
	using namespace Columbus;
	alignas(BufferDesc) std::array<u8, sizeof(BufferDesc)> StorageA;
	alignas(BufferDesc) std::array<u8, sizeof(BufferDesc)> StorageB;

	// Pool identity must not depend on the previous contents of stack memory.
	for (int i = 0; i < 3; ++i)
	{
		StorageA.fill(0x55);
		StorageB.fill(0xaa);
		BufferDesc* A;
		BufferDesc* B;

		if (i == 0)
		{
			A = new (StorageA.data()) BufferDesc;
			B = new (StorageB.data()) BufferDesc;
		}
		else if (i == 1)
		{
			A = new (StorageA.data()) BufferDesc(28800, BufferType::UAV);
			B = new (StorageB.data()) BufferDesc(28800, BufferType::UAV);
		}
		else
		{
			A = new (StorageA.data()) BufferDesc(28800, BufferType::UAV, BufferUsage::Static, BufferCpuAccess::Write);
			B = new (StorageB.data()) BufferDesc(28800, BufferType::UAV, BufferUsage::Static, BufferCpuAccess::Write);
		}

		REQUIRE_MSG(*A == *B, "Equivalent buffer descriptors must match regardless of stack contents");
		REQUIRE_MSG(HashBufferDesc{}(*A) == HashBufferDesc{}(*B), "Equivalent buffer descriptors must hash equally");
		A->~BufferDesc();
		B->~BufferDesc();
	}
}

static void TestRadianceCacheUpdateGrid()
{
	using namespace Columbus;
	const iVector2 Sizes[]   = { { 1, 1 }, { 7, 9 }, { 321, 241 }, { 1920, 1080 }, { 3440, 1440 }, { 7680, 4320 }, { 8192, 1 }, { 1, 8192 }, { 9, 8192 } };
	const u32      Budgets[] = { 1, 2, 3, 64, 1000, 20000, 1048576 };

	for (iVector2 Size : Sizes)
	{
		const iVector2 Maximum = (Size - 1) / 8 + 1;

		for (u32 Budget : Budgets)
		{
			const iVector2 Grid = RadianceCache::CalculateUpdateGrid(Size, Budget);
			REQUIRE_MSG(Grid.X > 0 && Grid.Y > 0, "Valid SHaRC update views must dispatch at least one path");
			REQUIRE_MSG(Grid.X <= Maximum.X && Grid.Y <= Maximum.Y, "Small views must retain sparse SHaRC sampling");
			REQUIRE_MSG(u64(Grid.X) * u64(Grid.Y) <= Budget, "SHaRC update grid exceeded the path budget");

			if (u64(Maximum.X) * u64(Maximum.Y) <= Budget)
			{
				REQUIRE_MSG(Grid == Maximum, "An unsaturated SHaRC budget must preserve the small-view grid");
			}
		}
	}

	const auto FullHD = RadianceCache::CalculateUpdateGrid({ 1920, 1080 }, 20000);
	const auto UltraWide = RadianceCache::CalculateUpdateGrid({ 3440, 1440 }, 20000);
	REQUIRE_MSG(FullHD.X * FullHD.Y >= 19000 && UltraWide.X * UltraWide.Y >= 19000, "Large SHaRC views must use approximately the requested budget");
	REQUIRE_MSG(RadianceCache::CalculateUpdateGrid({ 0, 1080 }, 20000) == iVector2(0), "Empty SHaRC views must not dispatch");
	REQUIRE_MSG(RadianceCache::CalculateUpdateGrid({ 1920, 1080 }, 0) == iVector2(0), "A zero SHaRC budget must not dispatch");
}

static void TestShaderDebugStrings()
{
	using namespace Columbus;
	const std::string_view Source = "Lights: 42\n\tHello, shaders!";
	const auto Text = ShaderDebugText::MakeString(Source);
	REQUIRE_MSG(Text.Length == Source.size(), "Shader debug string length mismatch");

	for (u32 i = 0; i < Text.Length; ++i)
	{
		const u32 Character = (Text.Characters[i / 4] >> ((i % 4) * 8)) & 255;
		REQUIRE_MSG(Character == u8(Source[i]), "Shader debug ASCII packing crossed a word boundary incorrectly");
	}

	std::array<char, 64> Full;
	Full.fill('W');
	const auto Maximum = ShaderDebugText::MakeString(std::string_view(Full.data(), Full.size()));
	REQUIRE_MSG(Maximum.Length == 64 && Maximum.Characters[15] == 0x57575757, "Shader debug strings must preserve all 64 characters");

	const auto Empty = ShaderDebugText::MakeString("");
	REQUIRE_MSG(Empty.Length == 0, "Empty shader debug strings must have zero length");

	for (u32 Word : Empty.Characters)
	{
		REQUIRE_MSG(Word == 0, "Empty shader debug strings must initialize packed words");
	}

}

// Check the deployed bytecode: a runtime branch around clip still carries a
// discard instruction and does not provide the opaque fast path we require.
static bool HasDiscard(const CompiledShaderBytecode& shader)
{
	const auto& bytes = shader.Bytecode;
	REQUIRE_OR_RETURN(bytes.size() >= 5 * sizeof(uint32_t) && bytes.size() % sizeof(uint32_t) == 0, "Invalid SPIR-V size", false);
	auto word = [&](size_t index)
	{
		uint32_t value;
		std::memcpy(&value, bytes.data() + index * sizeof(value), sizeof(value));
		return value;
	};
	REQUIRE_OR_RETURN(word(0) == SpvMagicNumber, "Invalid SPIR-V magic", false);

	for (size_t offset = 5; offset < bytes.size() / sizeof(uint32_t);)
	{
		const uint32_t instruction = word(offset);
		const uint32_t count       = instruction >> 16;
		REQUIRE_OR_RETURN(count > 0 && offset + count <= bytes.size() / sizeof(uint32_t), "Invalid SPIR-V instruction", false);
		const auto opcode = static_cast<SpvOp>(instruction & 0xffff);

		if (opcode == SpvOpKill || opcode == SpvOpTerminateInvocation || opcode == SpvOpDemoteToHelperInvocation)
		{
			return true;
		}

		offset += count;
	}

	return false;
}

static void TestRasterCoverageShaders(const std::filesystem::path& shaderDirectory)
{
	using namespace Columbus;
	auto load = [&](const char* name)
	{
		const auto path = shaderDirectory / name;
		CHECK_MSG(std::filesystem::exists(path), "Missing deployed raster coverage shader; build Shaders first");
		return LoadCompiledShaderData(path.string());
	};
	const auto ShadowDepth = load("ShadowDepth.csd");
	// axes ALPHA_MASKED 0..1, CLUSTERS 0..1 (cluster draws, or the foliage capture's mesh draws)
	const bool HasCoverageAxis = ShadowDepth.PermutationAxes.size() == 2 && ShadowDepth.PermutationAxes[0].Name == "ALPHA_MASKED" &&
	                             ShadowDepth.PermutationAxes[0].MinValue == 0 && ShadowDepth.PermutationAxes[0].MaxValue == 1 &&
	                             ShadowDepth.PermutationAxes[1].Name == "CLUSTERS" &&
	                             ShadowDepth.PermutationAxes[1].MinValue == 0 && ShadowDepth.PermutationAxes[1].MaxValue == 1;
	REQUIRE_MSG(HasCoverageAxis && ShadowDepth.Permutations.size() == 4, "Shadow depth requires opaque and masked permutations, with and without clusters, in one CSD");

	bool FoundOpaque[2] = {};
	bool FoundMasked[2] = {};

	for (const auto& Permutation : ShadowDepth.Permutations)
	{
		REQUIRE_MSG(Permutation.AxisValues.size() == 2, "Missing shadow coverage permutation value");
		const bool Masked = Permutation.AxisValues[0] == 1;
		REQUIRE_MSG(Permutation.AxisValues[0] == 0 || Masked, "Invalid shadow coverage permutation value");
		REQUIRE_MSG(Permutation.AxisValues[1] == 0 || Permutation.AxisValues[1] == 1, "Invalid shadow clusters permutation value");

		bool& FoundPermutation = (Masked ? FoundMasked : FoundOpaque)[Permutation.AxisValues[1]];
		REQUIRE_MSG(!FoundPermutation, "Duplicate shadow coverage permutation value");
		FoundPermutation = true;

		REQUIRE_MSG(Permutation.Bytecodes.size() == (Masked ? 2 : 1), "Only masked shadows may contain a pixel stage");
		bool FoundVertex = false;
		bool FoundPixel  = false;

		for (const auto& Shader : Permutation.Bytecodes)
		{
			if (Shader.Stage == ShaderType::Vertex)
			{
				FoundVertex = true;
			}
			else if (Shader.Stage == ShaderType::Pixel)
			{
				FoundPixel = true;
				REQUIRE_MSG(HasDiscard(Shader), "Masked shadow coverage must discard fragments below the cutoff");
			}
		}

		REQUIRE_MSG(FoundVertex && (FoundPixel == Masked), "Opaque shadows must be vertex-only; masked shadows require vertex and pixel stages");
	}

	REQUIRE_MSG(FoundOpaque[0] && FoundOpaque[1] && FoundMasked[0] && FoundMasked[1], "Missing opaque or masked shadow permutation");

	// Visibility buffer: the only geometry pass. Opaque must not discard (early depth stays on);
	// every pixel stage writes one uint id target, except the overdraw replay which writes none.
	const auto VisBuffer = load("VisibilityBufferPass.csd");
	REQUIRE_MSG(VisBuffer.PermutationAxes.size() == 2 && VisBuffer.PermutationAxes[0].Name == "ALPHA_MASKED" &&
	            VisBuffer.PermutationAxes[0].MinValue == 0 && VisBuffer.PermutationAxes[0].MaxValue == 1 &&
	            VisBuffer.PermutationAxes[1].Name == "OVERDRAW_STATS" && VisBuffer.PermutationAxes[1].MinValue == 0 && VisBuffer.PermutationAxes[1].MaxValue == 1 &&
	            VisBuffer.Permutations.size() == 4,
	    "The visibility buffer requires opaque/masked variants with optional overdraw replay");

	for (const auto& Permutation : VisBuffer.Permutations)
	{
		REQUIRE_MSG(Permutation.AxisValues.size() == 2, "Missing visibility buffer coverage or overdraw permutation value");
		const bool Masked        = Permutation.AxisValues[0] != 0;
		const bool OverdrawStats = Permutation.AxisValues[1] != 0;
		bool FoundPixel = false;

		for (const auto& Shader : Permutation.Bytecodes)
		{
			if (Shader.Stage != ShaderType::Pixel)
			{
				continue;
			}

			FoundPixel = true;
			if (!OverdrawStats)
			{
				REQUIRE_MSG(HasDiscard(Shader) == Masked, "Only the masked visibility buffer shader may discard fragments");
			}

			SpvReflectShaderModule Module{};
			REQUIRE_MSG(spvReflectCreateShaderModule(Shader.Bytecode.size(), Shader.Bytecode.data(), &Module) == SPV_REFLECT_RESULT_SUCCESS, "Cannot reflect visibility buffer outputs");

			u32 Targets = 0;
			for (u32 i = 0; i < Module.output_variable_count; ++i)
			{
				const auto* Output = Module.output_variables[i];
				if ((Output->decoration_flags & SPV_REFLECT_DECORATION_BUILT_IN) != 0)
				{
					continue;
				}

				Targets++;
				REQUIRE_MSG(Output->location == 0 && Output->numeric.vector.component_count <= 1, "The visibility buffer writes one uint (1 + slot and triangle) target");
			}

			REQUIRE_MSG(Targets == (OverdrawStats ? 0u : 1u), "Unexpected visibility buffer render targets");
			spvReflectDestroyShaderModule(&Module);
		}

		REQUIRE_MSG(FoundPixel, "The visibility buffer requires a pixel stage in every variant");
	}
}

static Columbus::u32 CountSpirvInstructions(const std::vector<Columbus::u8>& Bytecode, SpvOp Opcode)
{
	using namespace Columbus;
	REQUIRE_OR_RETURN(Bytecode.size() >= 5 * sizeof(u32) && Bytecode.size() % sizeof(u32) == 0, "Invalid SPIR-V bytecode", 0u);
	u32 Count = 0;

	for (size_t Offset = 5 * sizeof(u32); Offset < Bytecode.size();)
	{
		u32 Instruction;
		std::memcpy(&Instruction, Bytecode.data() + Offset, sizeof(Instruction));
		const u32 Words = Instruction >> 16;
		REQUIRE_OR_RETURN(Words > 0 && Offset + size_t(Words) * sizeof(u32) <= Bytecode.size(), "Invalid SPIR-V instruction length", 0u);
		Count += (Instruction & 0xffffu) == u32(Opcode);
		Offset += size_t(Words) * sizeof(u32);
	}

	return Count;
}

static void TestSecondaryShadowShaders(const std::filesystem::path& ShaderDirectory)
{
	using namespace Columbus;
	const char* Paths[] = { "RayTracedReflections/RayTraceReflections.csd", "RayTracedGlobalIllumination/RayTracedGI.csd" };

	for (const char* Path : Paths)
	{
		const auto Data = LoadCompiledShaderData((ShaderDirectory / Path).string());
		REQUIRE_MSG(Data.PermutationAxes.size() == 1 && Data.PermutationAxes[0].Name == "USE_SHARC" && Data.Permutations.size() == 2, "Missing SHaRC and unsupported/disabled fallback shaders");

		for (const auto& Permutation : Data.Permutations)
		{
			REQUIRE_MSG(Permutation.AxisValues.size() == 1, "Invalid SHaRC permutation");
			const bool UsesSharc = Permutation.AxisValues[0] == 1;
			bool FoundMiss       = false;
			bool FoundClosestHit = false;

			for (const auto& Shader : Permutation.Bytecodes)
			{
				if (Shader.Stage == ShaderType::Raygen)
				{
					const u32 Traces = CountSpirvInstructions(Shader.Bytecode, SpvOpTraceRayKHR);
					REQUIRE_MSG(UsesSharc ? Traces == 1 : Traces >= 2, "Cached lighting must trace geometry only; hit lighting must retain visibility rays");
				}

				if (Shader.Stage == ShaderType::ClosestHit)
				{
					const u32 Samples = CountSpirvInstructions(Shader.Bytecode, SpvOpImageSampleExplicitLod);
					const u32 SkyMaps = Path == Paths[0] ? 4 : 0; // the module has the miss as well: two maps of the sky there, and for water that is hit. GI reads none
					REQUIRE_MSG(UsesSharc ? Samples <= 2 + SkyMaps : Samples >= 4 + SkyMaps, "Cached material hits must sample only albedo/emission; full hits must retain normal and ORM maps");
				}

				if (Shader.Stage != ShaderType::Miss && Shader.Stage != ShaderType::ClosestHit)
				{
					continue;
				}

				FoundMiss       |= Shader.Stage == ShaderType::Miss;
				FoundClosestHit |= Shader.Stage == ShaderType::ClosestHit;

				SpvReflectShaderModule Module{};
				REQUIRE_MSG(spvReflectCreateShaderModule(Shader.Bytecode.size(), Shader.Bytecode.data(), &Module) == SPV_REFLECT_RESULT_SUCCESS, "Cannot reflect secondary-shadow shader");
				const auto* Entry = spvReflectGetEntryPoint(&Module, Shader.EntryPoint.c_str());
				REQUIRE_MSG(Entry != nullptr, "Missing secondary-shadow shader entry point");
				bool ReadsRayFlags = false;

				for (u32 i = 0; i < Entry->input_variable_count; ++i)
				{
					ReadsRayFlags |= Entry->input_variables[i]->built_in == SpvBuiltInIncomingRayFlagsKHR;
				}

				const bool HasHitFastPath  = std::strcmp(Path, "RayTracedReflections/RayTraceReflections.csd") == 0;
				const bool ExpectsRayFlags = Shader.Stage == ShaderType::Miss || HasHitFastPath || UsesSharc;
				REQUIRE_MSG(ReadsRayFlags == ExpectsRayFlags, "Secondary-shadow fast paths must remain enabled with and without SHaRC");

				const auto* Resolved = spvReflectGetDescriptorBinding(&Module, 2, 3, nullptr);
				REQUIRE_MSG((Resolved != nullptr) == UsesSharc, "SHaRC bindings must be absent from the unsupported fallback");

				spvReflectDestroyShaderModule(&Module);
			}

			REQUIRE_MSG(FoundMiss && FoundClosestHit, "Missing secondary-shadow hit/miss stages");
		}
	}

}

static bool Overlap(
    const Columbus::ShadowAtlasAllocator::Allocation& a, const Columbus::ShadowAtlasAllocator::Allocation& b)
{
	return a.X < b.X + b.Size && b.X < a.X + a.Size && a.Y < b.Y + b.Size && b.Y < a.Y + a.Size;
}

static bool Contains(const Columbus::Box& box, const Columbus::Vector3& point)
{
	return point.X >= box.Min.X - 1e-4f && point.X <= box.Max.X + 1e-4f && point.Y >= box.Min.Y - 1e-4f &&
	       point.Y <= box.Max.Y + 1e-4f && point.Z >= box.Min.Z - 1e-4f && point.Z <= box.Max.Z + 1e-4f;
}

static void RequireInverseRoundTrip(const Columbus::Matrix& Matrix)
{
	const Columbus::Matrix Inverse = Matrix.GetInverted();
	const std::array<Columbus::Matrix, 2> Products = { Matrix * Inverse, Inverse * Matrix };

	for (const auto& Product : Products)
	{
		for (int i = 0; i < 4; ++i)
		{
			for (int j = 0; j < 4; ++j)
			{
				const float Expected = i == j ? 1.0f : 0.0f;
				if (!std::isfinite(Product.M[i][j]) || std::abs(Product.M[i][j] - Expected) >= 0.001f)
				{
					std::fprintf(stderr, "Inverse roundtrip failed at [%d][%d]: %.9g (expected %.9g), determinant %.9g\n", i, j, Product.M[i][j], Expected, Matrix.GetDeterminant());
					REQUIRE_MSG(false, "Matrix inverse failed a two-sided identity roundtrip");
				}
			}
		}
	}

	Columbus::Matrix InPlace = Matrix;
	InPlace.Invert();
	REQUIRE_MSG(InPlace == Inverse, "In-place inversion differs from GetInverted");
}

static void TestMatrixInversion()
{
	using namespace Columbus;
	RequireInverseRoundTrip(Matrix(1));

	Matrix SmallScale(1);
	SmallScale.Scale(Vector3(0.01f));
	REQUIRE_MSG(std::abs(SmallScale.GetDeterminant()) < 0.0001f, "Small-scale regression must exercise the former determinant cutoff");
	RequireInverseRoundTrip(SmallScale);
	REQUIRE_MSG(std::abs(SmallScale.GetInverted().M[0][0] - 100.0f) < 0.001f, "Small valid scale incorrectly inverted to identity");

	const Matrix Affine(Vector4(-0.02f, 0.003f, 0, 12), Vector4(0, 0.04f, 0.005f, -3), Vector4(0, 0, 0.01f, 7), Vector4(0, 0, 0, 1));
	RequireInverseRoundTrip(Affine);

	Matrix Projection;
	Matrix View;
	Projection.Ortho(-128, 128, -64, 64, 0, 400);
	View.LookAt(Vector3(80, 30, -40), Vector3(25, 3, -8), Vector3(0, 1, 0));
	const Matrix Cascade = Projection * View;
	REQUIRE_MSG(std::abs(Cascade.GetDeterminant()) < 0.0001f, "Cascade regression must exercise the former determinant cutoff");
	RequireInverseRoundTrip(Projection);
	RequireInverseRoundTrip(Cascade);

	Projection.Perspective(175, 3440.0f / 1440, 0.001f, 1000);
	RequireInverseRoundTrip(Projection);

	Projection.Perspective(90, 3440.0f / 1440, 0.1f, 1000);
	RequireInverseRoundTrip(Projection * View);
}

static void TestShadowCulling()
{
	using namespace Columbus;
	using namespace Columbus::Geometry;
	Matrix projection;
	projection.Perspective(90, 1, 0.1f, 10);
	const Frustum frustum(projection, Frustum::DepthRange::ZeroToOne);
	REQUIRE_MSG(frustum.Intersects(Box(Vector3(-0.1f, -0.1f, -2), Vector3(0.1f, 0.1f, -1))), "Visible caster rejected");
	REQUIRE_MSG(!frustum.Intersects(Box(Vector3(-0.1f, -0.1f, 1), Vector3(0.1f, 0.1f, 2))), "Caster behind light accepted");
	REQUIRE_MSG(!frustum.Intersects(Box(Vector3(3, 0, -2), Vector3(4, 1, -1))), "Caster outside side plane accepted");
	REQUIRE_MSG(!frustum.Intersects(Box(Vector3(-0.01f, -0.01f, -0.05f), Vector3(0.01f, 0.01f, -0.01f))),
	    "Reverse-Z near-plane rejection failed");
	REQUIRE_MSG(!frustum.Intersects(Box(Vector3(-1, -1, -12), Vector3(1, 1, -11))), "Reverse-Z far-plane rejection failed");
	REQUIRE_MSG(frustum.Intersects(Box(Vector3(-1, -1, -1), Vector3(1, 1, 1))), "Caster crossing near plane rejected");
	REQUIRE_MSG(frustum.Intersects(Sphere{ Vector3(0, 0, -2), 0.5f }), "Visible light sphere rejected");
	REQUIRE_MSG(!frustum.Intersects(Sphere{ Vector3(0, 0, 2), 0.5f }), "Light sphere behind camera accepted");
	REQUIRE_MSG(frustum.Intersects(Sphere{ Vector3(0), 2 }), "Camera inside light sphere rejected");
	REQUIRE_MSG(!frustum.Intersects(Sphere{ Vector3(0, 0, -12), 1 }), "Light sphere beyond far plane accepted");
	REQUIRE_MSG(frustum.Intersects(Sphere{ Vector3(0), -1 }), "Unknown light sphere must remain visible");

	// Many boxes at once give what one at a time does, also at the planes and for unknown bounds
	Frustum::BoxBatch<256> Boxes;
	std::array<Box, 256> Single;
	u32 Seed = 1;
	const auto Next = [&Seed](float Range) { Seed = Seed * 1664525u + 1013904223u; return ((Seed >> 8) / float(1 << 24) * 2.0f - 1.0f) * Range; };
	for (size_t i = 0; i < Single.size(); i++)
	{
		const Vector3 Center(Next(12), Next(12), Next(12));
		const Vector3 Extent(fabsf(Next(3)), fabsf(Next(3)), fabsf(Next(3)));
		Single[i] = i % 32 == 0 ? Box(Vector3(1), Vector3(-1)) : Box(Center - Extent, Center + Extent);
		Boxes.Add(Single[i]);
	}
	float Margins[256];
	frustum.CalcMargins(Boxes, Margins);
	int Visible = 0;
	for (size_t i = 0; i < Single.size(); i++)
	{
		REQUIRE_MSG((Margins[i] >= 0.0f) == frustum.Intersects(Single[i]), "A batch of boxes disagrees with the single test");
		Visible += Margins[i] >= 0.0f ? 1 : 0;
	}
	REQUIRE_MSG(Visible > 16 && Visible < 240, "The boxes should be a mix of visible and not");

	const std::array<Vector3, 4> Outside = { Vector3(3, -1, -1), Vector3(3, 1, -1), Vector3(3, -1, -2), Vector3(3, 1, -2) };
	REQUIRE_MSG(!frustum.Intersects(Outside), "Convex bounds outside frustum accepted");
	REQUIRE_MSG(frustum.Intersects(Outside, 2), "World-space receiver bias margin was ignored");
	const std::array<Vector3, 2> Crossing = { Vector3(-10, 0, -2), Vector3(10, 0, -2) };
	REQUIRE_MSG(frustum.Intersects(Crossing), "Crossing convex bounds with no inside vertices rejected");

	Matrix guard(1);
	guard.M[0][0] = guard.M[1][1] = 504.0f / 512;
	const Box seam(Vector3(1.01f, 0, -1), Vector3(1.01f, 0, -1));
	REQUIRE_MSG(!frustum.Intersects(seam) && Frustum(guard * projection, Frustum::DepthRange::ZeroToOne).Intersects(seam),
	    "PCF guard-band caster rejected");
	Matrix ortho;
	ortho.Ortho(-2, 2, -2, 2, 0, 20);
	REQUIRE_MSG(Frustum(ortho, Frustum::DepthRange::ZeroToOne).Intersects(Box(Vector3(-1, -1, -15), Vector3(1, 1, -14))),
	    "Directional caster extrusion rejected");
	REQUIRE_MSG(!Frustum(ortho, Frustum::DepthRange::ZeroToOne).Intersects(Box(Vector3(3, 0, -15), Vector3(4, 1, -14))),
	    "Directional side-plane rejection failed");
	REQUIRE_MSG(BoxSphereIntersection(Box(Vector3(2, -1, -1), Vector3(3, 1, 1)), { Vector3(0), 2 }),
	    "Sphere-tangent caster rejected");
	REQUIRE_MSG(!BoxSphereIntersection(Box(Vector3(3), Vector3(4)), { Vector3(0), 2 }),
	    "Distant caster accepted by light range");
	REQUIRE_MSG(BoxSphereIntersection(Box(Vector3(2.0001f, -1, -1), Vector3(3, 1, 1)), { Vector3(0), 2 }, 0.0002f),
	    "Conservative sphere tolerance must retain near-tangent bounds");
	REQUIRE_MSG(!BoxSphereIntersection(Box(Vector3(2.0001f, -1, -1), Vector3(3, 1, 1)), { Vector3(0), 2 }),
	    "Exact sphere test must not inherit shadow culling tolerance");
	const Box unknown(Vector3(1), Vector3(-1));
	REQUIRE_MSG(!unknown.IsValid(), "Inverted box must be invalid");
	REQUIRE_MSG(frustum.Intersects(unknown) && BoxSphereIntersection(unknown, { Vector3(0), 1 }),
	    "Unknown bounds must remain visible");
	const Box invalid(Vector3(std::numeric_limits<float>::quiet_NaN()), Vector3(1));
	REQUIRE_MSG(!invalid.IsValid(), "Non-finite box must be invalid");
	REQUIRE_MSG(frustum.Intersects(invalid) && BoxSphereIntersection(invalid, { Vector3(0), 1 }),
	    "Non-finite bounds must remain visible");

	const Box    base(Vector3(-1, -2, -3), Vector3(2, 3, 4));
	const Matrix transform(
	    Vector4(0, -2, 0, 5), Vector4(-3, 0, 0, -4), Vector4(0.2f, 0, 0.5f, -10), Vector4(0, 0, 0, 1));
	const Box transformed = base.CalcTransformedBox(transform);
	REQUIRE_MSG(base.IsValid() && transformed.IsValid(), "Valid transformed box rejected");
	REQUIRE_MSG(!unknown.CalcTransformedBox(transform).IsValid(), "Transform must preserve unknown bounds");

	for (int corner = 0; corner < 8; ++corner)
	{
		const Vector3 p(corner & 1 ? base.Min.X : base.Max.X, corner & 2 ? base.Min.Y : base.Max.Y,
		    corner & 4 ? base.Min.Z : base.Max.Z);
		REQUIRE_MSG(Contains(transformed, (transform * Vector4(p, 1)).XYZ()), "Negative-scale/sheared bound lost a corner");
	}

	const std::array<Box, 2>   morphs              = { Box(Vector3(-2, 0, -1), Vector3(3, 1, 4)),
		Box(Vector3(-1, -2, 0), Vector3(1, 2, 1)) };
	const std::array<float, 2> weights             = { -2, 1.5f };
	std::array<Matrix, 2>      skins               = { Matrix(1), Matrix(1) };
	skins[0].M[0][3]                               = 15;
	skins[1].M[2][3]                               = -20;
	const Box                             animated = base.CalcDeformedBox(morphs, weights, skins);
	std::mt19937                          random(456);
	std::uniform_real_distribution<float> uniform(0, 1);

	for (int i = 0; i < 1000; ++i)
	{
		const auto sample = [&uniform, &random](const Box& box)
		{ return box.Min + box.CalcSize() * Vector3(uniform(random), uniform(random), uniform(random)); };
		Vector3 p = sample(base);

		for (size_t j = 0; j < morphs.size(); ++j)
		{
			p += sample(morphs[j]) * weights[j];
		}

		REQUIRE_MSG(Contains(animated, p), "Unweighted animated vertex lost");
		const float   blend   = uniform(random);
		const Vector3 skinned = ((skins[0] * Vector4(p, 1)) * blend + (skins[1] * Vector4(p, 1)) * (1 - blend)).XYZ();
		REQUIRE_MSG(Contains(animated, skinned), "Skinned/morphed animated vertex lost");
	}

}

///////////////////////////////////////////////////////////////////////////////////////////////////
// Cases

TEST_CASE(Rendering, BufferDescriptors)       { TestBufferDescriptors(); }
TEST_CASE(Rendering, RadianceCacheUpdateGrid) { TestRadianceCacheUpdateGrid(); }
TEST_CASE(Rendering, ShaderDebugStrings)      { TestShaderDebugStrings(); }
TEST_CASE(Rendering, RasterCoverageShaders)   { TestRasterCoverageShaders(Columbus::Testing::GetExecutableDirectory() / "PrecompiledShaders"); }
TEST_CASE(Rendering, SecondaryShadowShaders)  { TestSecondaryShadowShaders(Columbus::Testing::GetExecutableDirectory() / "PrecompiledShaders"); }
TEST_CASE(Rendering, MatrixInversion)         { TestMatrixInversion(); }
TEST_CASE(Rendering, ShadowCulling)           { TestShadowCulling(); }

TEST_CASE(Rendering, ShadowAtlasAllocator)
{
	using namespace Columbus;
	ShadowAtlasAllocator                          allocator(4096);
	std::vector<ShadowAtlasAllocator::Allocation> blocks;

	for (int i = 0; i < 4; ++i)
	{
		auto block = allocator.Allocate(2048);
		REQUIRE_MSG(block.has_value(), "Four 2K blocks must fit a 4K atlas");

		for (auto other : blocks)
		{
			REQUIRE_MSG(!Overlap(*block, other), "Allocated blocks overlap");
		}

		blocks.push_back(*block);
	}

	REQUIRE_MSG(!allocator.Allocate(32), "Full atlas must reject further allocations");
	REQUIRE_MSG(allocator.Free(blocks[1]), "Free failed");
	REQUIRE_MSG(!allocator.Free(blocks[1]), "Double free must fail");
	auto replacement = allocator.Allocate(2048);
	REQUIRE_MSG(replacement && *replacement == blocks[1], "Freed block should be reused without moving other blocks");

	for (auto block : blocks)
	{
		REQUIRE_MSG(allocator.Free(block), "Free failed");
	}

	auto whole = allocator.Allocate(4096);
	REQUIRE_MSG(whole.has_value(), "Free siblings must coalesce to the full atlas");
	REQUIRE_MSG(allocator.Free(*whole), "Full-atlas free failed");
	REQUIRE_MSG(!allocator.Allocate(33) && !allocator.Allocate(8192), "Invalid request accepted");
	REQUIRE_MSG(!allocator.Free({ 1, 0, 32 }), "Misaligned free accepted");

	std::mt19937 random(123);
	blocks.clear();

	for (int iteration = 0; iteration < 20000; ++iteration)
	{
		if (!blocks.empty() && random() % 3 == 0)
		{
			auto index = random() % blocks.size();
			REQUIRE_MSG(allocator.Free(blocks[index]), "Random free failed");
			blocks.erase(blocks.begin() + index);
		}
		else if (auto block = allocator.Allocate(32u << (random() % 7)))
		{
			REQUIRE_MSG(block->X + block->Size <= 4096 && block->Y + block->Size <= 4096, "Out of bounds allocation");

			for (auto other : blocks)
			{
				REQUIRE_MSG(!Overlap(*block, other), "Random allocations overlap");
			}

			blocks.push_back(*block);
		}
	}

	for (auto block : blocks)
	{
		REQUIRE_MSG(allocator.Free(block), "Final free failed");
	}

	REQUIRE_MSG(allocator.Allocate(4096).has_value(), "Random allocations failed to coalesce");
}

TEST_CASE(Rendering, ReverseZOrthographicProjection)
{
	using namespace Columbus;

	Matrix projection;
	projection.Ortho(-3, 5, -2, 6, 0.2f, 200);
	auto nearPoint = projection * Vector4(-3, -2, -0.2f, 1);
	auto farPoint  = projection * Vector4(5, 6, -200, 1);
	REQUIRE_MSG(fabsf(nearPoint.X + 1) < 1e-5f && fabsf(nearPoint.Y + 1) < 1e-5f && fabsf(nearPoint.Z - 1) < 1e-5f,
	    "Incorrect orthographic near mapping");
	REQUIRE_MSG(fabsf(farPoint.X - 1) < 1e-5f && fabsf(farPoint.Y - 1) < 1e-5f && fabsf(farPoint.Z) < 1e-5f,
	    "Incorrect reverse-Z far mapping");
}

TEST_CASE(Rendering, LightShadowPropertiesSerialisation)
{
	using namespace Columbus;
	ALight source;
	source.Shadows            = true;
	source.RayTracedShadows   = false;
	source.ShadowResolution   = 2048;
	source.ShadowDepthBias    = 0.003f;
	source.ShadowNormalBias   = 0.04f;
	source.ShadowSlopeBias    = 2;
	source.ShadowFilterRadius = 2;
	source.ShadowNearPlane    = 0.1f;
	source.ShadowDistance     = 80;
	source.ShadowCascadeCount = 3;
	source.ShadowSplitLambda  = 0.8f;
	source.ShadowCascadeBlend = 0.2f;
	source.ShadowConeAngle    = 160;
	nlohmann::json json;
	Reflection_SerialiseStructJson(source, json);
	ALight restored;
	Reflection_DeserialiseStructJson(restored, json);
	nlohmann::json roundtrip;
	Reflection_SerialiseStructJson(restored, roundtrip);
	REQUIRE_MSG(json == roundtrip, "Reflected light properties did not roundtrip through JSON");
	REQUIRE_MSG(json["ShadowResolution"] == 2048 && json["RayTracedShadows"] == false, "Missing light shadow properties");
	json.erase("RayTracedShadows");
	ALight legacy;
	Reflection_DeserialiseStructJson(legacy, json);
	REQUIRE_MSG(legacy.RayTracedShadows, "Legacy lights must default to ray-traced shadows");
}

// ---- Mesh geometry format (Graphics/Mesh.h) -------------------------------------------------

namespace
{
	using namespace Columbus;

	// A bumpy UV sphere, Offset and Scale in mesh units
	MeshPrimitive MakeTestMesh(float Scale, const Vector3& Offset, float UVScale)
	{
		constexpr int Rings = 48, Sides = 64;
		MeshPrimitive Result;
		CPUMeshResource& Mesh = Result.CPU;
		for (int r = 0; r <= Rings; r++)
			for (int s = 0; s <= Sides; s++)
			{
				const float Theta = 3.14159265f * r / Rings, Phi = 6.28318531f * s / Sides;
				const Vector3 N(sinf(Theta) * cosf(Phi), cosf(Theta), sinf(Theta) * sinf(Phi));
				Mesh.Vertices.push_back(Offset + N * (Scale * (1.0f + 0.05f * sinf(Phi * 7.0f))));
				Mesh.Normals.push_back(N);
				Mesh.Tangents.push_back(Vector4(-sinf(Phi), 0.0f, cosf(Phi), s % 2 ? 1.0f : -1.0f));
				Mesh.UV1.push_back(Vector2(float(s) / Sides, float(r) / Rings) * UVScale);
				Mesh.UV2.push_back(Vector2(float(s) / Sides, float(r) / Rings));
			}
		for (int r = 0; r < Rings; r++)
			for (int s = 0; s < Sides; s++)
			{
				const u32 A = r * (Sides + 1) + s, B = A + Sides + 1;
				for (u32 i : { A, B, A + 1, A + 1, B, B + 1 })
					Mesh.Indices.push_back(i);
			}
		// clusters of deformable meshes keep their source vertices, which the checks use
		Mesh.BoneIndices.resize(Mesh.Vertices.size());
		Mesh.BoneWeights.resize(Mesh.Vertices.size());
		return Result;
	}

	void CheckMeshClusters(const MeshPrimitive& Primitive, u32 ExpectedFlags)
	{
		const CPUMeshResource& Mesh = Primitive.CPU;
		const MeshClusterData& Data = Primitive.Clusters;
		REQUIRE(Data.IsCurrentFor(Mesh));
		REQUIRE(Data.LODs.size() > 1);
		CHECK(Data.Flags == ExpectedFlags);

		for (size_t l = 0; l < Data.LODs.size(); l++)
		{
			const MeshLODData& LOD = Data.LODs[l];
			const u8*  Block = reinterpret_cast<const u8*>(LOD.Block.data());
			const u16* TriangleClusters = reinterpret_cast<const u16*>(Block + LOD.TriangleClusters);
			u32 Vertices = 0, Triangles = 0;
			bool bTable = LOD.TriangleClusters != 0, bIndices = true;
			for (u32 c = 0; c < LOD.ClusterCount; c++)
			{
				const MeshCluster& Cluster = LOD.GetClusters()[c];
				REQUIRE(Cluster.VertexOffset == Vertices && Cluster.TriangleOffset == Triangles);
				REQUIRE(Cluster.GetVertexCount() <= MeshClusterMaxVertices && Cluster.GetTriangleCount() <= MeshClusterMaxTriangles);
				for (u32 t = 0; t < Cluster.GetTriangleCount(); t++)
				{
					bTable = bTable && TriangleClusters[Triangles + t] == c;
					for (int k = 0; k < 3; k++)
						bIndices = bIndices && LOD.GetTriangles()[(Triangles + t) * 3 + k] < Cluster.GetVertexCount();
				}
				Vertices  += Cluster.GetVertexCount();
				Triangles += Cluster.GetTriangleCount();
			}
			CHECK(bTable);
			CHECK(bIndices);
			CHECK(Vertices == LOD.VertexCount && Triangles == LOD.TriangleCount);
			CHECK(Data.MakeTriangleList((u32)l).size() == size_t(LOD.TriangleCount) * 3);
		}

		// LOD 0 is the source geometry: the same triangles, and vertices within the grids' precision
		const MeshLODData& LOD = Data.LODs[0];
		const u8* Block = reinterpret_cast<const u8*>(LOD.Block.data());
		REQUIRE(LOD.TriangleCount * 3 == Mesh.Indices.size());

		// every LOD's vertices are source vertices, and LOD 0 has them all: deformed instances share them
		size_t AllVertices = 0;
		for (const MeshLODData& L : Data.LODs)
			AllVertices += L.VertexCount;
		REQUIRE(Data.SourceVertices.size() == AllVertices);
		std::vector<bool> InLOD0(Mesh.Vertices.size());
		for (u32 v = 0; v < LOD.VertexCount; v++)
			InLOD0[Data.SourceVertices[v]] = true;
		CHECK(std::all_of(Data.SourceVertices.begin(), Data.SourceVertices.end(), [&](u32 v) { return InLOD0[v]; }));

		auto Triangles = [](std::vector<u32> List)
		{
			std::vector<std::array<u32, 3>> Result;
			for (size_t i = 0; i < List.size(); i += 3)
			{
				std::array<u32, 3> T{ List[i], List[i + 1], List[i + 2] };
				std::rotate(T.begin(), std::min_element(T.begin(), T.end()), T.end()); // keeps the winding
				Result.push_back(T);
			}
			std::sort(Result.begin(), Result.end());
			return Result;
		};
		std::vector<u32> List = Data.MakeTriangleList(0);
		for (u32& Index : List)
			Index = Data.SourceVertices[Index];
		CHECK(Triangles(List) == Triangles(Mesh.Indices));

		float PositionError = 0, NormalError = 0, TangentError = 0, UV1Error = 0, UV2Error = 0;
		bool bSigns = true, bInBounds = true;
		for (u32 c = 0; c < LOD.ClusterCount; c++)
		{
			const MeshCluster& Cluster = LOD.GetClusters()[c];
			for (u32 v = Cluster.VertexOffset; v < Cluster.VertexOffset + Cluster.GetVertexCount(); v++)
			{
				const u32 Source = Data.SourceVertices[v];
				Vector3 Position;
				u32 Tangent;
				if (Data.Flags & MeshFlagFloatPositions)
				{
					memcpy(&Position, Block + LOD.Positions + v * 16, 12);
					memcpy(&Tangent, Block + LOD.Positions + v * 16 + 12, 4);
				}
				else
				{
					i16 Q[4];
					memcpy(Q, Block + LOD.Positions + v * 8, 8);
					Position = Data.PositionCentre + Vector3((float)Q[0], (float)Q[1], (float)Q[2]) * Data.PositionStep;
					Tangent  = (u16)Q[3];
				}
				PositionError = std::max(PositionError, (Position - Mesh.Vertices[Source]).Length());
				bInBounds = bInBounds && (Position - Vector3(Cluster.Center[0], Cluster.Center[1], Cluster.Center[2])).Length() <= Cluster.Radius * 1.0001f + 1e-5f;

				u32 Normal;
				memcpy(&Normal, Block + LOD.Normals + v * 4, 4);
				Vector3 X, Y;
				const Vector4 T = DecodeMeshTangent(Normal, Tangent);
				const Vector4 S = Mesh.Tangents[Source];
				NormalError  = std::max(NormalError, (DecodeMeshNormal(Normal, X, Y) - Mesh.Normals[Source]).Length());
				TangentError = std::max(TangentError, (Vector3(T.X, T.Y, T.Z) - Vector3(S.X, S.Y, S.Z)).Length());
				bSigns = bSigns && T.W == S.W;

				Vector2 UV;
				if (Data.Flags & MeshFlagFloatUV1)
					memcpy(&UV, Block + LOD.UV1 + v * 8, 8);
				else
				{
					u16 Q[2];
					memcpy(Q, Block + LOD.UV1 + v * 4, 4);
					UV = Vector2(Cluster.UVMin[0] + Q[0] * Cluster.UVStep, Cluster.UVMin[1] + Q[1] * Cluster.UVStep);
				}
				UV1Error = std::max({ UV1Error, fabsf(UV.X - Mesh.UV1[Source].X), fabsf(UV.Y - Mesh.UV1[Source].Y) });
				u16 Q[2];
				memcpy(Q, Block + LOD.UV2 + v * 4, 4);
				UV2Error = std::max({ UV2Error, fabsf(Q[0] / 65535.0f - Mesh.UV2[Source].X), fabsf(Q[1] / 65535.0f - Mesh.UV2[Source].Y) });
			}
		}
		CHECK(PositionError <= MeshMaxPositionStep);
		CHECK(NormalError < 1e-4f);
		CHECK(TangentError < 4e-4f);
		CHECK(bSigns);
		CHECK(bInBounds);
		CHECK(UV1Error <= MeshMaxUVStep * 0.5f);
		CHECK(UV2Error <= 1.0f / 65535.0f);
	}
}

TEST_CASE(Rendering, MeshClusterFormat)
{
	MeshPrimitive Small = MakeTestMesh(1.0f, Vector3(3.0f, 0.5f, -2.0f), 1.0f);
	BuildMeshClusters(Small, {});
	CheckMeshClusters(Small, 0);

	// too big for the position grid, and UVs for theirs
	MeshPrimitive Big = MakeTestMesh(200.0f, Vector3(0.0f), 4000.0f);
	BuildMeshClusters(Big, {});
	CheckMeshClusters(Big, MeshFlagFloatPositions | MeshFlagFloatUV1);
}

// Bounds from per-bone bounds hold every posed vertex and are tighter than the whole mesh under every bone
TEST_CASE(Rendering, SkinnedBoundsPerBone)
{
	// a bar along X whose far half swings up: bone 0 holds x < 1, bone 1 x > 1, blended around it
	std::vector<Vector3> Vertices;
	std::vector<Vector2> Weights;
	std::vector<Box> BoneBounds(3, Box(Vector3(FLT_MAX), Vector3(-FLT_MAX)));
	Box Rest(Vector3(FLT_MAX), Vector3(-FLT_MAX));
	auto Include = [](Box& B, const Vector3& V) { B.Min = Vector3::Min(B.Min, V); B.Max = Vector3::Max(B.Max, V); };
	for (int i = 0; i <= 100; i++)
	{
		const Vector3 V(i * 0.02f, i % 2 ? 0.05f : -0.05f, 0.0f);
		const float W = std::clamp((V.X - 0.9f) * 5.0f, 0.0f, 1.0f);
		Vertices.push_back(V);
		Weights.push_back(Vector2(1.0f - W, W));
		Include(Rest, V);
		if (W < 1.0f) Include(BoneBounds[1], V);
		if (W > 0.0f) Include(BoneBounds[2], V);
	}
	Matrix Skins[2] = { Matrix(1), Matrix(1) };
	Skins[1].M[0][0] = 0; Skins[1].M[0][1] = -1; Skins[1].M[0][3] = 1; // 90 degrees about (1, 0, 0)
	Skins[1].M[1][0] = 1; Skins[1].M[1][1] = 0;  Skins[1].M[1][3] = -1;

	const Box Tight = Rest.CalcDeformedBox({}, {}, Skins, BoneBounds);
	const Box Loose = Rest.CalcDeformedBox({}, {}, Skins);
	REQUIRE(Tight.IsValid() && Loose.IsValid());
	for (size_t i = 0; i < Vertices.size(); i++)
	{
		const Vector3 P = (Skins[0] * Vector4(Vertices[i], 1)).XYZ() * Weights[i].X + (Skins[1] * Vector4(Vertices[i], 1)).XYZ() * Weights[i].Y;
		CHECK(P.X >= Tight.Min.X - 1e-5f && P.X <= Tight.Max.X + 1e-5f && P.Y >= Tight.Min.Y - 1e-5f && P.Y <= Tight.Max.Y + 1e-5f);
	}
	CHECK(Tight.CalcSize().Length() < Loose.CalcSize().Length() * 0.8f);
}

// Round coordinates are stored exactly, so meshes of different sizes built to touch still do
TEST_CASE(Rendering, MeshPositionGridKeepsRoundCoordinates)
{
	for (const float Size : { 0.25f, 1.0f, 2.5f, 7.75f, 30.0f })
	{
		MeshPrimitive Primitive;
		CPUMeshResource& Mesh = Primitive.CPU;
		Mesh.Vertices = { Vector3(0, 0, 0), Vector3(Size, 0, 0), Vector3(Size, 0, Size + 0.5f) }; // flat in Y
		Mesh.Normals.assign(3, Vector3(0, 1, 0));
		Mesh.Tangents.assign(3, Vector4(1, 0, 0, 1));
		Mesh.UV1.assign(3, Vector2(0.0f, 0.0f));
		Mesh.Indices = { 0, 1, 2 };
		Mesh.BoneIndices.resize(3);
		BuildMeshClusters(Primitive, {});

		const MeshClusterData& Data = Primitive.Clusters;
		REQUIRE(Data.LODs.size() == 1 && (Data.Flags & MeshFlagFloatPositions) == 0);
		CHECK(Data.PositionStep.Y > 0.0f);
		for (u32 v = 0; v < 3; v++)
		{
			i16 Q[4];
			memcpy(Q, reinterpret_cast<const u8*>(Data.LODs[0].Block.data()) + Data.LODs[0].Positions + v * 8, 8);
			const Vector3 Position = Data.PositionCentre + Vector3((float)Q[0], (float)Q[1], (float)Q[2]) * Data.PositionStep;
			const Vector3 Source   = Mesh.Vertices[Data.SourceVertices[v]];
			CHECK(Position.X == Source.X && Position.Y == Source.Y && Position.Z == Source.Z);
		}
	}
}

// What the 64 byte mesh and material records pack must come out as it went in
TEST_CASE(Rendering, PackedRecords)
{
	std::mt19937 Random(11);
	const auto Share = [&] { return (Random() % 10001) / 10000.0f; };

	for (u32 i = 0; i < 100000; i++)
	{
		const float   Brightness = std::exp2(Share() * 24 - 12);
		const Vector3 Colour(Share() * Brightness, Share() * Brightness, Share() * Brightness);
		const Vector3 Back  = UnpackSharedExponent(PackSharedExponent(Colour));
		const float   Error = std::max({ Colour.X, Colour.Y, Colour.Z }) / 511;
		CHECK(std::abs(Back.X - Colour.X) <= Error && std::abs(Back.Y - Colour.Y) <= Error && std::abs(Back.Z - Colour.Z) <= Error);
	}
	CHECK(PackSharedExponent(Vector3(0, 0, 0)) == 0);
	CHECK(PackSharedExponent(Vector3(-1, NAN, 0)) == 0);
	CHECK(UnpackSharedExponent(PackSharedExponent(Vector3(1, 0.5f, 40))).Z == 40);

	for (u32 i = 0; i < 100000; i++)
	{
		const u32 Atlas = (1 + Random() % 1024) * 4, Size = 1 + Random() % Atlas, X = Random() % (Atlas - Size + 1), Y = Random() % (Atlas - Size + 1);
		const float Texel = 1.0f / Atlas;
		const int   Texture = (int)(Random() % 2001) - 1;
		u32 Packed[2];
		PackLightmapPlacement(Texture, Atlas, Vector4(Size * Texel, Size * Texel, X * Texel, Y * Texel), Packed);
		// as LightmapTexture(), LightmapAtlasSize() and LightmapScaleOffset() in GPUScene.hlsli
		CHECK((Packed[0] & 0xFFFF) == (Texture < 0 ? 0xFFFF : (u32)Texture) && ((Packed[0] >> 16) & 0x7FF) * 4 == Atlas);
		CHECK(((Packed[0] >> 27) | ((Packed[1] >> 24) << 5)) == Size && (Packed[1] & 0xFFF) == X && ((Packed[1] >> 12) & 0xFFF) == Y);
	}

	// Waters keep their number while they are water, and 0 stays what all else has
	GPUScene Scene;
	const u32 A = Scene.SetWater(0, { 0, 1.5f, 7 }), B = Scene.SetWater(0, { 64, 0, 8 });
	CHECK(A != 0 && B != 0 && A != B);
	CHECK(Scene.SetWater(A, { 128, 2.5f, 7 }) == A && Scene.Waters[A].Map == 128);
	CHECK(Scene.SetWater(0, {}) == 0);
	CHECK(Scene.SetWater(A, {}) == 0);
	CHECK(Scene.SetWater(0, { 0, 0, 9 }) == A && Scene.Waters[B].Map == 64);
	CHECK(Scene.Waters[0] == GPUWaterCompact{});
}

// Uploading only the ranges GPUScene hands out must leave the buffer as uploading everything would,
// whatever is added, moved, stopped, relit or removed in between, drawn or not
TEST_CASE(Rendering, ChangedMeshRecordsMatchUploadingAll)
{
	struct HRecord
	{
		Matrix  Transform, PrevTransform;
		Vector4 Lightmap;
		u32     Material, Flags;
	};
	const auto MakeRecord = [](const GPUSceneMesh& Mesh)
	{
		HRecord Record;
		memset(&Record, 0, sizeof(Record));
		Record.Transform     = Mesh.Transform;
		Record.PrevTransform = Mesh.PrevTransform;
		Record.Lightmap      = Mesh.LightmapScaleOffset;
		Record.Material      = Mesh.MaterialId.index;
		Record.Flags         = (Mesh.MotionHistoryValid ? 1 : 0) | (Mesh.CastShadows ? 2 : 0) | (Mesh.VisibleInMainView ? 4 : 0) | (Mesh.DecalLayers << 8);
		return Record;
	};

	Mesh2 Asset;
	Asset.Primitives.resize(2);
	struct HThing
	{
		HStableMeshInstanceId Id;
		Matrix Transform = Matrix(1);
		HGPUMaterial Materials[2]{};
		bool Shadows = true, Visible = true;
		u32  Layers  = 1;
		Matrix Drawn = Matrix(1); // where it was in the last frame drawn
		bool bDrawn  = false;
	};
	const auto State = [](const HThing& Thing)
	{
		return GPUSceneMeshInstanceState{ .Transform = Thing.Transform, .Materials = Thing.Materials,
			.CastShadows = Thing.Shadows, .VisibleInMainView = Thing.Visible, .DecalLayers = Thing.Layers };
	};

	GPUScene Scene;
	std::vector<HThing>  Things;
	std::vector<HRecord> Buffer;
	std::mt19937 Random(7);
	const auto Chance = [&](u32 Percent) { return Random() % 100 < Percent; };
	const auto Add = [&]
	{
		HThing Thing;
		Thing.Transform.SetColumn(3, Vector4((float)(Random() % 100), 0, 0, 1));
		Thing.Id = Scene.AddMeshInstance(Asset, State(Thing));
		Things.push_back(Thing);
	};
	for (u32 i = 0; i < 300; i++)
		Add();

	u32 Uploaded = 0;
	for (u32 Frame = 0; Frame < 600; Frame++)
	{
		const bool bQuiet = Frame % 50 >= 40; // nothing happens for a while
		Scene.SavePreviousMeshTransforms();

		for (u32 Change = bQuiet ? 0 : Random() % 6; Change > 0; Change--)
		{
			HThing& Thing = Things[Random() % Things.size()];
			switch (Random() % 6)
			{
			case 0: Thing.Transform.SetColumn(3, Vector4((float)(Random() % 100), 1, 0, 1)); break;
			case 1: Thing.Materials[Random() % 2].index = Random() % 8; break;
			case 2: Thing.Shadows = !Thing.Shadows; break;
			case 3: Thing.Visible = !Thing.Visible; break;
			case 4: Thing.Layers = Random() % 4; break;
			case 5: Scene.SetMeshInstanceLightmap(Thing.Id, 0, 64, Vector4((float)(Random() % 9))); break;
			}
			Scene.UpdateMeshInstance(Thing.Id, State(Thing));
		}
		if (!bQuiet && Chance(20))
			Add();
		if (!bQuiet && Chance(20))
		{
			const size_t Index = Random() % Things.size();
			Scene.RemoveMeshInstance(Things[Index].Id);
			Things.erase(Things.begin() + Index);
		}

		// not drawn, once or by several views
		const u32 Views = !bQuiet && Chance(5) ? 0 : 1 + Random() % 2;
		for (u32 View = 0; View < Views; View++)
		{
			Buffer.resize(Scene.Meshes.Size());
			u32 Count = 0;
			for (const GPUScene::HMeshRange& Range : Scene.TakeChangedMeshes())
			{
				REQUIRE(Range.Count > 0 && Range.First + Range.Count <= Scene.Meshes.Size());
				for (u32 i = Range.First; i < Range.First + Range.Count; i++)
					Buffer[i] = MakeRecord(Scene.Meshes[i]);
				Count += Range.Count;
			}
			Uploaded += Count;
			if (Frame % 50 >= 42)
				CHECK(Count == 0); // settled
			for (u32 i = 0; i < Scene.Meshes.Size(); i++)
			{
				const HRecord Expected = MakeRecord(Scene.Meshes[i]);
				REQUIRE(memcmp(&Buffer[i], &Expected, sizeof(HRecord)) == 0);
			}
		}

		// and the motion is right: from where it was drawn last frame, or none
		for (HThing& Thing : Things)
		{
			for (HStableMeshId Id : Scene.MeshInstances.Get(Thing.Id)->Primitives)
			{
				const GPUSceneMesh& Mesh = *Scene.Meshes.Get(Id);
				CHECK(Mesh.MotionHistoryValid == Thing.bDrawn);
				if (Thing.bDrawn)
					CHECK(memcmp(&Mesh.PrevTransform, &Thing.Drawn, sizeof(Matrix)) == 0);
			}
			Thing.Drawn  = Thing.Transform;
			Thing.bDrawn = Views > 0;
		}
	}
	CHECK(Uploaded < 600 * 600 / 4);
}
