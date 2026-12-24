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
		for( a = 0; a < 3; ++a )
		{
			if( origin[a] < -32767.0 || origin[a] > 32767.0 )
			{
				snprintf( line, sizeof( line ),
					"PXWM ENTS: entity origin outside V1 network range (+/-32767): classname=%s axis=%d value=%.3f",
					classname, a, origin[a] );
				set_error( error, error_size, line );
				goto fail;
			}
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

typedef struct
{
	uint64_t id;
	int64_t origin[3];
} meta_cell_t;

typedef struct
{
	uint64_t owner_id;
	double mins[3];
	double maxs[3];
	int used;
} meta_owner_bounds_t;

typedef struct
{
	meta_owner_bounds_t *items;
	uint32_t count;
	uint32_t cap;
	uint32_t last; // index of the last hit
} owner_bounds_list_t;

static void free_owner_bounds( owner_bounds_list_t *list )
{
	free( list->items );
	list->items = NULL;
	list->count = list->cap = 0;
}

static meta_owner_bounds_t *find_or_add_owner_bounds( owner_bounds_list_t *list, uint64_t owner_id )
{
	uint32_t i;
	meta_owner_bounds_t *grown;
	if( owner_id == 0 )
		return NULL;
	// called for each vertex, the owner rarely changes
	if( list->last < list->count && list->items[list->last].owner_id == owner_id && list->items[list->last].used )
		return &list->items[list->last];
	for( i = 0; i < list->count; ++i )
	{
		if( list->items[i].owner_id == owner_id && list->items[i].used )
		{
			list->last = i;
			return &list->items[i];
		}
	}
	if( list->count == list->cap )
	{
		uint32_t new_cap = list->cap ? list->cap * 2u : 16u;
		if( new_cap > ( 1u << 20 ))
			return NULL;
		grown = (meta_owner_bounds_t *)realloc( list->items, (size_t)new_cap * sizeof( *grown ));
		if( !grown )
			return NULL;
		list->items = grown;
		list->cap = new_cap;
	}
	{
		meta_owner_bounds_t *b = &list->items[list->count++];
		memset( b, 0, sizeof( *b ));
		b->owner_id = owner_id;
		b->used = 1;
		for( i = 0; i < 3; ++i )
		{
			b->mins[i] = 1e30;
			b->maxs[i] = -1e30;
		}
		return b;
	}
}

static void update_owner_bounds( owner_bounds_list_t *list, uint64_t owner_id,
	const int64_t origin[3], double x, double y, double z )
{
	meta_owner_bounds_t *b = find_or_add_owner_bounds( list, owner_id );
	double p[3];
	int a;
	if( !b || !finite_double( x ) || !finite_double( y ) || !finite_double( z ))
		return;
	p[0] = (double)origin[0] + x;
	p[1] = (double)origin[1] + y;
	p[2] = (double)origin[2] + z;
	for( a = 0; a < 3; ++a )
	{
		if( p[a] < b->mins[a] ) b->mins[a] = p[a];
		if( p[a] > b->maxs[a] ) b->maxs[a] = p[a];
	}
}

static const meta_cell_t *find_meta_cell( const meta_cell_t *cells, uint32_t count, uint64_t id )
{
	uint32_t i;
	for( i = 0; i < count; ++i )
		if( cells[i].id == id )
			return &cells[i];
	return NULL;
}

static int parse_geom_bounds( const unsigned char *payload, size_t size, uint64_t cell_id,
	const meta_cell_t *cells, uint32_t cell_count, owner_bounds_list_t *bounds,
	char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	uint32_t mesh_count = 0, m;
	const int64_t zero_origin[3] = { 0, 0, 0 };
	const meta_cell_t *cell = find_meta_cell( cells, cell_count, cell_id );
	const int64_t *origin = cell ? cell->origin : zero_origin;
	if( !read_u32( &r, &mesh_count ) || mesh_count > ( 1u << 20 ))
	{
		set_error( error, error_size, "PXWM GEOM: invalid mesh count" );
		return 0;
	}
	for( m = 0; m < mesh_count; ++m )
	{
		uint64_t owner = 0;
		uint32_t vcount = 0, icount = 0, scount = 0, v, s;
		if( !read_u64( &r, &owner ) || !read_u32( &r, &vcount )
			|| vcount > ( 16u * 1024u * 1024u ) || (uint64_t)vcount * 32u > r.size - r.pos )
		{
			set_error( error, error_size, "PXWM GEOM: truncated mesh header" );
			return 0;
		}
		for( v = 0; v < vcount; ++v )
		{
			float pos[3];
			if( !read_f32( &r, &pos[0] ) || !read_f32( &r, &pos[1] ) || !read_f32( &r, &pos[2] )
				|| !read_bytes( &r, NULL, 20 ))
			{
				set_error( error, error_size, "PXWM GEOM: truncated vertex" );
				return 0;
			}
			if( owner != 0 )
				update_owner_bounds( bounds, owner, origin, pos[0], pos[1], pos[2] );
		}
		if( !read_u32( &r, &icount ) || icount > ( 64u * 1024u * 1024u )
			|| (uint64_t)icount * 4u > r.size - r.pos )
		{
			set_error( error, error_size, "PXWM GEOM: invalid index range" );
			return 0;
		}
		r.pos += (size_t)icount * 4u;
		if( !read_u32( &r, &scount ) || scount > 65536u || (uint64_t)scount * 36u > r.size - r.pos )
		{
			set_error( error, error_size, "PXWM GEOM: invalid submesh count" );
			return 0;
		}
		for( s = 0; s < scount; ++s )
		{
			uint32_t k;
			for( k = 0; k < 9; ++k )
				if( !read_bytes( &r, NULL, 4 ))
				{
					set_error( error, error_size, "PXWM GEOM: truncated submesh" );
					return 0;
				}
		}
	}
	if( r.pos != r.size )
	{
		set_error( error, error_size, "PXWM GEOM: trailing bytes" );
		return 0;
	}
	return 1;
}

static int parse_coll_bounds( const unsigned char *payload, size_t size, uint64_t cell_id,
	const meta_cell_t *cells, uint32_t cell_count, owner_bounds_list_t *bounds,
	char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	uint32_t count = 0, s;
	const int64_t zero_origin[3] = { 0, 0, 0 };
	const meta_cell_t *cell = find_meta_cell( cells, cell_count, cell_id );
	const int64_t *origin = cell ? cell->origin : zero_origin;
	if( !read_u32( &r, &count ) || count > ( 1u << 20 ))
	{
		set_error( error, error_size, "PXWM COLL: invalid shape count" );
		return 0;
	}
	for( s = 0; s < count; ++s )
	{
		uint32_t kind = 0, content = 0, material = 0, vcount = 0, icount = 0, pcount = 0, v;
		uint64_t owner = 0;
		if( !read_u32( &r, &kind ) || !read_u32( &r, &content ) || !read_u32( &r, &material )
			|| !read_u64( &r, &owner ) || !read_u32( &r, &vcount ) || !read_u32( &r, &icount )
			|| !read_u32( &r, &pcount ) )
		{
			set_error( error, error_size, "PXWM COLL: truncated header" );
			return 0;
		}
		if( vcount > ( 16u * 1024u * 1024u ) || pcount > 1024u
			|| (uint64_t)vcount * 12u > r.size - r.pos
			|| (uint64_t)icount * 4u > r.size - r.pos
			|| (uint64_t)pcount * 16u > r.size - r.pos )
		{
			set_error( error, error_size, "PXWM COLL: shape exceeds payload" );
			return 0;
		}
		for( v = 0; v < vcount; ++v )
		{
			float pos[3];
			if( !read_f32( &r, &pos[0] ) || !read_f32( &r, &pos[1] ) || !read_f32( &r, &pos[2] ))
			{
				set_error( error, error_size, "PXWM COLL: truncated vertex" );
				return 0;
			}
			if( owner != 0 )
				update_owner_bounds( bounds, owner, origin, pos[0], pos[1], pos[2] );
		}
		r.pos += (size_t)icount * 4u + (size_t)pcount * 16u;
		(void)kind; (void)content; (void)material;
	}
	if( r.pos != r.size )
	{
		set_error( error, error_size, "PXWM COLL: trailing bytes" );
		return 0;
	}
	return 1;
}

typedef struct
{
	uint64_t owner_id;
	uint32_t order;
	char model[16]; // "*" and a 32-bit number
} owner_model_t;

typedef struct
{
	owner_model_t *items;
	uint32_t count;
	uint32_t cap;
} owner_model_list_t;

static int compare_owner_models( const void *pa, const void *pb )
{
	const owner_model_t *a = (const owner_model_t *)pa;
	const owner_model_t *b = (const owner_model_t *)pb;
	if( a->owner_id != b->owner_id )
		return a->owner_id < b->owner_id ? -1 : 1;
	return a->order < b->order ? -1 : a->order > b->order;
}

// the first entity with this id wins
static const char *find_owner_model( const owner_model_list_t *list, uint64_t owner_id )
{
	uint32_t lo = 0, hi = list->count;
	while( lo < hi )
	{
		const uint32_t mid = lo + ( hi - lo ) / 2u;
		if( list->items[mid].owner_id < owner_id ) lo = mid + 1u;
		else hi = mid;
	}
	return ( lo < list->count && list->items[lo].owner_id == owner_id ) ? list->items[lo].model : NULL;
}

// Collects the brush models of all entities in one pass. Large worlds have tens of
// thousands of entities, reading the text again for each owner takes far too long.
static int build_owner_models( const char *text, owner_model_list_t *list )
{
	const char *p = text ? text : "";
	uint64_t id = 0;
	char model[128] = { 0 };
	int in_block = 0;
	while( *p )
	{
		while( *p && ( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ))
			++p;
		if( !*p ) break;
		if( *p == '{' )
		{
			in_block = 1;
			id = 0;
			model[0] = '\0';
			++p;
			continue;
		}
		if( *p == '}' )
		{
			if( in_block && id != 0 && model[0] == '*' && strlen( model ) < sizeof( list->items->model ))
			{
				owner_model_t *item;
				if( list->count == list->cap )
				{
					const uint32_t new_cap = list->cap ? list->cap * 2u : 256u;
					owner_model_t *grown = (owner_model_t *)realloc( list->items, (size_t)new_cap * sizeof( *grown ));
					if( !grown )
						return 0;
					list->items = grown;
					list->cap = new_cap;
				}
				item = &list->items[list->count];
				item->owner_id = id;
				item->order = list->count++;
				strcpy( item->model, model );
			}
			in_block = 0;
			++p;
			continue;
		}
		if( *p == '"' )
		{
			char key[128] = { 0 }, value[256] = { 0 };
			size_t k = 0, v = 0;
			++p;
			while( *p && *p != '"' && k + 1 < sizeof( key ))
				key[k++] = *p++;
			if( *p == '"' ) ++p;
			while( *p && ( *p == ' ' || *p == '\t' )) ++p;
			if( *p == '"' )
			{
				++p;
				while( *p && *p != '"' && v + 1 < sizeof( value ))
					value[v++] = *p++;
				if( *p == '"' ) ++p;
			}
			if( in_block )
			{
				if( strcmp( key, "pxwm_id" ) == 0 )
					id = strtoull( value, NULL, 10 );
				else if( strcmp( key, "model" ) == 0 && value[0] == '*' )
					snprintf( model, sizeof( model ), "%s", value );
			}
			continue;
		}
		++p;
	}
	if( list->count )
		qsort( list->items, list->count, sizeof( *list->items ), compare_owner_models );
	return 1;
}

static int add_meta_submodel( pxwm_meta_t *meta, const char *name, uint64_t owner_id,
	const double mins[3], const double maxs[3], char *error, size_t error_size )
{
	pxwm_meta_submodel_t *next;
	pxwm_meta_submodel_t *sub;
	uint32_t i;
	if( !name || name[0] != '*' || name[1] == '\0' )
		return 1;
	for( i = 0; i < meta->submodel_count; ++i )
		if( meta->submodels && meta->submodels[i].name && strcmp( meta->submodels[i].name, name ) == 0 )
			return 1;
	next = (pxwm_meta_submodel_t *)realloc( meta->submodels, (size_t)( meta->submodel_count + 1u ) * sizeof( *next ));
	if( !next )
	{
		set_error( error, error_size, "PXWM: out of memory for submodels" );
		return 0;
	}
	meta->submodels = next;
	sub = &meta->submodels[meta->submodel_count];
	memset( sub, 0, sizeof( *sub ));
	sub->name = (char *)malloc( strlen( name ) + 1u );
	if( !sub->name )
	{
		set_error( error, error_size, "PXWM: out of memory for submodel name" );
		return 0;
	}
	strcpy( sub->name, name );
	sub->owner_id = owner_id;
	for( i = 0; i < 3; ++i )
	{
		sub->mins[i] = mins[i];
		sub->maxs[i] = maxs[i];
	}
	meta->submodel_count++;
	return 1;
}

/* children always follow their parent, so a valid tree can not contain cycles */
static int clip_child_valid( int32_t child, int64_t parent, uint32_t node_count )
{
	return child < 0 ? child >= -32768 : ( child > parent && (uint32_t)child < node_count );
}

static int parse_hulls_chunk( const unsigned char *data, size_t size, pxwm_meta_t *out, char *error, size_t error_size )
{
	meta_reader_t r;
	uint32_t planes = 0, nodes = 0, models = 0, i, k, v = 0;
	r.data = data; r.size = size; r.pos = 0;
	if( !read_u32( &r, &planes ) || !read_u32( &r, &nodes ) || !read_u32( &r, &models )
		|| (uint64_t)planes * 20u + (uint64_t)nodes * 12u + (uint64_t)models * 44u != (uint64_t)( r.size - r.pos ))
	{
		set_error( error, error_size, "PXWM HULL: invalid chunk size" );
		return 0;
	}
	if( !models ) return 1;
	if( !planes ) goto invalid;
	out->clip_planes = (pxwm_meta_clipplane_t *)calloc( planes, sizeof( *out->clip_planes ));
	out->clip_nodes = (pxwm_meta_clipnode_t *)calloc( nodes ? nodes : 1u, sizeof( *out->clip_nodes ));
	out->clip_models = (pxwm_meta_clipmodel_t *)calloc( models, sizeof( *out->clip_models ));
	if( !out->clip_planes || !out->clip_nodes || !out->clip_models )
	{
		set_error( error, error_size, "PXWM HULL: out of memory" );
		return 0;
	}
	out->clip_plane_count = planes;
	out->clip_node_count = nodes;
	out->clip_model_count = models;
	for( i = 0; i < planes; ++i )
	{
		pxwm_meta_clipplane_t *p = &out->clip_planes[i];
		for( k = 0; k < 3; ++k )
			if( !read_f32( &r, &p->normal[k] ) || !finite_float( p->normal[k] )) goto invalid;
		if( !read_f32( &r, &p->dist ) || !finite_float( p->dist ) || !read_u32( &r, &v )) goto invalid;
		p->type = (int32_t)v;
	}
	for( i = 0; i < nodes; ++i )
	{
		pxwm_meta_clipnode_t *n = &out->clip_nodes[i];
		if( !read_u32( &r, &v ) || v >= planes ) goto invalid;
		n->plane = (int32_t)v;
		for( k = 0; k < 2; ++k )
		{
			if( !read_u32( &r, &v ) || !clip_child_valid( (int32_t)v, i, nodes )) goto invalid;
			n->children[k] = (int32_t)v;
		}
	}
	for( i = 0; i < models; ++i )
	{
		pxwm_meta_clipmodel_t *m = &out->clip_models[i];
		for( k = 0; k < 3; ++k )
			if( !read_f32( &r, &m->mins[k] ) || !finite_float( m->mins[k] )) goto invalid;
		for( k = 0; k < 3; ++k )
			if( !read_f32( &r, &m->maxs[k] ) || !finite_float( m->maxs[k] ) || m->mins[k] > m->maxs[k] ) goto invalid;
		for( k = 0; k < 4; ++k )
		{
			if( !read_u32( &r, &v ) || !clip_child_valid( (int32_t)v, -1, nodes )) goto invalid;
			m->headnode[k] = (int32_t)v;
		}
		if( !read_u32( &r, &m->flags )) goto invalid;
	}
	return 1;
invalid:
	set_error( error, error_size, "PXWM HULL: invalid hull data" );
	return 0;
}

static int parse_faces_chunk( const unsigned char *data, size_t size, pxwm_meta_t *out, char *error, size_t error_size )
{
	meta_reader_t r;
	uint32_t textures = 0, faces = 0, vertices = 0, i;
	r.data = data; r.size = size; r.pos = 0;
	if( !read_u32( &r, &textures ) || !read_u32( &r, &faces ) || !read_u32( &r, &vertices )
		|| (uint64_t)textures * 72u + (uint64_t)faces * 16u + (uint64_t)vertices * 12u != (uint64_t)( r.size - r.pos ))
	{
		set_error( error, error_size, "PXWM FACE: invalid chunk size" );
		return 0;
	}
	if( !textures || !faces || !vertices ) return 1;
	out->face_textures = (pxwm_meta_facetex_t *)calloc( textures, sizeof( *out->face_textures ));
	out->faces = (pxwm_meta_face_t *)calloc( faces, sizeof( *out->faces ));
	out->face_vertices = (float *)calloc( vertices, 3 * sizeof( float ));
	if( !out->face_textures || !out->faces || !out->face_vertices )
	{
		set_error( error, error_size, "PXWM FACE: out of memory" );
		return 0;
	}
	out->face_texture_count = textures;
	out->face_count = faces;
	out->face_vertex_count = vertices;
	for( i = 0; i < textures; ++i )
	{
		pxwm_meta_facetex_t *t = &out->face_textures[i];
		if( !read_bytes( &r, t->name, sizeof( t->name )) || !read_u32( &r, &t->width ) || !read_u32( &r, &t->height )) goto invalid;
		t->name[sizeof( t->name ) - 1] = '\0';
	}
	for( i = 0; i < faces; ++i )
	{
		pxwm_meta_face_t *f = &out->faces[i];
		if( !read_u32( &r, &f->node ) || !read_u32( &r, &f->texture ) || !read_u32( &r, &f->first_vertex ) || !read_u32( &r, &f->vertex_count )) goto invalid;
		if( f->texture >= textures || f->vertex_count < 3 || (uint64_t)f->first_vertex + f->vertex_count > vertices ) goto invalid;
		if( i && f->node < out->faces[i - 1].node ) goto invalid;
	}
	for( i = 0; i < vertices * 3; ++i )
		if( !read_f32( &r, &out->face_vertices[i] ) || !finite_float( out->face_vertices[i] )) goto invalid;
	return 1;
invalid:
	set_error( error, error_size, "PXWM FACE: invalid face data" );
	return 0;
}

static int append_entity_key_submodels( const char *text, pxwm_meta_t *meta, char *error, size_t error_size )
{
	const char *p = text ? text : "";
	uint64_t id = 0;
	char model[128] = { 0 };
	double mins[3] = { 0, 0, 0 }, maxs[3] = { 0, 0, 0 };
	int have_mins = 0, have_maxs = 0, in_block = 0;
	while( *p )
	{
		while( *p && ( *p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' ))
			++p;
		if( !*p ) break;
		if( *p == '{' )
		{
			in_block = 1;
			id = 0;
			model[0] = '\0';
			have_mins = have_maxs = 0;
			++p;
			continue;
		}
		if( *p == '}' )
		{
			if( in_block && model[0] == '*' && have_mins && have_maxs )
			{
				if( !add_meta_submodel( meta, model, id, mins, maxs, error, error_size ))
					return 0;
			}
			in_block = 0;
			++p;
			continue;
		}
		if( *p == '"' )
		{
			char key[128] = { 0 }, value[256] = { 0 };
			size_t k = 0, v = 0;
			++p;
			while( *p && *p != '"' && k + 1 < sizeof( key ))
				key[k++] = *p++;
			if( *p == '"' ) ++p;
			while( *p && ( *p == ' ' || *p == '\t' )) ++p;
			if( *p == '"' )
			{
				++p;
				while( *p && *p != '"' && v + 1 < sizeof( value ))
					value[v++] = *p++;
				if( *p == '"' ) ++p;
			}
			if( in_block )
			{
				if( strcmp( key, "pxwm_id" ) == 0 )
					id = strtoull( value, NULL, 10 );
				else if( strcmp( key, "model" ) == 0 && value[0] == '*' )
					snprintf( model, sizeof( model ), "%s", value );
				else if( strcmp( key, "pxwm_mins" ) == 0 )
					have_mins = sscanf( value, "%lf %lf %lf", &mins[0], &mins[1], &mins[2] ) == 3;
				else if( strcmp( key, "pxwm_maxs" ) == 0 )
					have_maxs = sscanf( value, "%lf %lf %lf", &maxs[0], &maxs[1], &maxs[2] ) == 3;
			}
			continue;
		}
		++p;
	}
	return 1;
}

static int parse_cells_chunk( const unsigned char *payload, size_t size, uint32_t *out_count,
	meta_cell_t **out_cells, char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	meta_cell_t *cells = NULL;
	uint32_t count = 0, i;
	if( !read_u32( &r, &count ) || count > ( 1u << 20 ))
	{
		set_error( error, error_size, "PXWM CELL: invalid cell count" );
		return 0;
	}
	cells = (meta_cell_t *)calloc( count ? count : 1, sizeof( *cells ));
	if( !cells )
	{
		set_error( error, error_size, "PXWM CELL: out of memory" );
		return 0;
	}
	for( i = 0; i < count; ++i )
	{
		uint64_t u = 0;
		uint32_t k, neighbor_count = 0, flags = 0;
		float f = 0.0f;
		if( !read_u64( &r, &u )) goto truncated; /* id */
		cells[i].id = u;
		for( k = 0; k < 3; ++k )
		{
			uint64_t o = 0;
			if( !read_u64( &r, &o )) goto truncated; /* origin */
			cells[i].origin[k] = (int64_t)o;
		}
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
		free( cells );
		set_error( error, error_size, "PXWM CELL: trailing bytes" );
		return 0;
	}
	*out_count = count;
	*out_cells = cells;
	return 1;
truncated:
	free( cells );
	set_error( error, error_size, "PXWM CELL: truncated cell" );
	return 0;
}

typedef struct
{
	const unsigned char *data;      /* non-NULL for the in-memory entry point */
	size_t size;                    /* complete file size */
	pxwm_meta_read_fn read;         /* non-NULL for the streaming entry point */
	void *userdata;
	const unsigned char *directory; /* chunk_count * 48 bytes */
} meta_source_t;

static int stream_fetch( const meta_source_t *src, uint64_t offset, uint64_t size,
	unsigned char **out_buf, char *error, size_t error_size )
{
	unsigned char *buf;
	if( offset > src->size || size > src->size - offset || size > ( 256u << 20 ))
	{
		set_error( error, error_size, "PXWM: chunk outside file bounds" );
		return 0;
	}
	buf = (unsigned char *)malloc( (size_t)size ? (size_t)size : 1u );
	if( !buf )
	{
		set_error( error, error_size, "PXWM: out of memory reading chunk" );
		return 0;
	}
	if( size && !src->read( src->userdata, offset, buf, (size_t)size ))
	{
		free( buf );
		set_error( error, error_size, "PXWM: short read on chunk" );
		return 0;
	}
	*out_buf = buf;
	return 1;
}

static int read_chunk_payload( const meta_source_t *src, const unsigned char *entry,
	const unsigned char **out_ptr, size_t *out_size, unsigned char **out_owned,
	char *error, size_t error_size )
{
	uint16_t flags = PXWM_ReadLE16( entry + 4 );
	uint64_t offset = PXWM_ReadLE64( entry + 16 );
	uint64_t stored = PXWM_ReadLE64( entry + 24 );
	uint64_t uncompressed = PXWM_ReadLE64( entry + 32 );
	uint32_t codec = (flags >> 1) & 3u;
	*out_owned = NULL;
	if( offset > src->size || stored > src->size - offset )
	{
		set_error( error, error_size, "PXWM: chunk outside file bounds" );
		return 0;
	}
	if( codec == 0 )
	{
		if( src->data )
		{
			*out_ptr = src->data + (size_t)offset;
			*out_size = (size_t)stored;
			return 1;
		}
		{
			unsigned char *buf = NULL;
			if( !stream_fetch( src, offset, stored, &buf, error, error_size ))
				return 0;
			*out_ptr = buf;
			*out_size = (size_t)stored;
			*out_owned = buf;
			return 1;
		}
	}
	if( codec == 1 )
	{
		unsigned char *buf;
		const unsigned char *compressed = NULL;
		unsigned char *owned_compressed = NULL;
		if( uncompressed > ( 256u << 20 ))
		{
			set_error( error, error_size, "PXWM: decompressed chunk exceeds limit" );
			return 0;
		}
		if( src->data )
		{
			compressed = src->data + (size_t)offset;
		}
		else
		{
			if( !stream_fetch( src, offset, stored, &owned_compressed, error, error_size ))
				return 0;
			compressed = owned_compressed;
		}
		buf = (unsigned char *)malloc( (size_t)uncompressed ? (size_t)uncompressed : 1u );
		if( !buf )
		{
			free( owned_compressed );
			set_error( error, error_size, "PXWM: out of memory decompressing chunk" );
			return 0;
		}
		if( !lz4_block_decode( compressed, (size_t)stored, buf, (size_t)uncompressed ))
		{
			free( buf );
			free( owned_compressed );
			set_error( error, error_size, "PXWM: LZ4 chunk decode failed" );
			return 0;
		}
		free( owned_compressed );
		*out_ptr = buf;
		*out_size = (size_t)uncompressed;
		*out_owned = buf;
		return 1;
	}
	set_error( error, error_size, "PXWM: unsupported chunk codec" );
	return 0;
}

static int meta_load_source( const meta_source_t *src, const unsigned char *header,
	pxwm_meta_t *out, char *error, size_t error_size )
{
	string_table_t strings = { NULL, 0 };
	meta_cell_t *cells = NULL;
	uint32_t cell_count_meta = 0;
	owner_bounds_list_t owner_bounds = { NULL, 0, 0, 0 };
	owner_model_list_t owner_models = { NULL, 0, 0 };
	uint32_t i, chunk_count;
	int saw_info = 0;

	chunk_count = PXWM_ReadLE32( header + 32 );
	out->version_major = PXWM_ReadLE16( header + 4 );
	out->version_minor = PXWM_ReadLE16( header + 6 );
	out->chunk_count = chunk_count;
	out->features_required = PXWM_ReadLE64( header + 40 );
	out->features_optional = PXWM_ReadLE64( header + 48 );

	/* First pass: strings and cell origins are needed regardless of chunk order. */
	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *entry = src->directory + (size_t)i * 48u;
		uint32_t type = PXWM_ReadLE32( entry + 0 );
		const unsigned char *payload = NULL;
		unsigned char *owned = NULL;
		size_t payload_size = 0;
		if( type == chunk_type( 'S', 'T', 'R', 'S' ))
		{
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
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
		else if( type == chunk_type( 'C', 'E', 'L', 'L' ))
		{
			if( cells )
			{
				set_error( error, error_size, "PXWM: duplicate CELL chunk" );
				goto fail;
			}
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			if( !parse_cells_chunk( payload, payload_size, &cell_count_meta, &cells, error, error_size ))
			{
				free( owned );
				goto fail;
			}
			out->cell_count = cell_count_meta;
			free( owned );
		}
	}
	out->string_count = strings.count;

	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *entry = src->directory + (size_t)i * 48u;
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
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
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
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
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
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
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
			/* Already parsed in the first pass to provide cell origins. */
		}
		else if( type == chunk_type( 'H', 'U', 'L', 'L' ) && entry[6] == 1 )
		{
			int ok;
			if( out->clip_models )
			{
				set_error( error, error_size, "PXWM: duplicate HULL chunk" );
				goto fail;
			}
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			ok = parse_hulls_chunk( payload, payload_size, out, error, error_size );
			free( owned );
			if( !ok ) goto fail;
		}
		else if( type == chunk_type( 'F', 'A', 'C', 'E' ) && entry[6] == 1 )
		{
			int ok;
			if( out->faces )
			{
				set_error( error, error_size, "PXWM: duplicate FACE chunk" );
				goto fail;
			}
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			ok = parse_faces_chunk( payload, payload_size, out, error, error_size );
			free( owned );
			if( !ok ) goto fail;
		}
		else if( type == chunk_type( 'G', 'E', 'O', 'M' ))
		{
			uint64_t cell_id = PXWM_ReadLE64( entry + 8 );
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			if( !parse_geom_bounds( payload, payload_size, cell_id, cells, cell_count_meta, &owner_bounds, error, error_size ))
			{
				free( owned );
				goto fail;
			}
			free( owned );
		}
		else if( type == chunk_type( 'C', 'O', 'L', 'L' ))
		{
			uint64_t cell_id = PXWM_ReadLE64( entry + 8 );
			if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
				goto fail;
			if( !parse_coll_bounds( payload, payload_size, cell_id, cells, cell_count_meta, &owner_bounds, error, error_size ))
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
	if( owner_bounds.count )
	{
		uint32_t n;
		out->submodels = (pxwm_meta_submodel_t *)calloc( owner_bounds.count, sizeof( *out->submodels ));
		if( !out->submodels || !build_owner_models( out->entities, &owner_models ))
		{
			set_error( error, error_size, "PXWM: out of memory" );
			goto fail;
		}
		for( n = 0; n < owner_bounds.count; ++n )
		{
			meta_owner_bounds_t *b = &owner_bounds.items[n];
			const char *model;
			pxwm_meta_submodel_t *sub;
			if( !b->used || b->mins[0] > b->maxs[0] || b->mins[1] > b->maxs[1] || b->mins[2] > b->maxs[2] )
				continue;
			model = find_owner_model( &owner_models, b->owner_id );
			if( !model || model[1] == '\0' )
				continue;
			sub = &out->submodels[out->submodel_count++];
			sub->owner_id = b->owner_id;
			sub->name = (char *)malloc( strlen( model ) + 1u );
			if( !sub->name )
			{
				set_error( error, error_size, "PXWM: out of memory" );
				goto fail;
			}
			strcpy( sub->name, model );
			{
				int a;
				for( a = 0; a < 3; ++a )
				{
					sub->mins[a] = b->mins[a];
					sub->maxs[a] = b->maxs[a];
				}
			}
		}
	}
	if( !append_entity_key_submodels( out->entities, out, error, error_size ))
		goto fail;
	free( cells );
	free_owner_bounds( &owner_bounds );
	free( owner_models.items );
	free_string_table( &strings );
	return 1;

fail:
	free( cells );
	free_owner_bounds( &owner_bounds );
	free( owner_models.items );
	free_string_table( &strings );
	PXWM_MetaFree( out );
	return 0;
}

static int probe_stream_directory( const unsigned char *data, const unsigned char *dir,
	uint64_t file_size, pxwm_probe_info_t *out, char *error, size_t error_size )
{
	uint16_t version_major, version_minor, entry_size, reserved0;
	uint32_t header_size, flags, chunk_count, reserved1;
	uint64_t file_size_hdr, dir_offset, features_required, features_optional;
	uint64_t dir_bytes, i;

	if( memcmp( data, "PXWM", 4 ) != 0 )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_BAD_MAGIC ));
		return 0;
	}
	version_major = PXWM_ReadLE16( data + 4 );
	version_minor = PXWM_ReadLE16( data + 6 );
	header_size = PXWM_ReadLE32( data + 8 );
	flags = PXWM_ReadLE32( data + 12 );
	file_size_hdr = PXWM_ReadLE64( data + 16 );
	dir_offset = PXWM_ReadLE64( data + 24 );
	chunk_count = PXWM_ReadLE32( data + 32 );
	entry_size = PXWM_ReadLE16( data + 36 );
	reserved0 = PXWM_ReadLE16( data + 38 );
	features_required = PXWM_ReadLE64( data + 40 );
	features_optional = PXWM_ReadLE64( data + 48 );
	reserved1 = PXWM_ReadLE32( data + 60 );

	if( version_major != 1 || header_size != PXWM_PROBE_HEADER_SIZE )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_BAD_VERSION ));
		return 0;
	}
	if( flags != 1 || entry_size != PXWM_PROBE_DIR_ENTRY_SIZE || reserved0 != 0 || reserved1 != 0
		|| file_size_hdr != file_size )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_BAD_HEADER ));
		return 0;
	}
	if( dir_offset < PXWM_PROBE_HEADER_SIZE || (dir_offset % PXWM_PROBE_ALIGNMENT) != 0
		|| chunk_count > PXWM_PROBE_MAX_CHUNKS )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_BAD_HEADER ));
		return 0;
	}
	if( features_required & ~PXWM_PROBE_KNOWN_REQUIRED_MASK )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_UNSUPPORTED_FEATURE ));
		return 0;
	}
	dir_bytes = (uint64_t)chunk_count * PXWM_PROBE_DIR_ENTRY_SIZE;
	if( dir_offset > file_size || dir_bytes > file_size - dir_offset )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_TRUNCATED ));
		return 0;
	}
	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *e = dir + (size_t)(i * PXWM_PROBE_DIR_ENTRY_SIZE);
		uint32_t type = PXWM_ReadLE32( e + 0 );
		uint16_t cflags = PXWM_ReadLE16( e + 4 );
		uint64_t cell_id = PXWM_ReadLE64( e + 8 );
		uint64_t offset = PXWM_ReadLE64( e + 16 );
		uint64_t stored = PXWM_ReadLE64( e + 24 );
		uint64_t uncompressed = PXWM_ReadLE64( e + 32 );
		uint32_t reserved = PXWM_ReadLE32( e + 44 );
		uint32_t codec = (cflags >> 1) & 3u;
		if( type == 0 || cell_id == 0 || reserved != 0 || (cflags & 0xC000u) != 0
			|| codec > 1u || offset < PXWM_PROBE_HEADER_SIZE || (offset % PXWM_PROBE_ALIGNMENT) != 0
			|| offset > file_size || stored > file_size - offset
			|| stored > 0x7FFFFFFFULL || uncompressed > 0x7FFFFFFFULL
			|| (codec == 0u && stored != uncompressed )
			|| (codec == 1u && !((features_required | features_optional) & (1ULL << 8))))
		{
			set_error( error, error_size, PXWM_ProbeErrorString(
				codec == 1u && !((features_required | features_optional) & (1ULL << 8))
				? PXWM_PROBE_UNSUPPORTED_FEATURE : PXWM_PROBE_BAD_DIRECTORY ));
			return 0;
		}
	}
	if( out )
	{
		out->version_major = version_major;
		out->version_minor = version_minor;
		out->chunk_count = chunk_count;
		out->features_required = features_required;
		out->features_optional = features_optional;
	}
	return 1;
}

