/*
 * C-compatible PXWM metadata reader for engine/game adapters.
 * Copyright (C) 2026 PrimeXT contributors
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "pxwm_meta.h"
#include "../pxwm_probe.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct
{
	const unsigned char *data;
	size_t size;
	size_t pos;
} meta_reader_t;

static uint32_t chunk_type( char a, char b, char c, char d )
{
	return (uint32_t)(unsigned char)a | ((uint32_t)(unsigned char)b << 8)
		| ((uint32_t)(unsigned char)c << 16) | ((uint32_t)(unsigned char)d << 24);
}

static void set_error( char *error, size_t error_size, const char *message )
{
	if( error && error_size )
	{
		strncpy( error, message, error_size - 1 );
		error[error_size - 1] = '\0';
	}
}

static int read_bytes( meta_reader_t *r, void *out, size_t count )
{
	if( count > r->size - r->pos )
		return 0;
	if( out ) memcpy( out, r->data + r->pos, count );
	r->pos += count;
	return 1;
}

static int read_u32( meta_reader_t *r, uint32_t *out )
{
	unsigned char b[4];
	if( !read_bytes( r, b, 4 )) return 0;
	*out = PXWM_ReadLE32( b );
	return 1;
}

static int read_u64( meta_reader_t *r, uint64_t *out )
{
	unsigned char b[8];
	if( !read_bytes( r, b, 8 )) return 0;
	*out = PXWM_ReadLE64( b );
	return 1;
}

static int read_f32( meta_reader_t *r, float *out )
{
	uint32_t bits;
	if( !read_u32( r, &bits )) return 0;
	memcpy( out, &bits, sizeof( bits ));
	return 1;
}

static int read_f64( meta_reader_t *r, double *out )
{
	uint64_t bits;
	if( !read_u64( r, &bits )) return 0;
	memcpy( out, &bits, sizeof( bits ));
	return 1;
}

static int finite_float( float v )
{
	return isfinite( (double)v );
}

static int finite_double( double v )
{
	return isfinite( v );
}

/* Minimal LZ4 block decoder (no frame header), matching liblz4 blocks. */
static int lz4_block_decode( const unsigned char *src, size_t src_size, unsigned char *dst, size_t dst_size )
{
	size_t sp = 0, dp = 0;

	if( dst_size == 0 )
		return src_size == 0;
	while( sp < src_size )
	{
		unsigned token = src[sp++];
		size_t literal_len = token >> 4;
		if( literal_len == 15 )
		{
			unsigned char b;
			do
			{
				if( sp >= src_size ) return 0;
				b = src[sp++];
				literal_len += b;
			} while( b == 255 );
		}
		if( literal_len > src_size - sp || literal_len > dst_size - dp )
			return 0;
		if( literal_len )
		{
			memcpy( dst + dp, src + sp, literal_len );
			sp += literal_len;
			dp += literal_len;
		}
		if( sp == src_size )
			break;
		if( src_size - sp < 2 )
			return 0;
		{
			unsigned offset = (unsigned)src[sp] | ((unsigned)src[sp + 1] << 8);
			size_t match_len;
			size_t i;
			sp += 2;
			if( offset == 0 || offset > dp )
				return 0;
			match_len = token & 15;
			if( match_len == 15 )
			{
				unsigned char b;
				do
				{
					if( sp >= src_size ) return 0;
					b = src[sp++];
					match_len += b;
				} while( b == 255 );
			}
			match_len += 4;
			if( match_len > dst_size - dp )
				return 0;
			for( i = 0; i < match_len; ++i )
				dst[dp + i] = dst[dp - offset + i];
			dp += match_len;
		}
	}
	return dp == dst_size;
}

typedef struct
{
	char **items;
	uint32_t count;
} string_table_t;

static void free_string_table( string_table_t *table )
{
	uint32_t i;
	if( !table ) return;
	for( i = 0; i < table->count; ++i )
		free( table->items[i] );
	free( table->items );
	table->items = NULL;
	table->count = 0;
}

