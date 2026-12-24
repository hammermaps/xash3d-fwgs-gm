/*
pxpak.c - PrimeXT extended PAK (PXPK) support for filesystem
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

/*
PXPK is a small extended Quake/GoldSrc package format used by PrimeXT-GM.

All fields are little-endian. Header (64 bytes):
  0   char[4]  "PXPK"
  4   uint16   version (1)
  6   uint16   header size (64)
  8   uint32   flags (0)
 12   uint32   entry count
 16   uint64   directory offset
 24   uint64   directory size
 32   uint32   CRC32 of directory bytes
 36   uint32   reserved (0)
 40   uint64   reserved (0)
 48   uint64   reserved (0)
 56   uint64   reserved (0)

Directory entry header (48 bytes) followed by name bytes (no NUL):
  0   uint32   flags (0)
  4   uint32   compression method (0 stored, 1 zlib, 2 LZ4)
  8   uint32   asset type hint (0 unknown .. 10 binary)
 12   uint32   CRC32 of uncompressed bytes
 16   uint64   data offset in file
 24   uint64   stored (compressed) size
 32   uint64   uncompressed size
 40   uint32   name length
 44   uint32   reserved (0)

Entries are stored in a single directory; compression method 1 uses a standard
zlib stream (RFC 1950), method 2 a PXLZ container (see lz4_container.h).
Unknown layout versions are rejected.
*/

#include "build.h"
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#if XASH_POSIX
#include <unistd.h>
#endif
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <limits.h>
#include <string.h>
#include "port.h"
#include "filesystem_internal.h"
#include "crclib.h"
#include "crtlib.h"
#include "common/com_strings.h"
#include "lz4_container.h"

#define PXPK_HEADER_SIZE 64
#define PXPK_ENTRY_HEADER_SIZE 48
#define PXPK_VERSION 1
#define PXPK_MAX_PATH_LENGTH 4096
#define PXPK_COMPRESSION_STORED 0
#define PXPK_COMPRESSION_ZLIB 1
#define PXPK_COMPRESSION_LZ4 2
#define PXPK_MAX_FILES 1048576
#define PXPK_MAX_ENTRY_SIZE UINT_MAX

typedef struct pxpak_entry_s
{
	char *name;
	uint32_t flags;
	uint32_t compression;
	uint32_t asset_type;
	uint32_t crc32;
	uint64_t offset;
	uint64_t compressed_size;
	uint64_t uncompressed_size;
} pxpak_entry_t;

struct pxpak_s
{
	file_t *handle;
	int numfiles;
	pxpak_entry_t *files;
};

enum
{
	PXPK_LOAD_OK = 0,
	PXPK_LOAD_COULDNT_OPEN,
	PXPK_LOAD_BAD_HEADER,
	PXPK_LOAD_BAD_FOLDERS,
	PXPK_LOAD_NO_FILES,
	PXPK_LOAD_CORRUPTED,
	PXPK_LOAD_UNSUPPORTED
};

static uint16_t PXPK_ReadU16( const byte *data )
{
	return (uint16_t)( data[0] | ( (uint16_t)data[1] << 8 ));
}

static uint32_t PXPK_ReadU32( const byte *data )
{
	return (uint32_t)data[0]
		| ( (uint32_t)data[1] << 8 )
		| ( (uint32_t)data[2] << 16 )
		| ( (uint32_t)data[3] << 24 );
}

static uint64_t PXPK_ReadU64( const byte *data )
{
	return (uint64_t)PXPK_ReadU32( data ) | ( (uint64_t)PXPK_ReadU32( data + 4 ) << 32 );
}

static qboolean PXPK_HasRange( uint64_t offset, uint64_t length, uint64_t total )
{
	return offset <= total && length <= total - offset;
}

static uint32_t PXPK_CRC32( const byte *data, size_t size )
{
	uint32_t crc = CRC32_INIT_VALUE;

	if( size > 0 )
		CRC32_ProcessBuffer( &crc, data, (int)size );

	return CRC32_Final( crc );
}

static int PXPK_Sort( const void *_a, const void *_b )
{
	const pxpak_entry_t *a = _a, *b = _b;

	return Q_stricmp( a->name, b->name );
}

static void PXPK_Free( pxpak_t *pak )
{
	if( !pak )
		return;

	if( pak->files )
	{
		for( int i = 0; i < pak->numfiles; i++ )
		{
			if( pak->files[i].name )
				Mem_Free( pak->files[i].name );
		}

		Mem_Free( pak->files );
	}

	if( pak->handle )
		FS_Close( pak->handle );

	Mem_Free( pak );
}

