/*
snd_flac.c - loading and streaming of FLAC audio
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

#include "soundlib.h"
#include "ogg_filestream.h"

#define DR_FLAC_IMPLEMENTATION
#define DR_FLAC_NO_STDIO
#define DR_FLAC_NO_OGG
#define DR_FLAC_NO_WCHAR
#define DRFLAC_API static
#define DRFLAC_PRIVATE static
#if defined( __GNUC__ ) || defined( __clang__ )
	#pragma GCC diagnostic push
	#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#include "../../../3rdparty/dr_flac/dr_flac.h"
#if defined( __GNUC__ ) || defined( __clang__ )
	#pragma GCC diagnostic pop
#endif

typedef struct flac_ctx_s
{
	file_t	*file;
	drflac	*flac;
	int	frame;	// next frame to decode
} flac_ctx_t;

static size_t FlacCallback_Read( void *datasource, void *ptr, size_t size )
{
	return OggFilestream_Read( ptr, 1, size, datasource );
}

static drflac_bool32 FlacCallback_Seek( void *datasource, int offset, drflac_seek_origin origin )
{
	return OggFilestream_Seek( datasource, offset, origin == DRFLAC_SEEK_SET ? SEEK_SET : origin == DRFLAC_SEEK_CUR ? SEEK_CUR : SEEK_END ) == 0;
}

static drflac_bool32 FlacCallback_Tell( void *datasource, drflac_int64 *cursor )
{
	*cursor = OggFilestream_Tell( datasource );
	return true;
}

static size_t FS_ReadFlac( void *datasource, void *ptr, size_t size )
{
	fs_offset_t ret = FS_Read( ((flac_ctx_t *)datasource)->file, ptr, size );
	return ret > 0 ? ret : 0;
}

static drflac_bool32 FS_SeekFlac( void *datasource, int offset, drflac_seek_origin origin )
{
	return FS_Seek( ((flac_ctx_t *)datasource)->file, offset, origin == DRFLAC_SEEK_SET ? SEEK_SET : origin == DRFLAC_SEEK_CUR ? SEEK_CUR : SEEK_END ) != -1;
}

static drflac_bool32 FS_TellFlac( void *datasource, drflac_int64 *cursor )
{
	*cursor = FS_Tell( ((flac_ctx_t *)datasource)->file );
	return true;
}

// loop start as in Ogg files
static void Sound_ScanFlacComments( void *datasource, drflac_metadata *metadata )
{
	drflac_vorbis_comment_iterator iter;
	const char *comment;
	drflac_uint32 length;

	if( metadata->type != DRFLAC_METADATA_BLOCK_TYPE_VORBIS_COMMENT )
		return;

	drflac_init_vorbis_comment_iterator( &iter, metadata->data.vorbis_comment.commentCount, metadata->data.vorbis_comment.pComments );
	while(( comment = drflac_next_vorbis_comment( &iter, &length )) != NULL )
	{
		string text;	// comments have no terminator

		Q_strncpy( text, comment, Q_min( length + 1, sizeof( text )));
		if( !Q_strnicmp( text, "LOOPSTART=", 10 ) || !Q_strnicmp( text, "LOOP_START=", 11 ))
		{
			sound.loopstart = Q_max( 0, Q_atoi( Q_strchr( text, '=' ) + 1 ));
			SetBits( sound.flags, SOUND_LOOPED );
		}
	}
}

/*
=================================================================

	FLAC decompression

=================================================================
*/
qboolean Sound_LoadFLAC( const char *name, const byte *buffer, fs_offset_t filesize )
{
	ogg_filestream_t file;

	if( !buffer || filesize <= 0 )
		return false;

	OggFilestream_Init( &file, name, buffer, filesize );
	drflac *flac = drflac_open_with_metadata( FlacCallback_Read, FlacCallback_Seek, FlacCallback_Tell, Sound_ScanFlacComments, &file, NULL );

	if( !flac )
	{
		Con_DPrintf( S_ERROR "%s: failed to load (%s): no valid FLAC file\n", __func__, name );
		return false;
	}

	if( flac->channels < 1 || flac->channels > 2 )
	{
		Con_DPrintf( S_ERROR "%s: failed to load (%s): only mono and stereo are supported\n", __func__, name );
		drflac_close( flac );
		return false;
	}

	drflac_uint64 total = flac->totalPCMFrameCount;

	if( !total ) // the encoder did not know the length
	{
		total = drflac_read_pcm_frames_s16( flac, INT_MAX, NULL );
		if( !drflac_seek_to_pcm_frame( flac, 0 ))
			total = 0;
	}

	if( !total || total > INT_MAX / ( 2 * flac->channels ))
	{
		Con_DPrintf( S_ERROR "%s: failed to load (%s): invalid samples count\n", __func__, name );
		drflac_close( flac );
		return false;
	}

	sound.channels = flac->channels;
	sound.rate = flac->sampleRate;
	sound.width = 2; // always 16-bit PCM
	sound.type = WF_PCMDATA;
	sound.samples = total;
	sound.size = (size_t)total * sound.width * sound.channels;
	sound.wav = (byte *)Mem_Calloc( host.soundpool, sound.size );
	SetBits( sound.flags, SOUND_RESAMPLE );

	// the rest of a truncated file is silent
	total = drflac_read_pcm_frames_s16( flac, total, (drflac_int16 *)sound.wav );
	if( total < sound.samples )
		Con_DPrintf( S_WARN "%s: %s is truncated\n", __func__, name );
	drflac_close( flac );

	if( FBitSet( sound.flags, SOUND_LOOPED ) && sound.loopstart >= sound.samples )
	{
		Con_DPrintf( S_WARN "%s: %s has bad loop start %u, disabling looping\n", __func__, name, sound.loopstart );
		ClearBits( sound.flags, SOUND_LOOPED );
		sound.loopstart = 0;
	}

	return true;
}

