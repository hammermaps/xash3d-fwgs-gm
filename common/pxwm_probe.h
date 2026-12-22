/*
 * Minimal C-compatible PXWM header probe for the engine model loader.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 *
 * The full parser lives in common/worldformat/pxwm.cpp and is used by the
 * tools/runtime layer. This header only detects a PXWM file and validates the
 * fixed header/directory bounds before the engine reports a clear error, so a
 * malformed PXWM map is never mistaken for a BSP30 file and cannot crash the
 * engine's legacy loader.
 */
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PXWM_PROBE_OK                    0
#define PXWM_PROBE_TRUNCATED             1
#define PXWM_PROBE_BAD_MAGIC             2
#define PXWM_PROBE_BAD_VERSION           3
#define PXWM_PROBE_BAD_HEADER            4
#define PXWM_PROBE_BAD_DIRECTORY         5
#define PXWM_PROBE_UNSUPPORTED_FEATURE   6

#define PXWM_PROBE_HEADER_SIZE           64u
#define PXWM_PROBE_DIR_ENTRY_SIZE        48u
#define PXWM_PROBE_MAX_CHUNKS            (1u << 20)
#define PXWM_PROBE_ALIGNMENT             16u
#define PXWM_PROBE_KNOWN_REQUIRED_MASK   0x1FFULL

typedef struct pxwm_probe_info_s
{
	uint16_t version_major;
	uint16_t version_minor;
	uint32_t chunk_count;
	uint64_t features_required;
	uint64_t features_optional;
} pxwm_probe_info_t;

static inline uint16_t PXWM_ReadLE16( const unsigned char *p )
{
	return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t PXWM_ReadLE32( const unsigned char *p )
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline uint64_t PXWM_ReadLE64( const unsigned char *p )
{
	return (uint64_t)PXWM_ReadLE32( p ) | ((uint64_t)PXWM_ReadLE32( p + 4 ) << 32);
}

static inline const char *PXWM_ProbeErrorString( int code )
{
	switch( code )
	{
	case PXWM_PROBE_OK: return "ok";
	case PXWM_PROBE_TRUNCATED: return "truncated header or directory";
	case PXWM_PROBE_BAD_MAGIC: return "invalid PXWM magic";
	case PXWM_PROBE_BAD_VERSION: return "unsupported PXWM version";
	case PXWM_PROBE_BAD_HEADER: return "invalid PXWM header";
	case PXWM_PROBE_BAD_DIRECTORY: return "invalid PXWM chunk directory";
	case PXWM_PROBE_UNSUPPORTED_FEATURE: return "unsupported required PXWM feature";
	default: return "unknown PXWM probe error";
	}
}

static inline int PXWM_ProbeHeader( const unsigned char *data, size_t size, pxwm_probe_info_t *out )
{
	uint16_t version_major, version_minor, entry_size, reserved0;
	uint32_t header_size, flags, chunk_count, reserved1;
	uint64_t file_size, dir_offset, features_required, features_optional;
	uint64_t dir_bytes, i;

	if( !data || size < PXWM_PROBE_HEADER_SIZE )
		return PXWM_PROBE_TRUNCATED;
	if( memcmp( data, "PXWM", 4 ) != 0 )
		return PXWM_PROBE_BAD_MAGIC;

	version_major = PXWM_ReadLE16( data + 4 );
	version_minor = PXWM_ReadLE16( data + 6 );
	header_size = PXWM_ReadLE32( data + 8 );
	flags = PXWM_ReadLE32( data + 12 );
	file_size = PXWM_ReadLE64( data + 16 );
	dir_offset = PXWM_ReadLE64( data + 24 );
	chunk_count = PXWM_ReadLE32( data + 32 );
	entry_size = PXWM_ReadLE16( data + 36 );
	reserved0 = PXWM_ReadLE16( data + 38 );
	features_required = PXWM_ReadLE64( data + 40 );
	features_optional = PXWM_ReadLE64( data + 48 );
	reserved1 = PXWM_ReadLE32( data + 60 );

	if( version_major != 1 || header_size != PXWM_PROBE_HEADER_SIZE )
		return PXWM_PROBE_BAD_VERSION;
	if( flags != 1 || entry_size != PXWM_PROBE_DIR_ENTRY_SIZE || reserved0 != 0 || reserved1 != 0 )
		return PXWM_PROBE_BAD_HEADER;
	if( file_size != (uint64_t)size )
		return PXWM_PROBE_BAD_HEADER;
	if( dir_offset < PXWM_PROBE_HEADER_SIZE || (dir_offset % PXWM_PROBE_ALIGNMENT) != 0 )
		return PXWM_PROBE_BAD_HEADER;
	if( chunk_count > PXWM_PROBE_MAX_CHUNKS )
		return PXWM_PROBE_BAD_HEADER;
	if( features_required & ~PXWM_PROBE_KNOWN_REQUIRED_MASK )
		return PXWM_PROBE_UNSUPPORTED_FEATURE;

	dir_bytes = (uint64_t)chunk_count * PXWM_PROBE_DIR_ENTRY_SIZE;
	if( dir_offset > (uint64_t)size || dir_bytes > (uint64_t)size - dir_offset )
		return PXWM_PROBE_TRUNCATED;

	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *e = data + (size_t)dir_offset + (size_t)(i * PXWM_PROBE_DIR_ENTRY_SIZE);
		uint32_t type = PXWM_ReadLE32( e + 0 );
		uint16_t cflags = PXWM_ReadLE16( e + 4 );
		uint64_t cell_id = PXWM_ReadLE64( e + 8 );
		uint64_t offset = PXWM_ReadLE64( e + 16 );
		uint64_t stored = PXWM_ReadLE64( e + 24 );
		uint64_t uncompressed = PXWM_ReadLE64( e + 32 );
		uint32_t reserved = PXWM_ReadLE32( e + 44 );
		uint32_t codec = (cflags >> 1) & 3u;

		if( type == 0 || cell_id == 0 || reserved != 0 || (cflags & 0xC000u) != 0 )
			return PXWM_PROBE_BAD_DIRECTORY;
		if( codec > 1u )
			return PXWM_PROBE_BAD_DIRECTORY;
		if( offset < PXWM_PROBE_HEADER_SIZE || (offset % PXWM_PROBE_ALIGNMENT) != 0 )
			return PXWM_PROBE_BAD_DIRECTORY;
		if( offset > (uint64_t)size || stored > (uint64_t)size - offset )
			return PXWM_PROBE_BAD_DIRECTORY;
		if( stored > 0x7FFFFFFFULL || uncompressed > 0x7FFFFFFFULL )
			return PXWM_PROBE_BAD_DIRECTORY;
		if( codec == 0u && stored != uncompressed )
			return PXWM_PROBE_BAD_DIRECTORY;
		if( codec == 1u && !( (features_required | features_optional) & (1ULL << 8) ) )
			return PXWM_PROBE_UNSUPPORTED_FEATURE;
	}

	if( out )
	{
		out->version_major = version_major;
		out->version_minor = version_minor;
		out->chunk_count = chunk_count;
		out->features_required = features_required;
		out->features_optional = features_optional;
	}
	return PXWM_PROBE_OK;
}