int PXWM_MetaLoad( const unsigned char *data, size_t size, pxwm_meta_t *out, char *error, size_t error_size )
{
	meta_source_t src = { NULL, 0, NULL, NULL, NULL };
	pxwm_probe_info_t probe;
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
	src.data = data;
	src.size = size;
	src.directory = data + (size_t)PXWM_ReadLE64( data + 24 );
	return meta_load_source( &src, data, out, error, error_size );
}

int PXWM_MetaLoadStream( pxwm_meta_read_fn read_fn, void *userdata, uint64_t file_size,
	pxwm_meta_t *out, char *error, size_t error_size )
{
	unsigned char header[PXWM_PROBE_HEADER_SIZE];
	unsigned char *directory = NULL;
	uint32_t chunk_count;
	uint64_t dir_offset, dir_bytes;
	pxwm_probe_info_t probe;
	meta_source_t src = { NULL, 0, NULL, NULL, NULL };

	if( error && error_size ) error[0] = '\0';
	if( !out ) return 0;
	memset( out, 0, sizeof( *out ));
	if( !read_fn )
	{
		set_error( error, error_size, "PXWM: null stream reader" );
		return 0;
	}
	if( file_size < PXWM_PROBE_HEADER_SIZE || !read_fn( userdata, 0, header, sizeof( header )))
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_TRUNCATED ));
		return 0;
	}
	chunk_count = PXWM_ReadLE32( header + 32 );
	dir_offset = PXWM_ReadLE64( header + 24 );
	dir_bytes = (uint64_t)chunk_count * PXWM_PROBE_DIR_ENTRY_SIZE;
	if( chunk_count > PXWM_PROBE_MAX_CHUNKS || dir_offset > file_size || dir_bytes > file_size - dir_offset )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_TRUNCATED ));
		return 0;
	}
	if( dir_bytes )
	{
		directory = (unsigned char *)malloc( (size_t)dir_bytes );
		if( !directory )
		{
			set_error( error, error_size, "PXWM: out of memory reading directory" );
			return 0;
		}
		if( !read_fn( userdata, dir_offset, directory, (size_t)dir_bytes ))
		{
			free( directory );
			set_error( error, error_size, "PXWM: short read on chunk directory" );
			return 0;
		}
	}
	if( !probe_stream_directory( header, directory, file_size, &probe, error, error_size ))
	{
		free( directory );
		return 0;
	}
	src.size = file_size;
	src.read = read_fn;
	src.userdata = userdata;
	src.directory = directory;
	if( !meta_load_source( &src, header, out, error, error_size ))
	{
		free( directory );
		return 0;
	}
	free( directory );
	return 1;
}

