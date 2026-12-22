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
} pxwm_meta_t;

/* Returns 1 on success, 0 on failure (error buffer receives a reason). */
int PXWM_MetaLoad( const unsigned char *data, size_t size, pxwm_meta_t *out, char *error, size_t error_size );
void PXWM_MetaFree( pxwm_meta_t *meta );

#ifdef __cplusplus
}
#endif
