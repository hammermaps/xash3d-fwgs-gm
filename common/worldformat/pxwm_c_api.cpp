/*
 * C-compatible PXWM runtime bridge implementation.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "worldformat/pxwm_c_api.h"
#include "worldformat/pxwm_runtime.h"

#include <cstring>
#include <new>
#include <string>

struct pxwm_world_s
{
	pxwm::RuntimeWorld runtime;
};

namespace
{
	void CopyError(char *dst, size_t dst_size, const std::string &src)
	{
		if (!dst || dst_size == 0)
			return;
		const size_t n = src.size() < dst_size - 1 ? src.size() : dst_size - 1;
		std::memcpy(dst, src.data(), n);
		dst[n] = '\0';
	}
}

pxwm_world_t *pxwm_world_load_file(const char *path, char *error, size_t error_size)
{
	if (!path)
	{
		CopyError(error, error_size, "null PXWM path");
		return nullptr;
	}
	pxwm_world_t *handle = new (std::nothrow) pxwm_world_t();
	if (!handle)
	{
		CopyError(error, error_size, "out of memory");
		return nullptr;
	}
	std::string err;
	if (!handle->runtime.LoadFromFile(path, err))
	{
		CopyError(error, error_size, err);
		delete handle;
		return nullptr;
	}
	if (error && error_size)
		error[0] = '\0';
	return handle;
}

pxwm_world_t *pxwm_world_load_bytes(const uint8_t *data, size_t size, char *error, size_t error_size)
{
	if (!data || size == 0)
	{
		CopyError(error, error_size, "empty PXWM data");
		return nullptr;
	}
	pxwm_world_t *handle = new (std::nothrow) pxwm_world_t();
	if (!handle)
	{
		CopyError(error, error_size, "out of memory");
		return nullptr;
	}
	std::string err;
	if (!handle->runtime.LoadFromBytes(data, size, err))
	{
		CopyError(error, error_size, err);
		delete handle;
		return nullptr;
	}
	if (error && error_size)
		error[0] = '\0';
	return handle;
}

void pxwm_world_free(pxwm_world_t *world)
{
	delete world;
}

int pxwm_world_info(const pxwm_world_t *world, pxwm_world_info_t *out)
{
	if (!world || !out)
		return 0;
	const pxwm::RuntimeWorld &rt = world->runtime;
	const pxwm::World &w = rt.world();
	pxwm_world_info_t info{};
	info.cells = rt.stats().cells;
	info.materials = rt.stats().materials;
	info.entities = rt.stats().entities;
	info.meshes = rt.stats().meshes;
	info.patches = rt.stats().patches;
	info.lights = rt.stats().lights;
	info.cell_size = w.info.cell_size;
	for (int a = 0; a < 3; ++a)
	{
		info.grid_origin[a] = w.info.grid_origin[a];
		info.world_min[a] = w.info.world_min[a];
		info.world_max[a] = w.info.world_max[a];
	}
	*out = info;
	return 1;
}

int pxwm_world_trace(const pxwm_world_t *world, const double start[3], const double end[3],
	pxwm_trace_result_t *out, char *error, size_t error_size)
{
	if (!world || !start || !end || !out)
	{
		CopyError(error, error_size, "null trace parameter");
		return 0;
	}
	pxwm::TraceResult result;
	std::string err;
	if (!world->runtime.TraceLine(start, end, result, err))
	{
		CopyError(error, error_size, err);
		return 0;
	}
	out->hit = result.hit ? 1u : 0u;
	out->fraction = result.fraction;
	for (int a = 0; a < 3; ++a)
	{
		out->point[a] = result.point[a];
		out->normal[a] = result.normal[a];
	}
	out->cell_id = result.cell_id;
	out->owner_id = result.owner_id;
	out->material_id = result.material_id;
	if (error && error_size)
		error[0] = '\0';
	return 1;
}

uint32_t pxwm_world_collision_shape_count(const pxwm_world_t *world)
{
	if (!world)
		return 0;
	return uint32_t(world->runtime.world().collision_shapes.size());
}

int pxwm_world_collision_shape_info(const pxwm_world_t *world, uint32_t index, pxwm_collision_shape_t *out)
{
	if (!world || !out)
		return 0;
	const pxwm::World &w = world->runtime.world();
	if (index >= w.collision_shapes.size())
		return 0;
	const pxwm::CollisionShape &shape = w.collision_shapes[index];
	pxwm_collision_shape_t info{};
	info.kind = shape.kind;
	info.content_flags = shape.content_flags;
	info.material_id = shape.material_id;
	info.owner_id = shape.owner_id;
	info.cell_id = shape.cell_id;
	info.vertex_count = uint32_t(shape.vertices.size() / 3u);
	info.index_count = uint32_t(shape.indices.size());
	info.plane_count = uint32_t(shape.planes.size() / 4u);
	info.vertices = shape.vertices.empty() ? nullptr : shape.vertices.data();
	info.indices = shape.indices.empty() ? nullptr : shape.indices.data();
	info.planes = shape.planes.empty() ? nullptr : shape.planes.data();
	*out = info;
	return 1;
}

int pxwm_world_cell_origin(const pxwm_world_t *world, uint64_t cell_id, double origin[3])
{
	if (!world || !origin)
		return 0;
	const pxwm::World &w = world->runtime.world();
	for (const pxwm::Cell &cell : w.cells)
	{
		if (cell.id != cell_id)
			continue;
		for (int a = 0; a < 3; ++a)
			origin[a] = double(cell.origin[a]);
		return 1;
	}
	return 0;
}

int pxwm_world_point_cell(const pxwm_world_t *world, const double world_point[3], uint64_t *cell_id)
{
	if (!world || !world_point || !cell_id)
		return 0;
	const pxwm::Cell *cell = nullptr;
	if (!world->runtime.CellForPoint(world_point, &cell) || !cell)
	{
		*cell_id = 0;
		return 1;
	}
	*cell_id = cell->id;
	return 1;
}

int pxwm_world_cell_visible(const pxwm_world_t *world, uint64_t from_cell, uint64_t to_cell)
{
	if (!world)
		return 1;
	if (from_cell == 0 || to_cell == 0 || from_cell == to_cell)
		return 1;
	const pxwm::World &w = world->runtime.world();
	const pxwm::CellVisibility *vis = nullptr;
	for (const pxwm::CellVisibility &cv : w.visibility)
	{
		if (cv.cell_id == from_cell)
		{
			vis = &cv;
			break;
		}
	}
	if (!vis)
		return 1; // no VISI entry: conservative all-visible fallback
	const pxwm::Cell *target = nullptr;
	for (const pxwm::Cell &cell : w.cells)
	{
		if (cell.id == to_cell)
		{
			target = &cell;
			break;
		}
	}
	if (!target)
		return 1;
	for (uint64_t id : vis->visible_cells)
	{
		if (id == to_cell)
			return 1;
		for (const pxwm::Cell &cell : w.cells)
		{
			if (cell.id == id && cell.origin[0] == target->origin[0] && cell.origin[1] == target->origin[1])
				return 1; // VISI is horizontal; keep vertical layers of visible columns
		}
	}
	return 0;
}

uint32_t pxwm_world_entity_count(const pxwm_world_t *world)
{
	if (!world)
		return 0;
	return uint32_t(world->runtime.world().entities.size());
}

int pxwm_world_entity_info(const pxwm_world_t *world, uint32_t index, const char **classname,
	double origin[3], float angles[3], uint64_t *cell_id, uint64_t *id)
{
	if (!world)
		return 0;
	const pxwm::World &w = world->runtime.world();
	if (index >= w.entities.size())
		return 0;
	const pxwm::Entity &ent = w.entities[index];
	if (classname) *classname = ent.classname.c_str();
	if (origin)
		for (int a = 0; a < 3; ++a) origin[a] = ent.origin[a];
	if (angles)
		for (int a = 0; a < 3; ++a) angles[a] = ent.angles[a];
	if (cell_id) *cell_id = ent.cell_id;
	if (id) *id = ent.id;
	return 1;
}

const char *pxwm_world_entity_value(const pxwm_world_t *world, uint32_t index, const char *key)
{
	if (!world || !key)
		return nullptr;
	const pxwm::World &w = world->runtime.world();
	if (index >= w.entities.size())
		return nullptr;
	for (const auto &kv : w.entities[index].keyvalues)
		if (kv.first == key)
			return kv.second.c_str();
	return nullptr;
}
