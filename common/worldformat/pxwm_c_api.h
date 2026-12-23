/*
 * C-compatible PXWM runtime bridge.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Stable opaque API for engine/game modules that are built as C or need a
 * simple ABI boundary around the C++ RuntimeWorld. Handle lifetime owns the
 * loaded world; string pointers returned by entity queries remain valid until
 * pxwm_world_free().
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pxwm_world_s pxwm_world_t;

typedef struct pxwm_world_info_s
{
	uint32_t cells;
	uint32_t materials;
	uint32_t entities;
	uint32_t meshes;
	uint32_t patches;
	uint32_t lights;
	uint32_t cell_size;
	int64_t grid_origin[3];
	double world_min[3];
	double world_max[3];
} pxwm_world_info_t;

typedef struct pxwm_trace_result_s
{
	uint8_t hit;
	double fraction;
	double point[3];
	double normal[3];
	uint64_t cell_id;
	uint64_t owner_id;
	uint32_t material_id;
} pxwm_trace_result_t;

pxwm_world_t *pxwm_world_load_file(const char *path, char *error, size_t error_size);
pxwm_world_t *pxwm_world_load_bytes(const uint8_t *data, size_t size, char *error, size_t error_size);
void pxwm_world_free(pxwm_world_t *world);

int pxwm_world_info(const pxwm_world_t *world, pxwm_world_info_t *out);
int pxwm_world_trace(const pxwm_world_t *world, const double start[3], const double end[3],
	pxwm_trace_result_t *out, char *error, size_t error_size);

typedef struct pxwm_collision_shape_s
{
	uint32_t kind;
	uint32_t content_flags;
	uint32_t material_id;
	uint64_t owner_id;
	uint64_t cell_id;
	uint32_t vertex_count; // number of vertices; vertices has vertex_count*3 floats
	uint32_t index_count;
	uint32_t plane_count;  // planes has plane_count*4 floats
	const float *vertices; // valid until pxwm_world_free()
	const uint32_t *indices;
	const float *planes;
} pxwm_collision_shape_t;

uint32_t pxwm_world_collision_shape_count(const pxwm_world_t *world);
int pxwm_world_collision_shape_info(const pxwm_world_t *world, uint32_t index, pxwm_collision_shape_t *out);
int pxwm_world_cell_origin(const pxwm_world_t *world, uint64_t cell_id, double origin[3]);

/* Returns 1 and writes the containing cell id (0 if outside/global), 0 on bad args. */
int pxwm_world_point_cell(const pxwm_world_t *world, const double world_point[3], uint64_t *cell_id);

/* Returns 1 if to_cell is visible from from_cell (VISI, conservative fallback
 * returns 1 when no VISI entry exists for from_cell). */
int pxwm_world_cell_visible(const pxwm_world_t *world, uint64_t from_cell, uint64_t to_cell);

uint32_t pxwm_world_entity_count(const pxwm_world_t *world);
int pxwm_world_entity_info(const pxwm_world_t *world, uint32_t index, const char **classname,
	double origin[3], float angles[3], uint64_t *cell_id, uint64_t *id);
const char *pxwm_world_entity_value(const pxwm_world_t *world, uint32_t index, const char *key);

#ifdef __cplusplus
}
#endif