static pxpak_t *FS_LoadPxPak( const char *packfile, int *error )
{
	pxpak_t *pak = NULL;
	byte header[PXPK_HEADER_SIZE];
	byte *directory = NULL;
	fs_offset_t fileLength;
	uint64_t fileSize;
	uint16_t version, headerSize;
	uint32_t flags, entryCount, directoryCrc;
	uint64_t directoryOffset, directorySize;
	size_t cursor = 0;

	if( error )
		*error = PXPK_LOAD_OK;

	file_t *packhandle = FS_SysOpen( packfile, "rb" );
	if( !packhandle )
	{
		Con_Reportf( S_ERROR "%s: couldn't open %s: %s\n", __func__, packfile, strerror( errno ));
		if( error ) *error = PXPK_LOAD_COULDNT_OPEN;
		return NULL;
	}

	fileLength = FS_FileLength( packhandle );
	if( fileLength < PXPK_HEADER_SIZE )
	{
		Con_Reportf( S_ERROR "%s: %s is too small for a PXPK header\n", __func__, packfile );
		if( error ) *error = PXPK_LOAD_BAD_HEADER;
		FS_Close( packhandle );
		return NULL;
	}

	fileSize = (uint64_t)fileLength;

	if( FS_Seek( packhandle, 0, SEEK_SET ) == -1
		|| FS_Read( packhandle, header, sizeof( header )) != (fs_offset_t)sizeof( header )
		|| memcmp( header, "PXPK", 4 ) != 0 )
	{
		Con_Reportf( S_ERROR "%s: %s is not a PXPK archive\n", __func__, packfile );
		if( error ) *error = PXPK_LOAD_BAD_HEADER;
		FS_Close( packhandle );
		return NULL;
	}

	version = PXPK_ReadU16( header + 4 );
	headerSize = PXPK_ReadU16( header + 6 );
	flags = PXPK_ReadU32( header + 8 );
	entryCount = PXPK_ReadU32( header + 12 );
	directoryOffset = PXPK_ReadU64( header + 16 );
	directorySize = PXPK_ReadU64( header + 24 );
	directoryCrc = PXPK_ReadU32( header + 32 );

	if( version != PXPK_VERSION || headerSize != PXPK_HEADER_SIZE )
	{
		Con_Reportf( S_ERROR "%s: unsupported PXPK version %u/header size %u\n", __func__, version, headerSize );
		if( error ) *error = PXPK_LOAD_UNSUPPORTED;
		FS_Close( packhandle );
		return NULL;
	}

	if( flags != 0 || PXPK_ReadU32( header + 36 ) != 0
		|| PXPK_ReadU64( header + 40 ) != 0
		|| PXPK_ReadU64( header + 48 ) != 0
		|| PXPK_ReadU64( header + 56 ) != 0 )
	{
		Con_Reportf( S_ERROR "%s: %s has unsupported PXPK header flags or non-zero reserved fields\n", __func__, packfile );
		if( error ) *error = PXPK_LOAD_UNSUPPORTED;
		FS_Close( packhandle );
		return NULL;
	}

	if( entryCount > PXPK_MAX_FILES )
	{
		Con_Reportf( S_ERROR "%s: %s has too many files (%u)\n", __func__, packfile, entryCount );
		if( error ) *error = PXPK_LOAD_BAD_FOLDERS;
		FS_Close( packhandle );
		return NULL;
	}

	if( directoryOffset < PXPK_HEADER_SIZE || !PXPK_HasRange( directoryOffset, directorySize, fileSize )
		|| directorySize > (uint64_t)INT_MAX )
	{
		Con_Reportf( S_ERROR "%s: %s has an invalid PXPK directory range\n", __func__, packfile );
		if( error ) *error = PXPK_LOAD_BAD_FOLDERS;
		FS_Close( packhandle );
		return NULL;
	}

	if( directorySize > 0 )
	{
		directory = (byte *)Mem_Malloc( fs_mempool, (size_t)directorySize );
		if( !directory )
		{
			Con_Reportf( S_ERROR "%s: out of memory while reading %s\n", __func__, packfile );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			FS_Close( packhandle );
			return NULL;
		}

		if( FS_Seek( packhandle, (fs_offset_t)directoryOffset, SEEK_SET ) == -1
			|| FS_Read( packhandle, directory, (size_t)directorySize ) != (fs_offset_t)directorySize )
		{
			Con_Reportf( S_ERROR "%s: %s is an incomplete PXPK directory\n", __func__, packfile );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			Mem_Free( directory );
			FS_Close( packhandle );
			return NULL;
		}
	}

	if( PXPK_CRC32( directory, (size_t)directorySize ) != directoryCrc )
	{
		Con_Reportf( S_ERROR "%s: %s has a PXPK directory CRC mismatch\n", __func__, packfile );
		if( error ) *error = PXPK_LOAD_CORRUPTED;
		Mem_Free( directory );
		FS_Close( packhandle );
		return NULL;
	}

	if( entryCount == 0 )
	{
		if( error ) *error = PXPK_LOAD_NO_FILES;
		Mem_Free( directory );
		FS_Close( packhandle );
		return NULL;
	}

	pak = (pxpak_t *)Mem_Calloc( fs_mempool, sizeof( *pak ));
	if( !pak )
	{
		if( error ) *error = PXPK_LOAD_CORRUPTED;
		Mem_Free( directory );
		FS_Close( packhandle );
		return NULL;
	}

	pak->handle = packhandle;
	pak->numfiles = (int)entryCount;
	pak->files = (pxpak_entry_t *)Mem_Calloc( fs_mempool, sizeof( pxpak_entry_t ) * entryCount );
	if( !pak->files )
	{
		if( error ) *error = PXPK_LOAD_CORRUPTED;
		Mem_Free( directory );
		FS_Close( packhandle );
		Mem_Free( pak );
		return NULL;
	}

	for( uint32_t i = 0; i < entryCount; i++ )
	{
		pxpak_entry_t *entry = &pak->files[i];
		const byte *entryHeader;
		uint32_t nameLength, entryReserved, assetType;
		uint64_t dataOffset, compressedSize, uncompressedSize;
		const char *nameBytes;

		if( !PXPK_HasRange( cursor, PXPK_ENTRY_HEADER_SIZE, (size_t)directorySize ))
		{
			Con_Reportf( S_ERROR "%s: %s PXPK entry %u header is truncated\n", __func__, packfile, i );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			goto fail;
		}

		entryHeader = directory + cursor;
		entry->flags = PXPK_ReadU32( entryHeader + 0 );
		entry->compression = PXPK_ReadU32( entryHeader + 4 );
		assetType = PXPK_ReadU32( entryHeader + 8 );
		entry->crc32 = PXPK_ReadU32( entryHeader + 12 );
		dataOffset = PXPK_ReadU64( entryHeader + 16 );
		compressedSize = PXPK_ReadU64( entryHeader + 24 );
		uncompressedSize = PXPK_ReadU64( entryHeader + 32 );
		nameLength = PXPK_ReadU32( entryHeader + 40 );
		entryReserved = PXPK_ReadU32( entryHeader + 44 );
		cursor += PXPK_ENTRY_HEADER_SIZE;

		if( entry->flags != 0 || entryReserved != 0 || assetType > 10 )
		{
			Con_Reportf( S_ERROR "%s: %s PXPK entry %u has invalid reserved/type fields\n", __func__, packfile, i );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			goto fail;
		}

		if( entry->compression > PXPK_COMPRESSION_LZ4 )
		{
			Con_Reportf( S_ERROR "%s: %s PXPK entry %u uses unknown compression %u\n", __func__, packfile, i, entry->compression );
			if( error ) *error = PXPK_LOAD_UNSUPPORTED;
			goto fail;
		}

		if( nameLength == 0 || nameLength > PXPK_MAX_PATH_LENGTH || !PXPK_HasRange( cursor, nameLength, (size_t)directorySize ))
		{
			Con_Reportf( S_ERROR "%s: %s PXPK entry %u has an invalid/truncated path\n", __func__, packfile, i );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			goto fail;
		}

		nameBytes = (const char *)( directory + cursor );
		if( memchr( nameBytes, 0, nameLength ) != NULL )
		{
			Con_Reportf( S_ERROR "%s: %s PXPK entry %u path contains NUL\n", __func__, packfile, i );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			goto fail;
		}
		cursor += nameLength;

		entry->name = (char *)Mem_Malloc( fs_mempool, nameLength + 1 );
		if( !entry->name )
		{
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			goto fail;
		}
		memcpy( entry->name, nameBytes, nameLength );
		entry->name[nameLength] = 0;

		/* Normalize Windows separators and a leading "./" for engine lookups. */
		for( uint32_t j = 0; j < nameLength; j++ )
		{
			if( entry->name[j] == '\\' )
				entry->name[j] = '/';
		}
		while( entry->name[0] == '.' && entry->name[1] == '/' )
			memmove( entry->name, entry->name + 2, Q_strlen( entry->name + 2 ) + 1 );

		if( !entry->name[0] )
		{
			Con_Reportf( S_ERROR "%s: %s PXPK entry %u has an empty normalized path\n", __func__, packfile, i );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			goto fail;
		}

		if( !PXPK_HasRange( dataOffset, compressedSize, fileSize ) || dataOffset < PXPK_HEADER_SIZE )
		{
			Con_Reportf( S_ERROR "%s: %s PXPK entry '%s' data is outside the archive\n", __func__, packfile, entry->name );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			goto fail;
		}

		if( entry->compression == PXPK_COMPRESSION_STORED && compressedSize != uncompressedSize )
		{
			Con_Reportf( S_ERROR "%s: %s PXPK stored entry '%s' has mismatched sizes\n", __func__, packfile, entry->name );
			if( error ) *error = PXPK_LOAD_CORRUPTED;
			goto fail;
		}

		if( uncompressedSize > PXPK_MAX_ENTRY_SIZE || compressedSize > PXPK_MAX_ENTRY_SIZE )
		{
			Con_Reportf( S_ERROR "%s: %s PXPK entry '%s' is too large for the engine\n", __func__, packfile, entry->name );
			if( error ) *error = PXPK_LOAD_UNSUPPORTED;
			goto fail;
		}

		entry->asset_type = assetType;
		entry->offset = dataOffset;
		entry->compressed_size = compressedSize;
		entry->uncompressed_size = uncompressedSize;
	}

	if( cursor != (size_t)directorySize )
	{
		Con_Reportf( S_ERROR "%s: %s PXPK directory has trailing data\n", __func__, packfile );
		if( error ) *error = PXPK_LOAD_CORRUPTED;
		goto fail;
	}

	Mem_Free( directory );
	directory = NULL;

	qsort( pak->files, pak->numfiles, sizeof( pak->files[0] ), PXPK_Sort );

	if( error ) *error = PXPK_LOAD_OK;
	return pak;

fail:
	Mem_Free( directory );
	PXPK_Free( pak );
	return NULL;
}