static int load_strings_chunk( const unsigned char *payload, size_t size, string_table_t *out, char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	uint32_t count = 0, i;
	if( !read_u32( &r, &count ) || count > ( 1u << 20 ) || count > size / 4u )
	{
		set_error( error, error_size, "PXWM STRS: invalid string count" );
		return 0;
	}
	out->items = (char **)calloc( count ? count : 1, sizeof( char * ));
	if( !out->items )
	{
		set_error( error, error_size, "PXWM STRS: out of memory" );
		return 0;
	}
	out->count = count;
	for( i = 0; i < count; ++i )
	{
		uint32_t len = 0;
		if( !read_u32( &r, &len ) || len > ( 1u << 20 ) || len > r.size - r.pos )
		{
			set_error( error, error_size, "PXWM STRS: truncated string" );
			return 0;
		}
		if( memchr( payload + r.pos, 0, len ))
		{
			set_error( error, error_size, "PXWM STRS: embedded NUL in string" );
			return 0;
		}
		out->items[i] = (char *)malloc( (size_t)len + 1u );
		if( !out->items[i] )
		{
			set_error( error, error_size, "PXWM STRS: out of memory" );
			return 0;
		}
		memcpy( out->items[i], payload + r.pos, len );
		out->items[i][len] = '\0';
		r.pos += len;
	}
	if( r.pos != r.size )
	{
		set_error( error, error_size, "PXWM STRS: trailing bytes" );
		return 0;
	}
	return 1;
}

static int append_text( char **buf, size_t *len, size_t *cap, const char *text, char *error, size_t error_size )
{
	size_t add = strlen( text );
	if( add > ( 1u << 24 ) || *len > ( 1u << 26 ))
	{
		set_error( error, error_size, "PXWM ENTS: entity text exceeds limit" );
		return 0;
	}
	if( *len + add + 1 > *cap )
	{
		size_t new_cap = *cap ? *cap : 1024;
		char *next;
		while( new_cap < *len + add + 1 )
		{
			if( new_cap > ( 1u << 27 ))
			{
				set_error( error, error_size, "PXWM ENTS: entity text exceeds limit" );
				return 0;
			}
			new_cap *= 2;
		}
		next = (char *)realloc( *buf, new_cap );
		if( !next )
		{
			set_error( error, error_size, "PXWM ENTS: out of memory" );
			return 0;
		}
		*buf = next;
		*cap = new_cap;
	}
	memcpy( *buf + *len, text, add );
	*len += add;
	(*buf)[*len] = '\0';
	return 1;
}

static const char *lookup_string( const string_table_t *table, uint32_t ref )
{
	if( ref >= table->count || !table->items[ref] )
		return NULL;
	return table->items[ref];
}

static int parse_entities_chunk( const unsigned char *payload, size_t size, const string_table_t *strings,
	pxwm_meta_t *meta, uint32_t *out_count, char **out_text, char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	uint32_t count = 0, i;
	char *text = NULL;
	size_t text_len = 0, text_cap = 0;

	if( !read_u32( &r, &count ) || count > ( 1u << 20 ))
	{
		set_error( error, error_size, "PXWM ENTS: invalid entity count" );
		return 0;
	}
	for( i = 0; i < count; ++i )
	{
		uint64_t id = 0, cell_id = 0;
		uint32_t classname_ref = 0, flags = 0, kv_count = 0, k;
		double origin[3];
		float angles[3];
		const char *classname;
		char line[512];
		int a;

		if( !read_u64( &r, &id ) || !read_u32( &r, &classname_ref ))
			goto truncated;
		for( a = 0; a < 3; ++a )
			if( !read_f64( &r, &origin[a] )) goto truncated;
		for( a = 0; a < 3; ++a )
			if( !read_f32( &r, &angles[a] )) goto truncated;
		if( !read_u64( &r, &cell_id ) || !read_u32( &r, &flags ) || !read_u32( &r, &kv_count ))
			goto truncated;
		if( kv_count > ( 1u << 16 ))
		{
			set_error( error, error_size, "PXWM ENTS: invalid key/value count" );
			goto fail;
		}
		classname = lookup_string( strings, classname_ref );
		if( !classname )
		{
			set_error( error, error_size, "PXWM ENTS: classname string reference out of range" );
			goto fail;
		}
		if( !finite_double( origin[0] ) || !finite_double( origin[1] ) || !finite_double( origin[2] )
			|| !finite_float( angles[0] ) || !finite_float( angles[1] ) || !finite_float( angles[2] ))
		{
			set_error( error, error_size, "PXWM ENTS: non-finite entity transform" );
			goto fail;
		}
		if( !append_text( &text, &text_len, &text_cap, "{\n", error, error_size )) goto fail;
		snprintf( line, sizeof( line ), "\"classname\" \"%s\"\n", classname );
		if( !append_text( &text, &text_len, &text_cap, line, error, error_size )) goto fail;
		snprintf( line, sizeof( line ), "\"origin\" \"%.9g %.9g %.9g\"\n", origin[0], origin[1], origin[2] );
		if( !append_text( &text, &text_len, &text_cap, line, error, error_size )) goto fail;
		snprintf( line, sizeof( line ), "\"angles\" \"%.9g %.9g %.9g\"\n", (double)angles[0], (double)angles[1], (double)angles[2] );
		if( !append_text( &text, &text_len, &text_cap, line, error, error_size )) goto fail;
		snprintf( line, sizeof( line ), "\"pxwm_id\" \"%llu\"\n\"pxwm_cell\" \"%llu\"\n",
			(unsigned long long)id, (unsigned long long)cell_id );
		if( !append_text( &text, &text_len, &text_cap, line, error, error_size )) goto fail;
		for( k = 0; k < kv_count; ++k )
		{
			uint32_t key_ref = 0, value_ref = 0;
			const char *key, *value;
			if( !read_u32( &r, &key_ref ) || !read_u32( &r, &value_ref ))
				goto truncated;
			key = lookup_string( strings, key_ref );
			value = lookup_string( strings, value_ref );
			if( !key || !value )
			{
				set_error( error, error_size, "PXWM ENTS: key/value string reference out of range" );
				goto fail;
			}
			if( !append_text( &text, &text_len, &text_cap, "\"", error, error_size )
				|| !append_text( &text, &text_len, &text_cap, key, error, error_size )
				|| !append_text( &text, &text_len, &text_cap, "\" \"", error, error_size )
				|| !append_text( &text, &text_len, &text_cap, value, error, error_size )
				|| !append_text( &text, &text_len, &text_cap, "\"\n", error, error_size ))
				goto fail;
		}
		if( !append_text( &text, &text_len, &text_cap, "}\n", error, error_size )) goto fail;
	}
	if( r.pos != r.size )
	{
		set_error( error, error_size, "PXWM ENTS: trailing bytes" );
		goto fail;
	}
	if( count == 0 )
	{
		*out_text = (char *)calloc( 1, 1 );
		if( !*out_text )
		{
			set_error( error, error_size, "PXWM ENTS: out of memory" );
			return 0;
		}
	}
	else
	{
		*out_text = text;
		text = NULL;
	}
	*out_count = count;
	(void)meta;
	return 1;

truncated:
	set_error( error, error_size, "PXWM ENTS: truncated entity" );
fail:
	free( text );
	return 0;
}

