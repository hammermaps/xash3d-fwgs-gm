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
