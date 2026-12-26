/*
lz4file.c - reads packed maps and LZ4 entries of PXPK archives
Copyright (C) 2026 PrimeXT contributors
SPDX-License-Identifier: GPL-3.0-or-later
*/
#include "filesystem_test_common.h"
#include "crclib.h"
#include "lz4_container.h"

#define TEST_BLOCK  5000
#define TEST_BLOCKS 9
#define TEST_SIZE   ( TEST_BLOCK * TEST_BLOCKS - 1234 )

static byte plain[TEST_SIZE];
static byte packed[TEST_SIZE + 4096];
static byte archive[TEST_SIZE * 2 + 8192];

static void Write16( byte *out, uint32_t v )
{
	out[0] = v & 0xFF;
	out[1] = ( v >> 8 ) & 0xFF;
}

static void Write32( byte *out, uint32_t v )
{
	Write16( out, v );
	Write16( out + 2, v >> 16 );
}

static uint32_t Checksum( const void *data, size_t size )
{
	uint32_t crc;

	CRC32_Init( &crc );
	CRC32_ProcessBuffer( &crc, data, size );
	return CRC32_Final( crc );
}

static size_t WriteLength( byte *out, size_t length )
{
	size_t n = 0;

	for( length -= 15; length >= 255; length -= 255 )
		out[n++] = 255;
	out[n++] = (byte)length;
	return n;
}

// 20 random bytes, a match that overlaps itself and 5 literals at the end
static size_t EncodeBlock( byte *out, byte *data, size_t length )
{
	const size_t match = length - 25, offset = 7;
	size_t n = 0;

	for( size_t i = 0; i < length; i++ )
		data[i] = ( i < 20 || i >= length - 5 ) ? rand() & 0xFF : data[i - offset];

	out[n++] = 0xFF;
	n += WriteLength( out + n, 20 );
	memcpy( out + n, data, 20 );
	n += 20;
	Write16( out + n, offset );
	n += 2;
	n += WriteLength( out + n, match - 4 );
	out[n++] = 5 << 4;
	memcpy( out + n, data + length - 5, 5 );
	return n + 5;
}

static size_t MakeContainer( void )
{
	size_t pos = PXLZ_HEADER_SIZE + TEST_BLOCKS * 4;

	memset( packed, 0, sizeof( packed ));

	for( int i = 0; i < TEST_BLOCKS; i++ )
	{
		byte *data = plain + i * TEST_BLOCK;
		const size_t length = Q_min( TEST_BLOCK, TEST_SIZE - i * TEST_BLOCK );
		size_t stored = length;

		if( i % 3 == 1 ) // not compressible
		{
			for( size_t j = 0; j < length; j++ )
				data[j] = rand() & 0xFF;
			memcpy( packed + pos, data, length );
		}
		else stored = EncodeBlock( packed + pos, data, length );

		Write32( packed + PXLZ_HEADER_SIZE + i * 4, stored );
		pos += stored;
	}

	memcpy( packed, PXLZ_IDENT, 4 );
	Write16( packed + 4, PXLZ_VERSION );
	Write16( packed + 6, PXLZ_HEADER_SIZE );
	Write32( packed + 8, TEST_BLOCK );
	Write32( packed + 12, TEST_BLOCKS );
	Write32( packed + 16, TEST_SIZE );
	Write32( packed + 24, Checksum( plain, TEST_SIZE ));
	Write32( packed + 28, Checksum( packed + PXLZ_HEADER_SIZE, TEST_BLOCKS * 4 ));
	return pos;
}

static qboolean WriteSysFile( const char *path, const void *data, size_t size )
{
	FILE *f = fopen( path, "wb" );
	qboolean ok;

	if( !f ) return false;
	ok = fwrite( data, 1, size, f ) == size;
	return fclose( f ) == 0 && ok;
}

static qboolean WriteArchive( const char *path, size_t size, const char **names, int count )
{
	const size_t dir = 64 + size;
	size_t pos = dir;

	memset( archive, 0, sizeof( archive ));
	memcpy( archive + 64, packed, size );

	for( int i = 0; i < count; i++ )
	{
		byte *entry = archive + pos;

		Write32( entry + 4, 2 );
		Write32( entry + 12, Checksum( plain, TEST_SIZE ));
		Write32( entry + 16, 64 );
		Write32( entry + 24, size );
		Write32( entry + 32, TEST_SIZE );
		Write32( entry + 40, strlen( names[i] ));
		memcpy( entry + 48, names[i], strlen( names[i] ));
		pos += 48 + strlen( names[i] );
	}

	memcpy( archive, "PXPK", 4 );
	Write16( archive + 4, 1 );
	Write16( archive + 6, 64 );
	Write32( archive + 12, count );
	Write32( archive + 16, dir );
	Write32( archive + 24, pos - dir );
	Write32( archive + 32, Checksum( archive + dir, pos - dir ));
	return WriteSysFile( path, archive, pos );
}