static file_t *FS_OpenFile_PXPAK( searchpath_t *search, const char *filename, const char *mode, int pack_ind )
{
	pxpak_entry_t *pfile = &search->pxpak->files[pack_ind];
	const qboolean lz4 = ( pfile->compression == PXPK_COMPRESSION_LZ4 );
	file_t *f = FS_OpenHandle( search, search->pxpak->handle->handle,
		(fs_offset_t)pfile->offset, (fs_offset_t)( lz4 ? pfile->compressed_size : pfile->uncompressed_size ));

	if( !f )
		return NULL;

	if( lz4 )
	{
		f = FS_OpenLz4( f, filename );

		if( f && ( !f->lz4 || (uint64_t)f->real_length != pfile->uncompressed_size ))
		{
			Con_Reportf( S_ERROR "%s: %s: LZ4 data doesn't match the directory\n", __func__, filename );
			FS_Close( f );
			return NULL;
		}

		return f;
	}

	if( pfile->compression == PXPK_COMPRESSION_ZLIB )
	{
		ztoolkit_t *ztk;

		SetBits( f->flags, FILE_DEFLATED );
		ztk = (ztoolkit_t *)Mem_Calloc( fs_mempool, sizeof( *ztk ));
		if( !ztk )
		{
			FS_Close( f );
			return NULL;
		}

		ztk->comp_length = (size_t)pfile->compressed_size;
		ztk->zstream.next_in = ztk->input;
		ztk->zstream.avail_in = 0;

		if( inflateInit2( &ztk->zstream, MAX_WBITS ) != Z_OK )
		{
			Con_Printf( "%s: inflate init error (file: %s)\n", __func__, filename );
			FS_Close( f );
			Mem_Free( ztk );
			return NULL;
		}

		ztk->zstream.next_out = f->buff;
		ztk->zstream.avail_out = sizeof( f->buff );
		f->ztk = ztk;
	}
	else if( pfile->compression != PXPK_COMPRESSION_STORED )
	{
		Con_Reportf( S_ERROR "%s: %s: file compressed with unknown algorithm.\n", __func__, filename );
		FS_Close( f );
		return NULL;
	}

	return f;
}

