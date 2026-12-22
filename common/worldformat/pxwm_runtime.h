/*
 * PrimeXT World Map (PXWM) runtime prototype.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Headless, cell-local runtime layer used to prove the PXWM data model before
 * the PrimeXT renderer/server adapters exist. It loads a validated World,
 * provides world<->cell transforms, collision traces and a small software
 * reference renderer for regression tests / diagnostics.
 */
#pragma once

#include "worldformat/pxwm.h"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace pxwm
{
	struct RuntimeStats
	{
		uint32_t cells = 0;
		uint32_t materials = 0;
		uint32_t entities = 0;
		uint32_t meshes = 0;
		uint32_t render_triangles = 0;
		uint32_t collision_shapes = 0;
		uint32_t collision_triangles = 0;
		uint32_t patches = 0;
		uint32_t lights = 0;
		uint32_t unknown_optional_chunks = 0;
	};

	struct RenderCamera
	{
		double origin[3] = { 0, 0, 0 };
		double yaw = 0.0; // degrees, around +Z, 0 looks along +X
		double pitch = 0.0; // degrees, positive looks up
		double fov_x = 75.0; // degrees
		double near_z = 4.0;
		int width = 320;
		int height = 240;
	};

	struct RenderStats
	{
		uint64_t triangles_total = 0;
		uint64_t triangles_submitted = 0;
		uint64_t triangles_culled = 0;
		uint64_t triangles_rasterized = 0;
		uint64_t pixels_covered = 0;
		uint32_t cells_touched = 0;
	};

	struct RenderTarget
	{
		int width = 0;
		int height = 0;
		std::vector<uint8_t> rgb; // width * height * 3
		RenderStats stats;
	};

	class RuntimeWorld
	{
	public:
		bool LoadFromBytes(const uint8_t *data, size_t size, std::string &error);
		bool LoadFromFile(const std::string &path, std::string &error);

		const World &world() const { return m_world; }
		const CellGrid &grid() const { return m_grid; }
		const RuntimeStats &stats() const { return m_stats; }

		bool FindCell(uint64_t cell_id, const Cell **out) const;
		bool CellForPoint(const double world[3], const Cell **out) const;
		bool LocalToWorld(uint64_t cell_id, const float local[3], double world[3], std::string &error) const;
		bool WorldToLocal(uint64_t cell_id, const double world[3], float local[3], std::string &error) const;

		// Triangle-mesh collision trace across all loaded cells (V1 full load).
		bool TraceLine(const double start[3], const double end[3], TraceResult &result, std::string &error) const;

		// Reference rendering. Coordinates are transformed relative to the camera's
		// cell origin in double precision before conversion to float, mirroring the
		// proposed cell-local PrimeXT renderer path.
		bool Render(const RenderCamera &camera, RenderTarget &target, std::string &error) const;

		std::string Describe() const;

	private:
		bool BuildIndex(std::string &error);

		World m_world;
		CellGrid m_grid;
		std::unordered_map<uint64_t, size_t> m_cell_index;
		std::vector<Mesh> m_patch_meshes;
		std::unordered_map<uint64_t, std::vector<uint64_t>> m_visibility;
		std::unordered_map<uint64_t, std::vector<const LightProbe *>> m_probes;
		std::unordered_map<uint64_t, std::vector<const LightmapBinding *>> m_lightmaps;
		RuntimeStats m_stats;
	};

	bool WritePpm(const RenderTarget &target, const std::string &path, std::string &error);
}