static int meta_cell_exists( const pxwm_meta_cell_t *cells, uint32_t count, uint64_t id )
{
	uint32_t i;
	for( i = 0; i < count; ++i )
		if( cells[i].id == id )
			return 1;
	return 0;
}

static int parse_cells_for_meta( const unsigned char *payload, size_t size, pxwm_meta_cells_t *out,
	char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	pxwm_meta_cell_t *cells;
	uint32_t count = 0, i;
	if( !read_u32( &r, &count ) || count > ( 1u << 20 ))
	{
		set_error( error, error_size, "PXWM CELL: invalid cell count" );
		return 0;
	}
	cells = (pxwm_meta_cell_t *)calloc( count ? count : 1, sizeof( *cells ));
	if( !cells )
	{
		set_error( error, error_size, "PXWM CELL: out of memory" );
		return 0;
	}
	for( i = 0; i < count; ++i )
	{
		uint64_t u = 0;
		uint32_t k, neighbor_count = 0, flags = 0;
		float f = 0.0f;
		if( !read_u64( &r, &u )) goto truncated; /* id */
		if( u == 0 || u == UINT64_MAX )
		{
			free( cells );
			set_error( error, error_size, "PXWM CELL: invalid cell id" );
			return 0;
		}
		for( k = 0; k < i; ++k )
		{
			if( cells[k].id == u )
			{
				free( cells );
				set_error( error, error_size, "PXWM CELL: duplicate cell id" );
				return 0;
			}
		}
		cells[i].id = u;
		for( k = 0; k < 3; ++k )
		{
			uint64_t o = 0;
			if( !read_u64( &r, &o )) goto truncated; /* origin */
			cells[i].origin[k] = (int64_t)o;
		}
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
		free( cells );
		set_error( error, error_size, "PXWM CELL: trailing bytes" );
		return 0;
	}
	out->cells = cells;
	out->cell_count = count;
	return 1;
truncated:
	free( cells );
	set_error( error, error_size, "PXWM CELL: truncated cell" );
	return 0;
}

