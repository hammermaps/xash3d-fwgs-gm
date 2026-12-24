/*
lz4_container.h - PXLZ block container and LZ4 block decoder
Copyright (C) 2026 PrimeXT contributors
SPDX-License-Identifier: GPL-3.0-or-later
*/
#ifndef LZ4_CONTAINER_H
#define LZ4_CONTAINER_H

/*
PXLZ wraps one file in LZ4 blocks. It is used for compressed .bsp maps and for
entries of .pxpak archives with compression method 2.

All fields are little-endian. Header (32 bytes):
  0   char[4]  "PXLZ"
  4   uint16   version (1)
  6   uint16   header size (32)
  8   uint32   block size, uncompressed bytes of every block but the last
 12   uint32   block count
 16   uint64   uncompressed size
 24   uint32   CRC32 of the uncompressed bytes
 28   uint32   CRC32 of the size table

The header is followed by the size table, one uint32 with the stored size per
block, and by the blocks without gaps. Every block is a raw LZ4 block that does
not refer to other blocks; a block whose stored size equals its uncompressed
size is not compressed.
*/

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define PXLZ_IDENT           "PXLZ"
#define PXLZ_VERSION         1
#define PXLZ_HEADER_SIZE     32
#define PXLZ_BLOCK_SIZE      ( 256u * 1024u )       // written by the tools
#define PXLZ_MIN_BLOCK_SIZE  ( 4u * 1024u )
#define PXLZ_MAX_BLOCK_SIZE  ( 16u * 1024u * 1024u )
#define PXLZ_MAX_FILE_SIZE   0x7FFFFFFFu            // the readers use 32-bit sizes

typedef struct pxlz_header_s
{
	uint32_t block_size;
	uint32_t block_count;
	uint32_t size;        // uncompressed
	uint32_t crc32;       // of the uncompressed bytes
	uint32_t table_crc32;
} pxlz_header_t;

static inline uint32_t PXLZ_Read32( const unsigned char *p )
{
	return (uint32_t)p[0] | ( (uint32_t)p[1] << 8 ) | ( (uint32_t)p[2] << 16 ) | ( (uint32_t)p[3] << 24 );
}

static inline int PXLZ_IsContainer( const void *data, size_t size )
{
	return size >= 4 && memcmp( data, PXLZ_IDENT, 4 ) == 0;
}

// returns 0 for a damaged or unsupported header
static inline int PXLZ_ParseHeader( const unsigned char *data, size_t size, pxlz_header_t *out )
{
	uint32_t blocks;

	if( size < PXLZ_HEADER_SIZE || !PXLZ_IsContainer( data, size ))
		return 0;
	if( PXLZ_Read32( data + 4 ) != ( PXLZ_VERSION | ( (uint32_t)PXLZ_HEADER_SIZE << 16 )))
		return 0;

	out->block_size = PXLZ_Read32( data + 8 );
	out->block_count = PXLZ_Read32( data + 12 );
	out->size = PXLZ_Read32( data + 16 );
	out->crc32 = PXLZ_Read32( data + 24 );
	out->table_crc32 = PXLZ_Read32( data + 28 );

	if( PXLZ_Read32( data + 20 ) != 0 || out->size > PXLZ_MAX_FILE_SIZE )
		return 0;
	if( out->block_size < PXLZ_MIN_BLOCK_SIZE || out->block_size > PXLZ_MAX_BLOCK_SIZE )
		return 0;

	blocks = out->size / out->block_size + ( out->size % out->block_size != 0 );
	return blocks == out->block_count;
}

static inline uint32_t PXLZ_BlockLength( const pxlz_header_t *hdr, uint32_t block )
{
	const uint32_t start = block * hdr->block_size;
	return hdr->size - start < hdr->block_size ? hdr->size - start : hdr->block_size;
}

// Decodes one raw LZ4 block, returns 1 if exactly dst_size bytes were written.
static inline int LZ4_BlockDecode( const unsigned char *src, size_t src_size, unsigned char *dst, size_t dst_size )
{
	size_t sp = 0, dp = 0;

	if( dst_size == 0 )
		return src_size == 0;

	while( sp < src_size )
	{
		const unsigned token = src[sp++];
		size_t literal_len = token >> 4, match_len = token & 15, offset;
		unsigned char b;

		if( literal_len == 15 )
		{
			do
			{
				if( sp >= src_size ) return 0;
				b = src[sp++];
				literal_len += b;
			} while( b == 255 );
		}

		if( literal_len > src_size - sp || literal_len > dst_size - dp )
			return 0;

		memcpy( dst + dp, src + sp, literal_len );
		sp += literal_len;
		dp += literal_len;

		if( sp == src_size )
			break; // the last sequence has no match
		if( src_size - sp < 2 )
			return 0;

		offset = (size_t)src[sp] | ( (size_t)src[sp + 1] << 8 );
		sp += 2;
		if( offset == 0 || offset > dp )
			return 0;

		if( match_len == 15 )
		{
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

		// An overlapping match repeats the last offset bytes, the copied part
		// doubles until it covers the whole match.
		while( match_len > 0 )
		{
			const size_t n = match_len < offset ? match_len : offset;

			memcpy( dst + dp, dst + dp - offset, n );
			dp += n;
			match_len -= n;
			offset += n;
		}
	}

	return dp == dst_size;
}

#endif // LZ4_CONTAINER_H