/*
=================================================================

	FLAC streaming

=================================================================
*/
stream_t *Stream_OpenFLAC( const char *filename )
{
	file_t *file = FS_Open( filename, "rb", false );
	if( !file )
		return NULL;

	flac_ctx_t *ctx = Mem_Calloc( host.soundpool, sizeof( *ctx ));
	ctx->file = file;
	ctx->flac = drflac_open( FS_ReadFlac, FS_SeekFlac, FS_TellFlac, ctx, NULL );

	if( !ctx->flac || ctx->flac->channels < 1 || ctx->flac->channels > 2 )
	{
		Con_DPrintf( S_ERROR "%s: failed to load (%s): %s\n", __func__, filename, ctx->flac ? "only mono and stereo are supported" : "no valid FLAC file" );
		drflac_close( ctx->flac );
		FS_Close( file );
		Mem_Free( ctx );
		return NULL;
	}

	stream_t *stream = Mem_Calloc( host.soundpool, sizeof( *stream ));
	stream->file = file;
	stream->ptr = ctx;
	stream->channels = ctx->flac->channels;
	stream->rate = ctx->flac->sampleRate;
	stream->width = 2; // always 16 bit
	stream->type = WF_PCMDATA;

	return stream;
}

int Stream_ReadFLAC( stream_t *stream, int bytes, void *buffer )
{
	flac_ctx_t *ctx = (flac_ctx_t *)stream->ptr;
	const int frame_size = stream->width * stream->channels;
	const int frames = drflac_read_pcm_frames_s16( ctx->flac, bytes / frame_size, (drflac_int16 *)buffer );

	ctx->frame += frames;
	return frames * frame_size;
}

int Stream_SetPosFLAC( stream_t *stream, int newpos )
{
	flac_ctx_t *ctx = (flac_ctx_t *)stream->ptr;

	if( newpos < 0 || !drflac_seek_to_pcm_frame( ctx->flac, newpos ))
	{
		Con_DPrintf( S_ERROR "%s: error during seek\n", __func__ );
		return false;
	}

	ctx->frame = newpos;
	return true;
}

int Stream_GetPosFLAC( stream_t *stream )
{
	return ((flac_ctx_t *)stream->ptr)->frame;
}

void Stream_FreeFLAC( stream_t *stream )
{
	flac_ctx_t *ctx = (flac_ctx_t *)stream->ptr;

	drflac_close( ctx->flac );
	FS_Close( ctx->file );
	Mem_Free( ctx );
	Mem_Free( stream );
}