static int parse_visibility_for_meta( const unsigned char *payload, size_t size, pxwm_meta_cells_t *out,
	char *error, size_t error_size )
{
	meta_reader_t r = { payload, size, 0 };
	pxwm_meta_vis_t *vis;
	uint32_t count = 0, i, j;
	if( !read_u32( &r, &count ) || count == 0 || count > 65536 || count > r.size / 12u )
	{
		set_error( error, error_size, "PXWM VISI: invalid/truncated chunk count" );
		return 0;
	}
	vis = (pxwm_meta_vis_t *)calloc( count, sizeof( *vis ));
	if( !vis )
	{
		set_error( error, error_size, "PXWM VISI: out of memory" );
		return 0;
	}
	for( i = 0; i < count; ++i )
	{
		uint64_t cell_id = 0, visible_id = 0;
		uint32_t visible_count = 0, n;
		if( !read_u64( &r, &cell_id ) || !read_u32( &r, &visible_count ))
			goto truncated;
		if( cell_id == 0 || cell_id == UINT64_MAX || !meta_cell_exists( out->cells, out->cell_count, cell_id ))
			goto bad_ref;
		for( j = 0; j < i; ++j )
		{
			if( vis[j].cell_id == cell_id )
			{
				set_error( error, error_size, "PXWM VISI: duplicate visibility entry for cell" );
				goto fail;
			}
		}
		if( visible_count > 65536 || (uint64_t)visible_count * 8u > r.size - r.pos )
			goto truncated;
		vis[i].cell_id = cell_id;
		vis[i].visible_count = visible_count;
		vis[i].visible_cells = visible_count ? (uint64_t *)calloc( visible_count, sizeof( uint64_t )) : NULL;
		if( visible_count && !vis[i].visible_cells )
		{
			set_error( error, error_size, "PXWM VISI: out of memory" );
			goto fail;
		}
		for( n = 0; n < visible_count; ++n )
		{
			if( !read_u64( &r, &visible_id ))
				goto truncated;
			if( !meta_cell_exists( out->cells, out->cell_count, visible_id ))
				goto bad_ref;
			for( j = 0; j < n; ++j )
			{
				if( vis[i].visible_cells[j] == visible_id )
				{
					set_error( error, error_size, "PXWM VISI: duplicate cell in visibility list" );
					goto fail;
				}
			}
			vis[i].visible_cells[n] = visible_id;
		}
	}
	if( r.pos != r.size )
	{
		set_error( error, error_size, "PXWM VISI: trailing bytes" );
		goto fail;
	}
	out->visibility = vis;
	out->visibility_count = count;
	return 1;
truncated:
	set_error( error, error_size, "PXWM VISI: truncated entry" );
	goto fail;
bad_ref:
	set_error( error, error_size, "PXWM VISI: cell reference does not exist" );
fail:
	for( i = 0; i < count; ++i )
		free( vis[i].visible_cells );
	free( vis );
	return 0;
}

