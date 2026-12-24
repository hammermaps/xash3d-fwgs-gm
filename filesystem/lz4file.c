/*
lz4file.c - reading of PXLZ containers (compressed maps and PXPK entries)
Copyright (C) 2026 PrimeXT contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "build.h"
#include <stdint.h>
#include <string.h>
#include "port.h"
#include "filesystem_internal.h"
#include "crclib.h"
#include "crtlib.h"
#include "common/com_strings.h"
#include "lz4_container.h"

struct lz4toolkit_s
{
	file_t        *packed;  // the container, owned
	pxlz_header_t hdr;
	uint32_t      *offsets; // block_count + 1 positions in the container
	uint32_t      cached;   // block held in "block", block_count if none
	byte          *block;
	byte          *input;
};

// Turns the size table into file positions. "offsets" has block_count + 1 items.
static qboolean FS_Lz4BlockOffsets( const pxlz_header_t *hdr, const byte *table, uint64_t filesize, uint32_t *offsets )
{
	uint64_t pos = PXLZ_HEADER_SIZE + (uint64_t)hdr->block_count * 4;
	uint32_t crc;

	CRC32_Init( &crc );
	CRC32_ProcessBuffer( &crc, table, hdr->block_count * 4 );
	if( CRC32_Final( crc ) != hdr->table_crc32 )
		return false;

	for( uint32_t i = 0; i < hdr->block_count; i++ )
	{
		const uint32_t stored = PXLZ_Read32( table + i * 4 );

		if( stored == 0 || stored > PXLZ_BlockLength( hdr, i ))
			return false;

		offsets[i] = (uint32_t)pos;
		pos += stored;
		if( pos > filesize )
			return false;
	}

	offsets[hdr->block_count] = (uint32_t)pos;
	return pos == filesize;
}

static qboolean FS_Lz4DecodeBlock( const byte *in, uint32_t stored, byte *out, uint32_t length )
{
	if( stored == length )
	{
		memcpy( out, in, length );
		return true;
	}

	return LZ4_BlockDecode( in, stored, out, length );
}

void FS_FreeLz4( lz4toolkit_t *lz4 )
{
	if( lz4->packed ) FS_Close( lz4->packed );
	if( lz4->offsets ) Mem_Free( lz4->offsets );
	if( lz4->block ) Mem_Free( lz4->block );
	if( lz4->input ) Mem_Free( lz4->input );
	Mem_Free( lz4 );
}

/*
====================
FS_OpenLz4

Takes over an opened file. Returns a file that reads the unpacked contents, the
file itself if it is not a container and NULL if the container is damaged.
====================
*/
file_t *FS_OpenLz4( file_t *packed, const char *name )
{
	byte header[PXLZ_HEADER_SIZE];
	pxlz_header_t hdr;

	if( !packed )
		return NULL;

	const fs_offset_t length = FS_FileLength( packed );

	if( length < PXLZ_HEADER_SIZE )
		return packed;

	if( FS_Read( packed, header, sizeof( header )) != (fs_offset_t)sizeof( header ) || !PXLZ_IsContainer( header, sizeof( header )))
	{
		FS_Seek( packed, 0, SEEK_SET );
		return packed;
	}

	const qboolean valid = PXLZ_ParseHeader( header, sizeof( header ), &hdr )
		&& (uint64_t)length <= PXLZ_MAX_FILE_SIZE
		&& hdr.block_count <= ( (uint64_t)length - PXLZ_HEADER_SIZE ) / 4;

	if( !valid )
	{
		Con_Printf( S_ERROR "%s: %s has a damaged or unsupported LZ4 header\n", __func__, name );
		FS_Close( packed );
		return NULL;
	}

	const size_t tablesize = hdr.block_count * 4;
	byte *table = (byte *)Mem_Malloc( fs_mempool, tablesize + 1 );
	lz4toolkit_t *lz4 = (lz4toolkit_t *)Mem_Calloc( fs_mempool, sizeof( *lz4 ));

	lz4->packed = packed;
	lz4->hdr = hdr;
	lz4->cached = hdr.block_count;
	lz4->offsets = (uint32_t *)Mem_Malloc( fs_mempool, ( hdr.block_count + 1 ) * sizeof( uint32_t ));

	const qboolean loaded = ( tablesize == 0 || FS_Read( packed, table, tablesize ) == (fs_offset_t)tablesize )
		&& FS_Lz4BlockOffsets( &hdr, table, length, lz4->offsets );

	Mem_Free( table );

	if( !loaded )
	{
		Con_Printf( S_ERROR "%s: %s has a damaged LZ4 block table\n", __func__, name );
		FS_FreeLz4( lz4 );
		return NULL;
	}

	file_t *file = (file_t *)Mem_Calloc( fs_mempool, sizeof( *file ));
	file->handle = -1;
	file->ungetc = EOF;
	file->filetime = packed->filetime;
	file->searchpath = packed->searchpath;
	file->real_length = hdr.size;
	file->lz4 = lz4;

	return file;
}

