#pragma once

#include "Graphics/Mesh.h"
#include "System/File.h"
#include <span>

namespace Columbus
{

	// Mesh asset import/cook/load helpers. Runtime GPU upload stays in World/Graphics.
	Mesh2* LoadMeshAssetFromFile(const char* Path);
	// From an open .cas file (or its bytes), on any thread
	Mesh2* ReadMeshAsset(const char* Path, DataStream& File);
	Mesh2* CreateMeshAssetFromPrimitives(std::span<const CPUMeshResource> MeshPrimitives, std::span<const MeshMorph> Morphs, const char* SourcePath);
	Mesh2* ImportMeshAssetFromSource(const char* SourcePath);
	Mesh2* RebuildMeshAssetForEditor(const Mesh2& SourceAsset);
	// Builds what is saved with the mesh so that loading doesn't have to: clusters, LODs and collision.
	// What is current is kept. False: all of it was.
	bool CookMeshAsset(Mesh2& Mesh);
	// Cooks the mesh first
	bool SaveMeshAssetToFile(const Mesh2& Mesh, const char* Path);

}