static int meta_cells_from_source( const meta_source_t *src, const unsigned char *header,
	pxwm_meta_cells_t *out, char *error, size_t error_size )
{
	uint32_t chunk_count = PXWM_ReadLE32( header + 32 );
	uint32_t i;
	int saw_info = 0, saw_cells = 0, saw_visi = 0;

	memset( out, 0, sizeof( *out ));

	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *entry = src->directory + (size_t)i * 48u;
		uint32_t type = PXWM_ReadLE32( entry + 0 );
		const unsigned char *payload = NULL;
		unsigned char *owned = NULL;
		size_t payload_size = 0;
		if( type != chunk_type( 'I', 'N', 'F', 'O' ))
			continue;
		if( saw_info )
		{
			set_error( error, error_size, "PXWM: duplicate INFO chunk" );
			return 0;
		}
		if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
			return 0;
		{
			meta_reader_t rr = { payload, payload_size, 0 };
			uint32_t flags32 = 0, cs = 0, a;
			uint64_t u = 0;
			double wmin[3], wmax[3];
			int ok = payload_size == 80;
			if( ok && (!read_u32( &rr, &flags32 ) || !read_u32( &rr, &cs )))
				ok = 0;
			for( a = 0; ok && a < 3; ++a )
			{
				if( !read_u64( &rr, &u )) ok = 0;
				else out->grid_origin[a] = (int64_t)u;
			}
			for( a = 0; ok && a < 3; ++a )
				if( !read_f64( &rr, &wmin[a] )) ok = 0;
			for( a = 0; ok && a < 3; ++a )
				if( !read_f64( &rr, &wmax[a] )) ok = 0;
			(void)flags32;
			if( !ok || ( cs != 1024 && cs != 2048 && cs != 4096 && cs != 8192 && cs != 16384 && cs != 32768 )
				|| !finite_double( wmin[0] ) || !finite_double( wmin[1] ) || !finite_double( wmin[2] )
				|| !finite_double( wmax[0] ) || !finite_double( wmax[1] ) || !finite_double( wmax[2] )
				|| wmin[0] > wmax[0] || wmin[1] > wmax[1] || wmin[2] > wmax[2] )
			{
				free( owned );
				set_error( error, error_size, "PXWM INFO: invalid chunk" );
				return 0;
			}
			out->cell_size = cs;
			for( a = 0; a < 3; ++a )
			{
				out->world_min[a] = wmin[a];
				out->world_max[a] = wmax[a];
			}
			saw_info = 1;
		}
		free( owned );
	}

	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *entry = src->directory + (size_t)i * 48u;
		uint32_t type = PXWM_ReadLE32( entry + 0 );
		const unsigned char *payload = NULL;
		unsigned char *owned = NULL;
		size_t payload_size = 0;
		if( type != chunk_type( 'C', 'E', 'L', 'L' ))
			continue;
		if( saw_cells )
		{
			set_error( error, error_size, "PXWM: duplicate CELL chunk" );
			goto fail;
		}
		if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
			goto fail;
		if( !parse_cells_for_meta( payload, payload_size, out, error, error_size ))
		{
			free( owned );
			goto fail;
		}
		free( owned );
		saw_cells = 1;
	}

	for( i = 0; i < chunk_count; ++i )
	{
		const unsigned char *entry = src->directory + (size_t)i * 48u;
		uint32_t type = PXWM_ReadLE32( entry + 0 );
		const unsigned char *payload = NULL;
		unsigned char *owned = NULL;
		size_t payload_size = 0;
		if( type != chunk_type( 'V', 'I', 'S', 'I' ))
			continue;
		if( saw_visi )
		{
			set_error( error, error_size, "PXWM: duplicate VISI chunk" );
			goto fail;
		}
		if( !read_chunk_payload( src, entry, &payload, &payload_size, &owned, error, error_size ))
			goto fail;
		if( !parse_visibility_for_meta( payload, payload_size, out, error, error_size ))
		{
			free( owned );
			goto fail;
		}
		free( owned );
		saw_visi = 1;
	}

	if( !saw_info )
	{
		set_error( error, error_size, "PXWM: missing INFO chunk" );
		goto fail;
	}
	if( !saw_cells )
	{
		set_error( error, error_size, "PXWM: missing CELL chunk" );
		goto fail;
	}
	return 1;