static byte *FS_LoadPxPakFile( searchpath_t *search, const char *path, int pack_ind,
	fs_offset_t *sizeptr, void *( *pfnAlloc )( size_t ), void ( *pfnFree )( void * ))
{
	pxpak_entry_t *file = &search->pxpak->files[pack_ind];
	byte *decompressed = NULL;
	byte *compressed = NULL;
	size_t uncompressedSize = (size_t)file->uncompressed_size;
	size_t compressedSize = (size_t)file->compressed_size;

	if( sizeptr ) *sizeptr = 0;

	if( file->compression == PXPK_COMPRESSION_LZ4 )
	{
		fs_offset_t unpackedSize = 0;

		compressed = (byte *)Mem_Malloc( fs_mempool, compressedSize + 1 );

		if( FS_Seek( search->pxpak->handle, (fs_offset_t)file->offset, SEEK_SET ) != -1
			&& FS_Read( search->pxpak->handle, compressed, compressedSize ) == (fs_offset_t)compressedSize )
			decompressed = FS_UnpackLz4( compressed, (fs_offset_t)compressedSize, path, &unpackedSize, pfnAlloc, pfnFree );
		Mem_Free( compressed );

		if( !decompressed )
			return NULL;

		if( (uint64_t)unpackedSize != file->uncompressed_size )
		{
			Con_Reportf( S_ERROR "%s: %s size doesn't match\n", __func__, path );
			pfnFree( decompressed );
			return NULL;
		}

		goto check;
	}

	decompressed = (byte *)pfnAlloc( uncompressedSize + 1 );
	if( !decompressed )
	{
		Con_Reportf( S_ERROR "%s: can't alloc %zu bytes for %s\n", __func__, uncompressedSize + 1, path );
		return NULL;
	}
	decompressed[uncompressedSize] = 0;

	if( FS_Seek( search->pxpak->handle, (fs_offset_t)file->offset, SEEK_SET ) == -1 )
	{
		pfnFree( decompressed );
		return NULL;
	}

	if( file->compression == PXPK_COMPRESSION_STORED )
	{
		if( FS_Read( search->pxpak->handle, decompressed, uncompressedSize ) != (fs_offset_t)uncompressedSize )
		{
			Con_Reportf( S_ERROR "%s: %s size doesn't match\n", __func__, path );
			pfnFree( decompressed );
			return NULL;
		}
	}
	else if( file->compression == PXPK_COMPRESSION_ZLIB )
	{
		z_stream stream;
		int result;

		compressed = (byte *)Mem_Malloc( fs_mempool, compressedSize + 1 );
		if( !compressed )
		{
			pfnFree( decompressed );
			return NULL;
		}

		if( FS_Read( search->pxpak->handle, compressed, compressedSize ) != (fs_offset_t)compressedSize )
		{
			Con_Reportf( S_ERROR "%s: %s compressed size doesn't match\n", __func__, path );
			Mem_Free( compressed );
			pfnFree( decompressed );
			return NULL;
		}

		memset( &stream, 0, sizeof( stream ));
		stream.next_in = compressed;
		stream.avail_in = (uInt)compressedSize;
		stream.next_out = decompressed;
		stream.avail_out = (uInt)uncompressedSize;

		if( inflateInit2( &stream, MAX_WBITS ) != Z_OK )
		{
			Con_Printf( S_ERROR "%s: inflateInit2 failed for %s\n", __func__, path );
			Mem_Free( compressed );
			pfnFree( decompressed );
			return NULL;
		}

		do
		{
			result = inflate( &stream, Z_NO_FLUSH );
		} while( result == Z_OK && stream.avail_out > 0 && stream.avail_in > 0 );

		inflateEnd( &stream );
		Mem_Free( compressed );

		if( result != Z_STREAM_END || (size_t)stream.total_out != uncompressedSize )
		{
			Con_Reportf( S_ERROR "%s: %s zlib decompression failed (result %d, %lu/%zu)\n",
				__func__, path, result, (unsigned long)stream.total_out, uncompressedSize );
			pfnFree( decompressed );
			return NULL;
		}
	}
	else
	{
		pfnFree( decompressed );
		return NULL;
	}

check:
	if( PXPK_CRC32( decompressed, uncompressedSize ) != file->crc32 )
	{
		Con_Reportf( S_ERROR "%s: %s CRC32 mismatch\n", __func__, path );
		pfnFree( decompressed );
		return NULL;
	}

	if( sizeptr ) *sizeptr = (fs_offset_t)uncompressedSize;
	return decompressed;
}

