/*
 * PrimeXT World Map (PXWM) v1 format support.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

namespace pxwm
{
	constexpr uint8_t kMagic[4] = { 'P', 'X', 'W', 'M' };
	constexpr uint16_t kVersionMajor = 1;
	constexpr uint16_t kVersionMinor = 0;
	constexpr uint32_t kHeaderSize = 64;
	constexpr uint32_t kDirectoryEntrySize = 48;
	constexpr uint64_t kGlobalCellId = UINT64_MAX;
	constexpr uint32_t kDefaultCellSize = 4096;
	constexpr int64_t kWorldLimitV1 = int64_t(1) << 20;
	// Transitional V1 network limit: PROTOCOL_VERSION 49 carries entity origins as
	// signed 16-bit integers in world units (ENGINE_WRITE_LARGE_COORD). Until the
	// cell-local PXWM network path is negotiated, networked entities must stay in
	// this range; static geometry and lighting data are not limited by it.
	constexpr double kNetworkRangeV1 = 32767.0;

	inline bool IsWithinNetworkRangeV1(const double origin[3]) noexcept
	{
		for (int a = 0; a < 3; ++a)
			if (!std::isfinite(origin[a]) || origin[a] < -kNetworkRangeV1 || origin[a] > kNetworkRangeV1)
				return false;
		return true;
	}
	constexpr uint32_t kChunkAlignment = 16;
	constexpr uint32_t kMaxChunkUncompressed = 256u * 1024u * 1024u;
	constexpr uint32_t kMaxChunkCount = 1u << 20;

	constexpr uint32_t FourCC(char a, char b, char c, char d)
	{
		return uint32_t(uint8_t(a))
			| (uint32_t(uint8_t(b)) << 8)
			| (uint32_t(uint8_t(c)) << 16)
			| (uint32_t(uint8_t(d)) << 24);
	}

	enum ChunkType : uint32_t
	{
		kChunkInfo = FourCC('I', 'N', 'F', 'O'),
		kChunkStrings = FourCC('S', 'T', 'R', 'S'),
		kChunkMaterials = FourCC('M', 'A', 'T', 'L'),
		kChunkEntities = FourCC('E', 'N', 'T', 'S'),
		kChunkCells = FourCC('C', 'E', 'L', 'L'),
		kChunkGeometry = FourCC('G', 'E', 'O', 'M'),
		kChunkCollision = FourCC('C', 'O', 'L', 'L'),
		kChunkLightmaps = FourCC('L', 'M', 'A', 'P'),
		kChunkWorldLights = FourCC('W', 'L', 'G', 'T'),
		kChunkLightProbes = FourCC('L', 'P', 'R', 'B'),
		kChunkVisibility = FourCC('V', 'I', 'S', 'I'),
		kChunkPatches = FourCC('P', 'A', 'T', 'C'),
		kChunkAssets = FourCC('A', 'S', 'E', 'T'),
		kChunkCubemaps = FourCC('C', 'U', 'B', 'E'),
		kChunkClipHulls = FourCC('H', 'U', 'L', 'L'),
		kChunkBakedLighting = FourCC('L', 'M', 'U', 'V'),
		kChunkAmbientProbes = FourCC('A', 'M', 'B', 'P'),
		kChunkTextures = FourCC('M', 'T', 'E', 'X'),
		kChunkSurfaceFaces = FourCC('F', 'A', 'C', 'E'),
		kChunkLightSources = FourCC('L', 'S', 'R', 'C'),
		kChunkModelLight = FourCC('M', 'L', 'I', 'T'),
	};

	enum ChunkFlags : uint16_t
	{
		kChunkFlagRequired = 1u << 0,
		kChunkCodecShift = 1,
		kChunkCodecMask = 3u << kChunkCodecShift,
		kChunkCodecStored = 0u,
		kChunkCodecLz4 = 1u,
	};

	enum Feature : uint64_t
	{
		kFeatureCells = uint64_t(1) << 0,
		kFeatureMesh = uint64_t(1) << 1,
		kFeatureSeparateCollision = uint64_t(1) << 2,
		kFeatureCurveSource = uint64_t(1) << 3,
		kFeatureLightmapLdr = uint64_t(1) << 4,
		kFeatureLightmapHdr = uint64_t(1) << 5,
		kFeatureLightProbes = uint64_t(1) << 6,
		kFeatureVisibilityCells = uint64_t(1) << 7,
		kFeatureCompressionLz4 = uint64_t(1) << 8,
	};

	enum class Format
	{
		Unknown,
		Bsp29,
		Bsp30,
		Bsp2,
		Pxwm,
	};

	Format DetectFormat(const uint8_t *data, size_t size);
	bool IsKnownRequiredFeature(uint64_t bit);
	bool IsKnownChunkType(uint32_t type);

	struct Header
	{
		uint16_t version_major = kVersionMajor;
		uint16_t version_minor = kVersionMinor;
		uint32_t header_size = kHeaderSize;
		uint32_t flags = 1; // little-endian marker
		uint64_t file_size = 0;
		uint64_t chunk_dir_offset = 0;
		uint32_t chunk_count = 0;
		uint16_t chunk_dir_entry_size = kDirectoryEntrySize;
		uint64_t features_required = 0;
		uint64_t features_optional = 0;
		uint32_t header_crc32 = 0;
	};

	struct ChunkInfo
	{
		uint32_t type = 0;
		uint16_t flags = 0;
		uint8_t version_major = 0;
		uint8_t version_minor = 0;
		uint64_t cell_id = kGlobalCellId;
		uint64_t offset = 0;
		uint64_t stored_size = 0;
		uint64_t uncompressed_size = 0;
		uint32_t payload_crc32 = 0;

		bool required() const { return (flags & kChunkFlagRequired) != 0; }
		uint32_t codec() const { return (flags & kChunkCodecMask) >> kChunkCodecShift; }
	};

	struct Info
	{
		uint32_t flags = 0;
		uint32_t cell_size = kDefaultCellSize;
		int64_t grid_origin[3] = { 0, 0, 0 };
		double world_min[3] = { -kDefaultCellSize, -kDefaultCellSize, -kDefaultCellSize };
		double world_max[3] = { kDefaultCellSize, kDefaultCellSize, kDefaultCellSize };
	};

	struct Material
	{
		uint32_t id = 0; // stable id; index-independent
		std::string name;
		std::string base_texture;
		uint32_t shader = 1;
		uint32_t flags = 0;
		uint32_t surface_flags = 0;
	};

	struct Entity
	{
		uint64_t id = 0;
		std::string classname;
		double origin[3] = { 0, 0, 0 };
		float angles[3] = { 0, 0, 0 };
		uint64_t cell_id = kGlobalCellId;
		uint32_t flags = 0;
		std::vector<std::pair<std::string, std::string>> keyvalues;
	};

	struct Cell
	{
		uint64_t id = 0;
		int64_t origin[3] = { 0, 0, 0 };
		float local_min[3] = { 0, 0, 0 };
		float local_max[3] = { 0, 0, 0 };
		uint32_t flags = 0;
		std::vector<uint64_t> neighbors;
	};

	struct Vertex
	{
		float position[3] = { 0, 0, 0 };
		float normal[3] = { 0, 0, 0 };
		float uv[2] = { 0, 0 };
	};

	struct Submesh
	{
		uint32_t material_id = 0;
		uint32_t first_index = 0;
		uint32_t index_count = 0;
		float bounds_min[3] = { 0, 0, 0 };
		float bounds_max[3] = { 0, 0, 0 };
	};

	// Lightmap placement of one mesh. Pages index the LMAP pages of the same cell;
	// every vertex has one UV pair per lightstyle slot.
	constexpr uint32_t kNoLightmapPage = 0xffffffffu;

	// Styles are entity-controlled brightness values. 255 marks a free slot as in
	// BSP30 and is never assigned to a light, larger numbers are valid.
	constexpr uint16_t kNoLightStyle = 255;
	constexpr uint32_t kMaxLightStyles = 4096;

	struct BakedLighting
	{
		bool present = false;
		uint32_t page = kNoLightmapPage; // LDR RGB8 color, same encoding as BSP30 LUMP_LIGHTING
		uint32_t deluxe_page = kNoLightmapPage; // RGB8 tangent-space light direction
		uint32_t hdr_page = kNoLightmapPage; // RGB16F linear radiance
		uint16_t styles[4] = { kNoLightStyle, kNoLightStyle, kNoLightStyle, kNoLightStyle };
		std::vector<float> uvs; // 8 floats per vertex, empty without pages
	};

	struct Mesh
	{
		uint64_t cell_id = kGlobalCellId;
		uint64_t owner_id = 0; // 0 = static world; >0 = entity-owned object
		std::vector<Vertex> vertices;
		std::vector<uint32_t> indices;
		std::vector<Submesh> submeshes;
		BakedLighting baked; // optional LMUV chunk
	};

	enum CollisionKind : uint32_t
	{
		kCollisionConvexHull = 0,
		kCollisionTriangleMesh = 1,
	};

	struct CollisionShape
	{
		uint64_t cell_id = kGlobalCellId;
		uint64_t owner_id = 0;
		uint32_t kind = kCollisionTriangleMesh;
		uint32_t content_flags = 0;
		uint32_t material_id = 0;
		std::vector<float> vertices; // xyz
		std::vector<uint32_t> indices; // triangle list, may be empty for hull without tessellation
		std::vector<float> planes; // xyzd, optional for convex hull
	};

	struct Patch
	{
		uint64_t cell_id = kGlobalCellId; // anchor cell; source is not split
		uint64_t owner_id = 0;
		uint32_t kind = 1; // 1 = tensor-product Bezier
		uint32_t u_count = 0;
		uint32_t v_count = 0;
		uint32_t material_id = 0;
		float tolerance = 0.25f;
		std::vector<double> control_points; // u_count * v_count * xyz, world coordinates
		std::vector<float> control_uvs; // optional u_count * v_count * uv
		bool has_control_uvs = false;
	};

	struct Light
	{
		uint64_t id = 0;
		uint32_t type = 0;
		uint32_t flags = 0;
		double origin[3] = { 0, 0, 0 }; // world coordinates
		float color[3] = { 1, 1, 1 };
		float intensity = 1.0f;
		float radius = 256.0f;
		uint64_t cell_id = kGlobalCellId;
	};

	struct LightProbe
	{
		uint64_t cell_id = kGlobalCellId;
		float position[3] = { 0, 0, 0 }; // cell-local, or world when cell_id is global
		float sh[9][3] = {}; // real orthonormal SH9 incoming radiance, RGB
	};

	// Ambient cubes grouped by the convex space (compiler leaf) they belong to.
	struct AmbientProbe
	{
		float origin[3] = { 0, 0, 0 };
		uint8_t color[6][3] = {}; // +x -x +y -y +z -z
	};

	struct AmbientGroup
	{
		float mins[3] = { 0, 0, 0 };
		float maxs[3] = { 0, 0, 0 };
		uint32_t first_probe = 0;
		uint32_t probe_count = 0;
	};

	// Direct light source as seen by the light compiler.
	struct LightSource
	{
		uint32_t emit_type = 0; // 0 surface, 1 point, 2 spotlight, 3 skylight
		uint32_t style = 0;
		uint32_t falloff = 0;
		int32_t submodel = 0;
		float origin[3] = { 0, 0, 0 };
		float intensity[3] = { 0, 0, 0 };
		float normal[3] = { 0, 0, 0 };
		float stopdot = 0;
		float stopdot2 = 0;
		float fade = 0;
		float radius = 0;
	};

	// Texture stored inside the map: WAD3 miptex lump (header, 4 mips, palette).
	struct EmbeddedTexture
	{
		std::string name;
		std::vector<uint8_t> miptex;
	};

	constexpr uint32_t kMaterialFullbright = 1u << 0; // emits light, drawn without lightmap

	constexpr uint32_t kLightmapFormatLdrRgb8 = 0;
	constexpr uint32_t kLightmapFormatHdrRgb16f = 1;

	// Nonnegative finite binary16 used by HDR LMAP pages. Radiance above the
	// representable range saturates to 65504; negative/NaN/Inf inputs encode to 0.
	inline uint16_t EncodeLightmapHalf(float value) noexcept
	{
		if (!(value > 0.0f))
			return 0;
		if (value >= 65504.0f)
			return 0x7bff;
		uint32_t bits = 0;
		static_assert(sizeof(float) == sizeof(uint32_t), "IEEE float required");
		std::memcpy(&bits, &value, sizeof(bits));
		const int exponent = int((bits >> 23) & 255) - 127;
		if (exponent < -25)
			return 0;
		uint32_t mantissa = bits & 0x7fffff;
		if (exponent < -14)
		{
			mantissa |= 0x800000;
			const unsigned shift = unsigned(-exponent - 1);
			return uint16_t((mantissa + ((1u << (shift - 1)) - 1) + ((mantissa >> shift) & 1)) >> shift);
		}
		const uint32_t half = (uint32_t(exponent + 15) << 10) | (mantissa >> 13);
		const uint32_t remainder = mantissa & 0x1fff;
		return uint16_t(half + (remainder > 0x1000 || (remainder == 0x1000 && (half & 1))));
	}

	inline bool IsValidLightmapHalf(uint16_t value) noexcept
	{
		return value <= 0x7bff; // nonnegative finite binary16
	}

	inline float DecodeLightmapHalf(uint16_t value) noexcept
	{
		const uint32_t sign = uint32_t(value & 0x8000) << 16;
		uint32_t exponent = (value >> 10) & 0x1f;
		uint32_t mantissa = value & 0x3ff;
		uint32_t bits;
		if (exponent == 0)
		{
			if (mantissa == 0)
				bits = sign;
			else
			{
				exponent = 113;
				while ((mantissa & 0x400) == 0)
				{
					mantissa <<= 1;
					--exponent;
				}
				mantissa &= 0x3ff;
				bits = sign | (exponent << 23) | (mantissa << 13);
			}
		}
		else if (exponent == 31)
			bits = sign | 0x7f800000u | (mantissa << 13);
		else
			bits = sign | ((exponent + 112) << 23) | (mantissa << 13);
		float result = 0.0f;
		std::memcpy(&result, &bits, sizeof(result));
		return result;
	}

	struct LightmapPage
	{
		uint64_t cell_id = kGlobalCellId;
		uint32_t local_index = 0; // page index within its LMAP cell chunk
		uint32_t width = 0;
		uint32_t height = 0;
		uint32_t format = kLightmapFormatLdrRgb8; // RGB8 LDR or RGB16F HDR page
		std::vector<uint8_t> data; // width * height * (3 bytes LDR or 6 bytes HDR)

		size_t BytesPerPixel() const
		{
			return format == kLightmapFormatHdrRgb16f ? 6u : 3u;
		}
	};

	struct LightmapBinding
	{
		uint64_t cell_id = kGlobalCellId;
		uint32_t material_id = 0;
		uint64_t owner_id = 0;
		uint32_t page_index = 0;
		float uv_min[2] = { 0, 0 };
		float uv_max[2] = { 1, 1 };
	};

	struct Asset
	{
		std::string path;
		uint64_t expected_size = 0;
		uint32_t crc32 = 0;
		uint32_t flags = 0;
	};

	struct CellVisibility
	{
		uint64_t cell_id = 0;
		std::vector<uint64_t> visible_cells;
	};

	struct Cubemap
	{
		int32_t origin[3] = { 0, 0, 0 };
		uint32_t size = 256;
	};

	// Optional BSP clipping hulls (HULL chunk). They let the engine run its
	// regular hull traces, triggers and content queries without PhysX; maps
	// without the chunk fall back to the triangle collision path.
	struct ClipPlane
	{
		float normal[3] = { 0, 0, 1 };
		float dist = 0;
		int32_t type = 0;
	};

	struct ClipNode
	{
		int32_t plane = 0;
		int32_t children[2] = { -1, -1 }; // >= 0 later node index, < 0 CONTENTS_*
	};

	enum ClipModelFlags : uint32_t
	{
		kClipModelLiquid = 1u << 0,
		kClipModelConveyor = 1u << 1,
		kClipModelTransparent = 1u << 2,
	};

	struct ClipModel
	{
		float mins[3] = { 0, 0, 0 };
		float maxs[3] = { 0, 0, 0 };
		int32_t headnode[4] = { -1, -1, -1, -1 }; // point, human, large, head hull
		uint32_t flags = 0;
	};

	struct ClipHulls
	{
		std::vector<ClipPlane> planes;
		std::vector<ClipNode> nodes;
		std::vector<ClipModel> models; // index 0 is the world, N is "*N"
	};

	// Optional source faces (FACE chunk), linked to the nodes of the point hull.
	// Game code asks the engine for the texture at an impact point with them.
	struct SurfaceTexture
	{
		std::string name;	// up to 63 characters
		uint32_t width = 0;
		uint32_t height = 0;
	};

	struct SurfaceFace
	{
		uint32_t node = 0;	// index into ClipHulls::nodes, ascending
		uint32_t texture = 0;
		uint32_t first_vertex = 0;
		uint32_t vertex_count = 0;
	};

	struct SurfaceFaces
	{
		std::vector<SurfaceTexture> textures;
		std::vector<SurfaceFace> faces;
		std::vector<float> vertices; // xyz in world space
	};

	// Baked light at the vertices of static models, one block for all entities.
	// The formats are those of BSP30, both little-endian on disk.
	constexpr uint32_t kModelLightVlit = 1; // dvlightlump_t with 8 bits per channel
	constexpr uint32_t kModelLightHvlt = 2; // payload of the HVLT chunk (hdr_vertexlight.h)

	struct ModelLight
	{
		uint32_t format = 0;
		std::vector<uint8_t> data;
	};

	struct ChunkRecord
	{
		ChunkInfo info;
		uint64_t payload_offset = 0;
	};

	struct RawChunk
	{
		ChunkInfo info; // type/version/cell_id are preserved; codec is normalized on write
		std::vector<uint8_t> payload; // uncompressed payload bytes
	};

	struct World
	{
		Header header;
		Info info;
		std::vector<std::string> strings;
		std::vector<Material> materials;
		std::vector<Entity> entities;
		std::vector<Cell> cells;
		std::vector<Mesh> meshes;
		std::vector<CollisionShape> collision_shapes;
		std::vector<Patch> patches;
		std::vector<Light> lights;
		std::vector<Asset> assets; // optional ASET asset manifest
		std::vector<LightProbe> light_probes; // optional LPRB SH9 probes
		std::vector<LightmapPage> lightmap_pages; // optional LMAP LDR/HDR pages
		std::vector<LightmapBinding> lightmap_bindings; // optional LMAP submesh bindings
		std::vector<CellVisibility> visibility; // optional VISI chunk per-cell lists
		std::vector<Cubemap> cubemaps; // optional CUBE reflection probes
		ClipHulls clip_hulls; // optional HULL clipping hulls
		SurfaceFaces surface_faces; // optional FACE source faces
		std::vector<AmbientProbe> ambient_probes; // optional AMBP model lighting
		std::vector<AmbientGroup> ambient_groups;
		std::vector<LightSource> light_sources; // optional LSRC direct lights
		std::vector<ModelLight> model_light; // optional MLIT vertex light of static models
		std::vector<EmbeddedTexture> textures; // optional MTEX embedded textures
		std::vector<RawChunk> unknown_chunks; // unknown optional chunks preserved by tools
		std::vector<ChunkRecord> source_chunks; // metadata of parsed file, not serialized directly
	};

	struct WriteOptions
	{
		bool compress = true;
		uint32_t min_compress_size = 0;
	};

	struct ParseLimits
	{
		uint32_t max_chunk_uncompressed = kMaxChunkUncompressed;
		uint32_t max_chunks = kMaxChunkCount;
	};

	struct CellGrid
	{
		uint32_t cell_size = kDefaultCellSize;
		int64_t origin[3] = { 0, 0, 0 };

		bool IndexForPoint(const double world[3], int32_t out[3]) const;
		bool IdForIndex(int32_t gx, int32_t gy, int32_t gz, uint64_t &out) const;
		bool OriginForIndex(int32_t gx, int32_t gy, int32_t gz, int64_t out[3]) const;
	};

	struct TraceResult
	{
		bool hit = false;
		double fraction = 1.0;
		double point[3] = { 0, 0, 0 };
		double normal[3] = { 0, 0, 1 };
		uint64_t cell_id = kGlobalCellId;
		uint64_t owner_id = 0;
		uint32_t material_id = 0;
	};

	// Format probe and core validation/serialization.
	bool ParseBytes(const uint8_t *data, size_t size, World &out, std::string &error,
		const ParseLimits *limits = nullptr);
	bool ParseFile(const std::string &path, World &out, std::string &error,
		const ParseLimits *limits = nullptr);
	bool WriteBytes(const World &world, std::vector<uint8_t> &out, std::string &error,
		const WriteOptions *options = nullptr);
	bool WriteFile(const World &world, const std::string &path, std::string &error,
		const WriteOptions *options = nullptr);
	bool ValidateWorld(const World &world, std::string &error);

	// Dump for diagnostics. Returns false only on malformed metadata; summary is always filled on best effort.
	bool DumpWorld(const World &world, const ChunkRecord *chunks, size_t chunk_count,
		std::string &summary, std::string &error);

	// Geometry/collision helpers used by the compiler prototype and tests.
	bool ClipTriangleToCell(const double tri[3][3], const CellGrid &grid,
		int32_t gx, int32_t gy, int32_t gz,
		std::vector<std::array<std::array<double, 3>, 3>> &out_triangles,
		double epsilon = 1e-4);
	bool TessellateBezierPatch(const Patch &patch, std::vector<Vertex> &vertices,
		std::vector<uint32_t> &indices, std::string &error);
	bool TraceWorld(const World &world, const double start[3], const double end[3],
		TraceResult &result, std::string &error);

	// PXWM network origin proposal: grid index + 1/8-unit local offset around cell center.
	struct NetworkOrigin
	{
		int16_t grid[3] = { 0, 0, 0 };
		int16_t local[3] = { 0, 0, 0 };
	};
	bool EncodeNetworkOrigin(const CellGrid &grid, const double world[3], NetworkOrigin &out, std::string &error);
	bool DecodeNetworkOrigin(const CellGrid &grid, const NetworkOrigin &in, double world[3], std::string &error);
}