static int parse_materials_chunk( const unsigned char *payload, size_t size, const string_table_t *strings,
	pxwm_meta_t *meta, char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	uint32_t count = 0, i;
	if( !read_u32( &r, &count ) || count > ( 1u << 20 ) || count > r.size / 28u )
	{
		set_error( error, error_size, "PXWM MATL: invalid material count" );
		return 0;
	}
	meta->material_names = (char **)calloc( count ? count : 1, sizeof( char * ));
	if( !meta->material_names )
	{
		set_error( error, error_size, "PXWM MATL: out of memory" );
		return 0;
	}
	meta->material_count = count;
	for( i = 0; i < count; ++i )
	{
		uint32_t field[7], k;
		const char *name;
		for( k = 0; k < 7; ++k )
			if( !read_u32( &r, &field[k] ))
			{
				set_error( error, error_size, "PXWM MATL: truncated material" );
				return 0;
			}
		if( field[0] == 0 )
		{
			set_error( error, error_size, "PXWM MATL: material id 0" );
			return 0;
		}
		name = lookup_string( strings, field[1] );
		if( !name )
		{
			set_error( error, error_size, "PXWM MATL: material name reference out of range" );
			return 0;
		}
		meta->material_names[i] = (char *)malloc( strlen( name ) + 1u );
		if( !meta->material_names[i] )
		{
			set_error( error, error_size, "PXWM MATL: out of memory" );
			return 0;
		}
		strcpy( meta->material_names[i], name );
	}
	if( r.pos != r.size )
	{
		set_error( error, error_size, "PXWM MATL: trailing bytes" );
		return 0;
	}
	return 1;
}