fail:
	PXWM_MetaCellsFree( out );
	return 0;
}

int PXWM_MetaLoadCells( const unsigned char *data, size_t size, pxwm_meta_cells_t *out,
	char *error, size_t error_size )
{
	meta_source_t src = { NULL, 0, NULL, NULL, NULL };
	pxwm_probe_info_t probe;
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
	src.data = data;
	src.size = size;
	src.directory = data + (size_t)PXWM_ReadLE64( data + 24 );
	return meta_cells_from_source( &src, data, out, error, error_size );
}

int PXWM_MetaLoadCellsStream( pxwm_meta_read_fn read_fn, void *userdata, uint64_t file_size,
	pxwm_meta_cells_t *out, char *error, size_t error_size )
{
	unsigned char header[PXWM_PROBE_HEADER_SIZE];
	unsigned char *directory = NULL;
	uint32_t chunk_count;
	uint64_t dir_offset, dir_bytes;
	pxwm_probe_info_t probe;
	meta_source_t src = { NULL, 0, NULL, NULL, NULL };
	int ok;

	if( error && error_size ) error[0] = '\0';
	if( !out ) return 0;
	memset( out, 0, sizeof( *out ));
	if( !read_fn )
	{
		set_error( error, error_size, "PXWM: null stream reader" );
		return 0;
	}
	if( file_size < PXWM_PROBE_HEADER_SIZE || !read_fn( userdata, 0, header, sizeof( header )))
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_TRUNCATED ));
		return 0;
	}
	chunk_count = PXWM_ReadLE32( header + 32 );
	dir_offset = PXWM_ReadLE64( header + 24 );
	dir_bytes = (uint64_t)chunk_count * PXWM_PROBE_DIR_ENTRY_SIZE;
	if( chunk_count > PXWM_PROBE_MAX_CHUNKS || dir_offset > file_size || dir_bytes > file_size - dir_offset )
	{
		set_error( error, error_size, PXWM_ProbeErrorString( PXWM_PROBE_TRUNCATED ));
		return 0;
	}
	if( dir_bytes )
	{
		directory = (unsigned char *)malloc( (size_t)dir_bytes );
		if( !directory )
		{
			set_error( error, error_size, "PXWM: out of memory reading directory" );
			return 0;
		}
		if( !read_fn( userdata, dir_offset, directory, (size_t)dir_bytes ))
		{
			free( directory );
			set_error( error, error_size, "PXWM: short read on chunk directory" );
			return 0;
		}
	}
	if( !probe_stream_directory( header, directory, file_size, &probe, error, error_size ))
	{
		free( directory );
		return 0;
	}
	src.size = file_size;
	src.read = read_fn;
	src.userdata = userdata;
	src.directory = directory;
	ok = meta_cells_from_source( &src, header, out, error, error_size );
	free( directory );
	return ok;
}

