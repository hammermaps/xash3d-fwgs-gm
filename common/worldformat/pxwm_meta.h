/*
 * C-compatible PXWM metadata reader for engine/game adapters.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * Parses only the container metadata needed by the engine/model layer:
 * INFO bounds/cell size, STRS, ENTS (converted to a Valve entity string),
 * MATL names and CELL count. Payload chunks are bounds-checked and compressed
 * chunks are decoded with a small embedded LZ4 block decoder, so this module
 * has no external dependencies and can be compiled into the C engine or a
 * game DLL. The full C++ pxwm_format/pxwm_runtime layer remains canonical
 * for geometry, collision, lighting and visibility data.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct pxwm_meta_submodel_s
{
	uint64_t owner_id;
	char *name;            /* inline model name, e.g. "*1" */
	double mins[3];
	double maxs[3];
} pxwm_meta_submodel_t;

typedef struct pxwm_meta_cell_s
{
	uint64_t id;
	int64_t origin[3];
} pxwm_meta_cell_t;

typedef struct pxwm_meta_vis_s
{
	uint64_t cell_id;
	uint32_t visible_count;
	uint64_t *visible_cells;
} pxwm_meta_vis_t;

/* Lightweight cell/visibility metadata used by network/entity culling.
 * Unlike the full model metadata it does not decode GEOM/COLL/ENTS/STRS,
 * so a consumer that only needs cell lookup and VISI queries avoids
 * building a RuntimeWorld or touching render/collision payloads. */
typedef struct pxwm_meta_cells_s
{
	uint32_t cell_size;
	int64_t grid_origin[3];
	double world_min[3];
	double world_max[3];
	pxwm_meta_cell_t *cells;
	uint32_t cell_count;
	pxwm_meta_vis_t *visibility;
	uint32_t visibility_count;
} pxwm_meta_cells_t;

/* Optional HULL chunk: BSP clipping hulls, see pxwm::ClipHulls. */
typedef struct pxwm_meta_clipplane_s
{
	float normal[3];
	float dist;
	int32_t type;
} pxwm_meta_clipplane_t;

typedef struct pxwm_meta_clipnode_s
{
	int32_t plane;
	int32_t children[2];     /* >= 0 node index, < 0 CONTENTS_* */
} pxwm_meta_clipnode_t;

#define PXWM_CLIPMODEL_LIQUID		( 1u << 0 )
#define PXWM_CLIPMODEL_CONVEYOR		( 1u << 1 )
#define PXWM_CLIPMODEL_TRANSPARENT	( 1u << 2 )

typedef struct pxwm_meta_clipmodel_s
{
	float mins[3];
	float maxs[3];
	int32_t headnode[4];
	uint32_t flags;
} pxwm_meta_clipmodel_t;

/* source faces of the FACE chunk, sorted by the point hull node they lie on */
typedef struct pxwm_meta_facetex_s
{
	char name[64];
	uint32_t width;
	uint32_t height;
} pxwm_meta_facetex_t;

typedef struct pxwm_meta_face_s
{
	uint32_t node;
	uint32_t texture;
	uint32_t first_vertex;
	uint32_t vertex_count;
} pxwm_meta_face_t;

typedef struct pxwm_meta_s
{
	uint32_t version_major;
	uint32_t version_minor;
	uint32_t chunk_count;
	uint32_t cell_size;
	double world_min[3];
	double world_max[3];
	uint64_t features_required;
	uint64_t features_optional;
	uint32_t entity_count;
	uint32_t material_count;
	uint32_t cell_count;
	uint32_t string_count;
	char *entities;          /* Valve entity lump text, NUL-terminated */
	char **material_names;   /* material_count entries, NUL-terminated */
	pxwm_meta_submodel_t *submodels; /* entity-owned brush bounds, sorted by name */
	uint32_t submodel_count;
	pxwm_meta_clipplane_t *clip_planes; /* NULL when the map has no HULL chunk */
	uint32_t clip_plane_count;
	pxwm_meta_clipnode_t *clip_nodes;
	uint32_t clip_node_count;
	pxwm_meta_clipmodel_t *clip_models; /* index 0 is the world, N is "*N" */
	uint32_t clip_model_count;
	pxwm_meta_facetex_t *face_textures; /* NULL when the map has no FACE chunk */
	uint32_t face_texture_count;
	pxwm_meta_face_t *faces;
	uint32_t face_count;
	float *face_vertices;    /* face_vertex_count * 3 */
	uint32_t face_vertex_count;
} pxwm_meta_t;

/* Random-access callback used by PXWM_MetaLoadStream. Must read exactly size
 * bytes at offset or return 0. The callback is invoked for the header,
 * directory and individual metadata payload chunks only; unrelated optional
 * chunks are never fetched, so callers can stream large PXWM maps without
 * loading the complete file into memory. */
typedef int (*pxwm_meta_read_fn)( void *userdata, uint64_t offset, void *out, size_t size );

/* Returns 1 on success, 0 on failure (error buffer receives a reason). */
int PXWM_MetaLoad( const unsigned char *data, size_t size, pxwm_meta_t *out, char *error, size_t error_size );
int PXWM_MetaLoadStream( pxwm_meta_read_fn read_fn, void *userdata, uint64_t file_size,
	pxwm_meta_t *out, char *error, size_t error_size );
void PXWM_MetaFree( pxwm_meta_t *meta );

int PXWM_MetaLoadCells( const unsigned char *data, size_t size, pxwm_meta_cells_t *out,
	char *error, size_t error_size );
int PXWM_MetaLoadCellsStream( pxwm_meta_read_fn read_fn, void *userdata, uint64_t file_size,
	pxwm_meta_cells_t *out, char *error, size_t error_size );
void PXWM_MetaCellsFree( pxwm_meta_cells_t *cells );

/* Cell lookup and VISI visibility with the same fallback semantics as the
 * runtime C API (missing VISI entry/cell/outside grid => visible/0). */
int PXWM_MetaPointCell( const pxwm_meta_cells_t *cells, const double world[3], uint64_t *cell_id );
int PXWM_MetaCellVisible( const pxwm_meta_cells_t *cells, uint64_t from_cell, uint64_t to_cell );

#ifdef __cplusplus
}
#endif