static int FS_FindFile_PXPAK( searchpath_t *search, const char *path, char *fixedname, size_t len )
{
	int left = 0;
	int right = search->pxpak->numfiles - 1;

	while( left <= right )
	{
		int middle = ( left + right ) / 2;
		int diff = Q_stricmp( search->pxpak->files[middle].name, path );

		if( !diff )
		{
			if( fixedname )
				Q_strncpy( fixedname, search->pxpak->files[middle].name, len );
			return middle;
		}

		if( diff > 0 )
			right = middle - 1;
		else left = middle + 1;
	}

	return -1;
}

static void FS_Search_PXPAK( searchpath_t *search, stringlist_t *list, const char *pattern, int caseinsensitive )
{
	string temp;

	for( int i = 0; i < search->pxpak->numfiles; i++ )
	{
		Q_strncpy( temp, search->pxpak->files[i].name, sizeof( temp ));
		while( temp[0] )
		{
			const char *slash, *backslash, *colon, *separator;

			if( matchpattern( temp, pattern, true ))
			{
				int j;

				for( j = 0; j < list->numstrings; j++ )
				{
					if( !Q_strcmp( list->strings[j], temp ))
						break;
				}

				if( j == list->numstrings )
					stringlistappend( list, temp );
			}

			slash = Q_strrchr( temp, '/' );
			backslash = Q_strrchr( temp, '\\' );
			colon = Q_strrchr( temp, ':' );
			separator = temp;
			if( separator < slash )
				separator = slash;
			if( separator < backslash )
				separator = backslash;
			if( separator < colon )
				separator = colon;
			*((char *)separator) = 0;
		}
	}
}