void PXWM_MetaCellsFree( pxwm_meta_cells_t *cells )
{
	uint32_t i;
	if( !cells ) return;
	for( i = 0; i < cells->visibility_count; ++i )
		free( cells->visibility ? cells->visibility[i].visible_cells : NULL );
	free( cells->visibility );
	free( cells->cells );
	memset( cells, 0, sizeof( *cells ));
}

int PXWM_MetaPointCell( const pxwm_meta_cells_t *cells, const double world[3], uint64_t *cell_id )
{
	int64_t idx[3];
	uint64_t id;
	int a;

	if( !cells || !world || !cell_id )
		return 0;
	*cell_id = 0;
	if( cells->cell_size != 1024 && cells->cell_size != 2048 && cells->cell_size != 4096
		&& cells->cell_size != 8192 && cells->cell_size != 16384 && cells->cell_size != 32768 )
		return 1;
	for( a = 0; a < 3; ++a )
	{
		double v;
		if( !finite_double( world[a] ))
			return 1;
		v = floor((world[a] - (double)cells->grid_origin[a]) / (double)cells->cell_size );
		if( v < (double)INT32_MIN || v > (double)INT32_MAX )
			return 1;
		idx[a] = (int64_t)v;
	}
	{
		const int64_t bias = (int64_t)1 << 20;
		const int64_t x = idx[0] + bias;
		const int64_t y = idx[1] + bias;
		const int64_t z = idx[2] + bias;
		if( x < 0 || y < 0 || z < 0 || x >= ((int64_t)1 << 21)
			|| y >= ((int64_t)1 << 21) || z >= ((int64_t)1 << 21) )
			return 1;
		id = ((uint64_t)x << 42) | ((uint64_t)y << 21) | (uint64_t)z;
	}
	if( id != 0 && id != UINT64_MAX && meta_cell_exists( cells->cells, cells->cell_count, id ))
		*cell_id = id;
	return 1;
}