static qboolean TestFile( const char *path )
{
	static byte buffer[TEST_SIZE + 16];
	fs_offset_t length = 0;
	file_t *f;
	byte *data = g_fs.LoadFile( path, &length, false );
	dword crc = 0;

	if( !data || length != TEST_SIZE || memcmp( data, plain, TEST_SIZE ) || data[TEST_SIZE] != 0 )
	{
		printf( "%s: LoadFile fail\n", path );
		return false;
	}
	free( data );

	if( g_fs.FileSize( path, false ) != TEST_SIZE || !g_fs.CRC32_File( &crc, path ))
	{
		printf( "%s: FileSize or CRC32_File fail\n", path );
		return false;
	}

	if( CRC32_Final( crc ) != Checksum( plain, TEST_SIZE ))
	{
		printf( "%s: CRC32_File reads other data\n", path );
		return false;
	}

	f = g_fs.Open( path, "rb", false );
	if( !f || g_fs.FileLength( f ) != TEST_SIZE )
	{
		printf( "%s: Open fail\n", path );
		return false;
	}

	for( int i = 0; i < 20000; i++ )
	{
		const int pos = rand() % ( TEST_SIZE + 1 );
		const int size = 1 + rand() % (( i & 1 ) ? 64 : 3 * TEST_BLOCK );
		const int expected = Q_min( size, TEST_SIZE - pos );

		if( g_fs.Seek( f, pos, SEEK_SET ) == -1 || g_fs.Tell( f ) != pos
			|| g_fs.Read( f, buffer, size ) != expected || memcmp( buffer, plain + pos, expected )
			|| g_fs.Tell( f ) != pos + expected || g_fs.Eof( f ) != ( pos + expected == TEST_SIZE ))
		{
			printf( "%s: read of %d bytes at %d fail\n", path, size, pos );
			return false;
		}
	}

	if( g_fs.Seek( f, TEST_SIZE + 1, SEEK_SET ) != -1 || g_fs.Seek( f, -1, SEEK_END ) == -1
		|| g_fs.Getc( f ) != (char)plain[TEST_SIZE - 1] || g_fs.Getc( f ) != EOF )
	{
		printf( "%s: end of file fail\n", path );
		return false;
	}

	g_fs.Close( f );
	return true;
}

// Damaged files must be refused or give an error, never crash. Data errors
// inside of literals are not found, the engine does not check the CRC of maps.
static qboolean TestDamage( size_t size )
{
	const size_t table = PXLZ_HEADER_SIZE + TEST_BLOCKS * 4;
	static byte copy[sizeof( packed )];

	memcpy( copy, packed, size );

	for( int i = 0; i < 3000; i++ )
	{
		const size_t pos = ( i < (int)table ) ? i : rand() % size;
		const size_t length = ( i % 10 == 9 ) ? rand() % size : size;
		fs_offset_t loaded = 0;
		byte *data;
		file_t *f;

		copy[pos] ^= 1 + rand() % 255;
		if( !WriteSysFile( "damaged.bsp", copy, length ))
			return false;
		copy[pos] = packed[pos];

		data = g_fs.LoadFile( "damaged.bsp", &loaded, false );

		// the first bytes decide if it's a container, the CRC of the data is not checked
		if( data && (( pos >= 4 && pos < 24 ) || ( pos >= 28 && pos < table ) || ( length < size && length > 4 && pos >= 4 )))
		{
			printf( "damage at %d of %d bytes was not noticed\n", (int)pos, (int)length );
			return false;
		}
		free( data );

		f = g_fs.Open( "damaged.bsp", "rb", false );
		if( f )
		{
			static byte buffer[TEST_SIZE];
			g_fs.Read( f, buffer, sizeof( buffer ));
			g_fs.Close( f );
		}
	}

	return true;
}

int main( void )
{
	const char *names[] = { "maps/inside.bsp", "sound/inside.dat" };
	const char *leftovers[] = { "packed.bsp", "PACKED2.BSP", "packed.dat", "damaged.bsp", "test_lz4.pxpak" };
	fs_offset_t length = 0;
	qboolean ok;
	size_t size;
	byte *data;

	if( !LoadFilesystem() )
		return EXIT_FAILURE;

	srand( 1 );
	size = MakeContainer();

	ok = WriteSysFile( "packed.bsp", packed, size ) && WriteSysFile( "PACKED2.BSP", packed, size )
		&& WriteSysFile( "packed.dat", packed, size ) && WriteArchive( "test_lz4.pxpak", size, names, 2 );

	g_fs.AddGameDirectory( "./", FS_GAMEDIR_PATH );

	ok = ok && TestFile( "packed.bsp" ) && TestFile( "packed2.bsp" ) && TestFile( names[0] ) && TestFile( names[1] );

	if( ok )
	{
		// only maps are unpacked on the fly
		data = g_fs.LoadFile( "packed.dat", &length, false );
		ok = data && length == (fs_offset_t)size && !memcmp( data, packed, size );
		if( !ok ) printf( "a file that is no map was changed\n" );
		free( data );
	}

	ok = ok && TestDamage( size );

	for( size_t i = 0; i < sizeof( leftovers ) / sizeof( leftovers[0] ); i++ )
		remove( leftovers[i] );

	printf( ok ? "success\n" : "FAILED\n" );
	return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