static int parse_cells_chunk( const unsigned char *payload, size_t size, uint32_t *out_count, char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	uint32_t count = 0, i;
	if( !read_u32( &r, &count ) || count > ( 1u << 20 ))
	{
		set_error( error, error_size, "PXWM CELL: invalid cell count" );
		return 0;
	}
	for( i = 0; i < count; ++i )
	{
		uint64_t u = 0;
		uint32_t k, neighbor_count = 0, flags = 0;
		float f = 0.0f;
		if( !read_u64( &r, &u )) goto truncated; /* id */
		for( k = 0; k < 3; ++k )
			if( !read_u64( &r, &u )) goto truncated; /* origin */
		for( k = 0; k < 6; ++k )
			if( !read_f32( &r, &f ) || !finite_float( f )) goto truncated;
		if( !read_u32( &r, &flags ) || !read_u32( &r, &neighbor_count ))
			goto truncated;
		(void)flags;
		if( neighbor_count > ( 1u << 20 ) || (uint64_t)neighbor_count * 8u > r.size - r.pos )
			goto truncated;
		r.pos += (size_t)neighbor_count * 8u;
	}
	if( r.pos != r.size )
	{
		set_error( error, error_size, "PXWM CELL: trailing bytes" );
		return 0;
	}
	*out_count = count;
	return 1;
truncated:
	set_error( error, error_size, "PXWM CELL: truncated cell" );
	return 0;
}

static int read_chunk_payload( const unsigned char *data, const unsigned char *entry,
	const unsigned char **out_ptr, size_t *out_size, unsigned char **out_owned,
	char *error, size_t error_size )
{
	uint16_t flags = PXWM_ReadLE16( entry + 4 );
	uint64_t offset = PXWM_ReadLE64( entry + 16 );
	uint64_t stored = PXWM_ReadLE64( entry + 24 );
	uint64_t uncompressed = PXWM_ReadLE64( entry + 32 );
	uint32_t codec = (flags >> 1) & 3u;
	*out_owned = NULL;
	if( codec == 0 )
	{
		*out_ptr = data + (size_t)offset;
		*out_size = (size_t)stored;
		return 1;
	}
	if( codec == 1 )
	{
		unsigned char *buf;
		if( uncompressed > ( 64u << 20 ))
		{
			set_error( error, error_size, "PXWM: decompressed chunk exceeds limit" );
			return 0;
		}
		buf = (unsigned char *)malloc( (size_t)uncompressed ? (size_t)uncompressed : 1u );
		if( !buf )
		{
			set_error( error, error_size, "PXWM: out of memory decompressing chunk" );
			return 0;
		}
		if( !lz4_block_decode( data + (size_t)offset, (size_t)stored, buf, (size_t)uncompressed ))
		{
			free( buf );
			set_error( error, error_size, "PXWM: LZ4 chunk decode failed" );
			return 0;
		}
		*out_ptr = buf;
		*out_size = (size_t)uncompressed;
		*out_owned = buf;
		return 1;
	}
	set_error( error, error_size, "PXWM: unsupported chunk codec" );
	return 0;
}