int PXWM_MetaCellVisible( const pxwm_meta_cells_t *cells, uint64_t from_cell, uint64_t to_cell )
{
	const pxwm_meta_vis_t *vis = NULL;
	const pxwm_meta_cell_t *target = NULL;
	uint32_t i, j;

	if( !cells )
		return 1;
	if( from_cell == 0 || to_cell == 0 || from_cell == to_cell )
		return 1;
	for( i = 0; i < cells->visibility_count; ++i )
	{
		if( cells->visibility[i].cell_id == from_cell )
		{
			vis = &cells->visibility[i];
			break;
		}
	}
	if( !vis )
		return 1;
	for( i = 0; i < cells->cell_count; ++i )
	{
		if( cells->cells[i].id == to_cell )
		{
			target = &cells->cells[i];
			break;
		}
	}
	if( !target )
		return 1;
	for( i = 0; i < vis->visible_count; ++i )
	{
		uint64_t id = vis->visible_cells[i];
		if( id == to_cell )
			return 1;
		for( j = 0; j < cells->cell_count; ++j )
		{
			if( cells->cells[j].id == id
				&& cells->cells[j].origin[0] == target->origin[0]
				&& cells->cells[j].origin[1] == target->origin[1] )
				return 1; /* VISI is horizontal; keep vertical layers of visible columns */
		}
	}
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
	for( i = 0; i < meta->submodel_count; ++i )
		free( meta->submodels ? meta->submodels[i].name : NULL );
	free( meta->submodels );
	free( meta->clip_planes );
	free( meta->clip_nodes );
	free( meta->clip_models );
	free( meta->face_textures );
	free( meta->faces );
	free( meta->face_vertices );
	memset( meta, 0, sizeof( *meta ));
}