static int FS_FileTime_PXPAK( searchpath_t *search, const char *filename )
{
	return search->pxpak->handle->filetime;
}

static void FS_PrintInfo_PXPAK( searchpath_t *search, char *dst, size_t size )
{
	if( search->pxpak->handle->searchpath )
		Q_snprintf( dst, size, "%s (%i files, PXPK)" S_CYAN " from %s" S_DEFAULT,
			search->filename, search->pxpak->numfiles, search->pxpak->handle->searchpath->filename );
	else
		Q_snprintf( dst, size, "%s (%i files, PXPK)", search->filename, search->pxpak->numfiles );
}

static void FS_Close_PXPAK( searchpath_t *search )
{
	if( search->pxpak )
	{
		for( int i = 0; i < search->pxpak->numfiles; i++ )
		{
			if( search->pxpak->files[i].name )
				Mem_Free( search->pxpak->files[i].name );
		}
		if( search->pxpak->files )
			Mem_Free( search->pxpak->files );
		if( search->pxpak->handle )
			FS_Close( search->pxpak->handle );
		Mem_Free( search->pxpak );
	}
}

searchpath_t *FS_AddPxPak_Fullpath( const char *pakfile, int flags )
{
	searchpath_t *search;
	int errorcode = PXPK_LOAD_COULDNT_OPEN;
	pxpak_t *pak = FS_LoadPxPak( pakfile, &errorcode );

	if( !pak )
	{
		if( errorcode != PXPK_LOAD_NO_FILES )
			Con_Reportf( S_ERROR "%s: unable to load PXPK archive \"%s\"\n", __func__, pakfile );
		return NULL;
	}

	search = (searchpath_t *)Mem_Calloc( fs_mempool, sizeof( searchpath_t ));
	Q_strncpy( search->filename, pakfile, sizeof( search->filename ));
	search->pxpak = pak;
	search->type = SEARCHPATH_PXPAK;
	search->flags = flags;

	search->pfnPrintInfo = FS_PrintInfo_PXPAK;
	search->pfnClose = FS_Close_PXPAK;
	search->pfnOpenFile = FS_OpenFile_PXPAK;
	search->pfnFileTime = FS_FileTime_PXPAK;
	search->pfnFindFile = FS_FindFile_PXPAK;
	search->pfnSearch = FS_Search_PXPAK;
	search->pfnLoadFile = FS_LoadPxPakFile;

	Con_Reportf( "Adding PXPK: %s (%i files)\n", pakfile, pak->numfiles );
	return search;
}