int PXWM_MetaLoad( const unsigned char *data, size_t size, pxwm_meta_t *out, char *error, size_t error_size )
{
	pxwm_probe_info_t probe;
	string_table_t strings = { NULL, 0 };
	uint32_t i, chunk_count;
	uint64_t dir_offset;
	int saw_info = 0;
	int pr;

	if( error && error_size ) error[0] = '\0';
	if( !out ) return 0;
	memset( out, 0, sizeof( *out ));
	if( !data )
	{
		set_error( error, error_size, "PXWM: null data" );
		return 0;
	}
	pr = PXWM_ProbeHeader( data, size, &probe );
	if( pr != PXWM_PROBE_OK )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( pr ));
		return 0;
	}
	chunk_count = PXWM_ReadLE32( data + 32 );
	dir_offset = PXWM_ReadLE64( data + 24 );
	out->version_major = PXWM_ReadLE16( data + 4 );
	out->version_minor = PXWM_ReadLE16( data + 6 );
	out->chunk_count = chunk_count;
	out->features_required = PXWM_ReadLE64( data + 40 );
	out->features_optional = PXWM_ReadLE64( data + 48 );

	/* First pass: strings are needed by ENTS/MATL regardless of chunk order. */
	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *entry = data + (size_t)dir_offset + (size_t)i * 48u;
		uint32_t type = PXWM_ReadLE32( entry + 0 );
		const unsigned char *payload = NULL;
		unsigned char *owned = NULL;
		size_t payload_size = 0;
		if( type != chunk_type( 'S', 'T', 'R', 'S' ))
			continue;
		if( !read_chunk_payload( data, entry, &payload, &payload_size, &owned, error, error_size ))
			goto fail;
		if( strings.items )
		{
			free( owned );
			set_error( error, error_size, "PXWM: duplicate STRS chunk" );
			goto fail;
		}
		if( !load_strings_chunk( payload, payload_size, &strings, error, error_size ))
		{
			free( owned );
			goto fail;
		}
		free( owned );
	}
	out->string_count = strings.count;

	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *entry = data + (size_t)dir_offset + (size_t)i * 48u;
		uint32_t type = PXWM_ReadLE32( entry + 0 );
		const unsigned char *payload = NULL;
		unsigned char *owned = NULL;
		size_t payload_size = 0;
		if( type == chunk_type( 'I', 'N', 'F', 'O' ))
		{
			meta_reader_t rr;
			uint32_t flags32 = 0, cs = 0;
			int64_t go[3];
			double wmin[3], wmax[3];
			int a;
			if( !read_chunk_payload( data, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			if( payload_size != 80 )
			{
				free( owned );
				set_error( error, error_size, "PXWM INFO: invalid chunk size" );
				goto fail;
			}
			rr.data = payload; rr.size = payload_size; rr.pos = 0;
			if( !read_u32( &rr, &flags32 ) || !read_u32( &rr, &cs ))
			{
				free( owned );
				set_error( error, error_size, "PXWM INFO: truncated" );
				goto fail;
			}
			for( a = 0; a < 3; ++a )
			{
				uint64_t v = 0;
				if( !read_u64( &rr, &v )) { free( owned ); goto fail; }
				go[a] = (int64_t)v;
			}
			for( a = 0; a < 3; ++a ) if( !read_f64( &rr, &wmin[a] )) { free( owned ); goto fail; }
			for( a = 0; a < 3; ++a ) if( !read_f64( &rr, &wmax[a] )) { free( owned ); goto fail; }
			if( !finite_double( wmin[0] ) || !finite_double( wmin[1] ) || !finite_double( wmin[2] )
				|| !finite_double( wmax[0] ) || !finite_double( wmax[1] ) || !finite_double( wmax[2] )
				|| wmin[0] > wmax[0] || wmin[1] > wmax[1] || wmin[2] > wmax[2] )
			{
				free( owned );
				set_error( error, error_size, "PXWM INFO: invalid world bounds" );
				goto fail;
			}
			if( cs != 1024 && cs != 2048 && cs != 4096 && cs != 8192 && cs != 16384 && cs != 32768 )
			{
				free( owned );
				set_error( error, error_size, "PXWM INFO: invalid cell size" );
				goto fail;
			}
			out->cell_size = cs;
			for( a = 0; a < 3; ++a ) { out->world_min[a] = wmin[a]; out->world_max[a] = wmax[a]; }
			(void)flags32; (void)go;
			saw_info = 1;
			free( owned );
		}
		else if( type == chunk_type( 'E', 'N', 'T', 'S' ))
		{
			if( !read_chunk_payload( data, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			if( out->entities )
			{
				free( owned );
				set_error( error, error_size, "PXWM: duplicate ENTS chunk" );
				goto fail;
			}
			if( !parse_entities_chunk( payload, payload_size, &strings, out, &out->entity_count, &out->entities, error, error_size ))
			{
				free( owned );
				goto fail;
			}
			free( owned );
		}
		else if( type == chunk_type( 'M', 'A', 'T', 'L' ))
		{
			if( !read_chunk_payload( data, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			if( out->material_names )
			{
				free( owned );
				set_error( error, error_size, "PXWM: duplicate MATL chunk" );
				goto fail;
			}
			if( !parse_materials_chunk( payload, payload_size, &strings, out, error, error_size ))
			{
				free( owned );
				goto fail;
			}
			free( owned );
		}
		else if( type == chunk_type( 'C', 'E', 'L', 'L' ))
		{
			if( !read_chunk_payload( data, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			if( !parse_cells_chunk( payload, payload_size, &out->cell_count, error, error_size ))
			{
				free( owned );
				goto fail;
			}
			free( owned );
		}
	}
	if( !saw_info )
	{
		set_error( error, error_size, "PXWM: missing INFO chunk" );
		goto fail;
	}
	if( !out->entities )
	{
		out->entities = (char *)calloc( 1, 1 );
		if( !out->entities )
		{
			set_error( error, error_size, "PXWM: out of memory" );
			goto fail;
		}
	}
	free_string_table( &strings );
	return 1;

fail:
	free_string_table( &strings );
	PXWM_MetaFree( out );
	return 0;
}

void PXWM_MetaFree( pxwm_meta_t *meta )
{
	uint32_t i;
	if( !meta ) return;
	free( meta->entities );
	for( i = 0; i < meta->material_count; ++i )
		free( meta->material_names ? meta->material_names[i] : NULL );
	free( meta->material_names );
	memset( meta, 0, sizeof( *meta ));
}