static qboolean FS_Lz4ReadBlock( lz4toolkit_t *lz4, uint32_t index, byte *out )
{
	const uint32_t length = PXLZ_BlockLength( &lz4->hdr, index );
	const uint32_t stored = lz4->offsets[index + 1] - lz4->offsets[index];
	byte *in = out;

	if( FS_Seek( lz4->packed, lz4->offsets[index], SEEK_SET ) == -1 )
		return false;

	if( stored != length )
	{
		if( !lz4->input )
			lz4->input = (byte *)Mem_Malloc( fs_mempool, lz4->hdr.block_size );
		in = lz4->input;
	}

	if( FS_Read( lz4->packed, in, stored ) != (fs_offset_t)stored )
		return false;

	return in == out || LZ4_BlockDecode( in, stored, out, length );
}

/*
====================
FS_ReadLz4

Reads from file->position on and moves it
====================
*/
fs_offset_t FS_ReadLz4( file_t *file, byte *buffer, size_t size )
{
	lz4toolkit_t *lz4 = file->lz4;
	fs_offset_t done = 0;

	if( size > (size_t)( file->real_length - file->position ))
		size = file->real_length - file->position;

	while( size > 0 )
	{
		const uint32_t index = file->position / lz4->hdr.block_size;
		const uint32_t start = file->position % lz4->hdr.block_size;
		const uint32_t length = PXLZ_BlockLength( &lz4->hdr, index );
		size_t count = length - start;

		if( index != lz4->cached && start == 0 && size >= length )
		{
			// the caller wants the whole block
			if( !FS_Lz4ReadBlock( lz4, index, buffer + done ))
				goto damaged;
		}
		else
		{
			if( index != lz4->cached )
			{
				if( !lz4->block )
					lz4->block = (byte *)Mem_Malloc( fs_mempool, lz4->hdr.block_size );

				lz4->cached = lz4->hdr.block_count;
				if( !FS_Lz4ReadBlock( lz4, index, lz4->block ))
					goto damaged;
				lz4->cached = index;
			}

			if( count > size )
				count = size;
			memcpy( buffer + done, lz4->block + start, count );
		}

		file->position += count;
		done += count;
		size -= count;
	}

	return done;

damaged:
	Con_Printf( S_ERROR "%s: damaged LZ4 block\n", __func__ );
	return done;
}

/*
====================
FS_UnpackLz4

Unpacks a container that was loaded into memory, returns NULL if it is damaged
====================
*/
byte *FS_UnpackLz4( const byte *data, fs_offset_t size, const char *name, fs_offset_t *sizeptr, void *( *pfnAlloc )( size_t ), void ( *pfnFree )( void * ))
{
	pxlz_header_t hdr;
	uint32_t *offsets = NULL;
	byte *out = NULL;
	qboolean valid = false;

	if( PXLZ_ParseHeader( data, size, &hdr )
		&& (uint64_t)size <= PXLZ_MAX_FILE_SIZE
		&& hdr.block_count <= ( (uint64_t)size - PXLZ_HEADER_SIZE ) / 4 )
	{
		offsets = (uint32_t *)Mem_Malloc( fs_mempool, ( hdr.block_count + 1 ) * sizeof( uint32_t ));
		valid = FS_Lz4BlockOffsets( &hdr, data + PXLZ_HEADER_SIZE, size, offsets );
	}

	if( valid )
	{
		out = (byte *)pfnAlloc( (size_t)hdr.size + 1 );
		if( !out )
			valid = false;
	}

	for( uint32_t i = 0; valid && i < hdr.block_count; i++ )
	{
		valid = FS_Lz4DecodeBlock( data + offsets[i], offsets[i + 1] - offsets[i],
			out + (size_t)i * hdr.block_size, PXLZ_BlockLength( &hdr, i ));
	}

	if( offsets ) Mem_Free( offsets );

	if( !valid )
	{
		Con_Printf( S_ERROR "%s: can't unpack %s, the LZ4 data is damaged\n", __func__, name );
		if( out ) pfnFree( out );
		return NULL;
	}

	out[hdr.size] = '\0';
	if( sizeptr ) *sizeptr = hdr.size;

	return out;
}
