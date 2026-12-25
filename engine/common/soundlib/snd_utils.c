/*
snd_utils.c - sound common tools
Copyright (C) 2010 Uncle Mike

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

// global sound variables
sndlib_t	sound;

/*
=============================================================================

	XASH3D LOAD SOUND FORMATS

=============================================================================
*/
static const loadwavfmt_t load_game[] =
{
#ifndef XASH_DEDICATED
{ "wav", Sound_LoadWAV },
{ "mp3", Sound_LoadMPG },
{ "ogg", Sound_LoadOggVorbis },
{ "opus", Sound_LoadOggOpus },
{ "flac", Sound_LoadFLAC },
#else // we only need extensions
{ "wav" },
{ "mp3" },
{ "ogg" },
{ "opus" },
{ "flac" },
#endif
{ NULL },
};

/*
=============================================================================

	XASH3D PROCESS STREAM FORMATS

=============================================================================
*/
static const streamfmt_t stream_game[] =
{
#ifndef XASH_DEDICATED
{ "mp3", Stream_OpenMPG, Stream_ReadMPG, Stream_SetPosMPG, Stream_GetPosMPG, Stream_FreeMPG },
{ "wav", Stream_OpenWAV, Stream_ReadWAV, Stream_SetPosWAV, Stream_GetPosWAV, Stream_FreeWAV },
{ "ogg", Stream_OpenOggVorbis, Stream_ReadOggVorbis, Stream_SetPosOggVorbis, Stream_GetPosOggVorbis, Stream_FreeOggVorbis },
{ "opus", Stream_OpenOggOpus, Stream_ReadOggOpus, Stream_SetPosOggOpus, Stream_GetPosOggOpus, Stream_FreeOggOpus },
{ "flac", Stream_OpenFLAC, Stream_ReadFLAC, Stream_SetPosFLAC, Stream_GetPosFLAC, Stream_FreeFLAC },
#else // we only need extensions
{ "mp3" },
{ "wav" },
{ "ogg" },
{ "opus" },
{ "flac" },
#endif
{ NULL },
};

void Sound_Init( void )
{
	// init pools
	host.soundpool = Mem_AllocPool( "SoundLib Pool" );

	// install sound formats
	sound.loadformats = load_game;
	sound.streamformat = stream_game;

	sound.tempbuffer = NULL;
}

void Sound_Shutdown( void )
{
	Mem_Check(); // check for leaks
	Mem_FreePool( &host.soundpool );
}

// all other formats have to be decoded, the dedicated server cannot do that
static uint Sound_GetDecodedPlayLen( const char *name )
{
#ifndef XASH_DEDICATED
	wavdata_t *sc = FS_LoadSound( name, NULL, 0 );
	if( sc )
	{
		uint msecs = sc->rate > 0 ? (uint)( sc->samples * 1000.0 / sc->rate ) : 0;
		FS_FreeSound( sc );
		return msecs;
	}
#endif
	return 0;
}

uint GAME_EXPORT Sound_GetApproxWavePlayLen( const char *filepath )
{
	string name;
	Q_strncpy( name, filepath, sizeof( name ));
	COM_FixSlashes( name );

	file_t *f = FS_Open( name, "rb", false );
	if( !f )
		return Sound_GetDecodedPlayLen( name );

	wavehdr_t wav;
	if( FS_Read( f, &wav, sizeof( wav )) != sizeof( wav ))
	{
		FS_Close( f );
		return 0;
	}

	// magic number from GoldSrc, seems to be header size
	size_t filesize = FS_FileLength( f ) - 128;

	FS_Close( f );

	// is real wav file ?
	if( wav.riff_id != LittleLong( RIFFHEADER ) || wav.wave_id != LittleLong( WAVEHEADER ) || wav.fmt_id != LittleLong( FORMHEADER ))
		return Sound_GetDecodedPlayLen( name );

	int avgBytes = LittleLong( wav.nAvgBytesPerSec );
	uint msecs;

	if( avgBytes >= 1000 )
		msecs = (uint)((float)filesize / ((float)avgBytes / 1000.0f));
	else
		msecs = (uint)(((float)filesize / (float)avgBytes) * 1000.0f);

	return msecs;
}

#define SOUND_FORMATCONVERT_BOILERPLATE( resamplemacro ) \
	if( inwidth == 1 ) \
	{ \
		const int8_t *data = (const int8_t *)sc->buffer; \
		if( outwidth == 1 ) \
		{ \
			int8_t *outdata = (int8_t *)sound.tempbuffer; \
			resamplemacro( 1 ) \
		} \
		else if( outwidth == 2 ) \
		{ \
			int16_t *outdata = (int16_t *)sound.tempbuffer; \
			resamplemacro( 256 ) \
		} \
		else \
			return false; \
	} \
	else if( inwidth == 2 ) \
	{ \
		const int16_t *data = (const int16_t *)sc->buffer; \
		if( outwidth == 1 ) \
		{ \
			int8_t *outdata = (int8_t *)sound.tempbuffer; \
			resamplemacro( 1 / 256.0 ) \
		} \
		else if( outwidth == 2 ) \
		{ \
			int16_t *outdata = (int16_t *)sound.tempbuffer; \
			resamplemacro( 1 ) \
		} \
		else \
			return false; \
	} \
	else \
		return false; \


#define SOUND_CONVERTNORESAMPLE_BOILERPLATE( multiplier ) \
	if( inchannels == 1 ) \
	{ \
		if( outchannels == 1 ) \
		{ \
			for( i = 0; i < outcount * outchannels; i++ ) \
				outdata[i] = data[i] * ( multiplier ); \
		} \
		else if( outchannels == 2 ) \
		{ \
			for( i = 0; i < outcount; i++ ) \
			{ \
				outdata[i * 2 + 0] = data[i] * ( multiplier ); \
				outdata[i * 2 + 1] = data[i] * ( multiplier ); \
			} \
		} \
		else \
			return false; \
	} \
	else if( inchannels == 2 ) \
	{ \
		if( outchannels == 1 ) \
		{ \
			for( i = 0; i < outcount; i++ ) \
				outdata[i] = ( data[i * 2 + 0] + data[i * 2 + 1] ) * ( multiplier ) / 2; \
		} \
		else if( outchannels == 2 ) \
		{ \
			for( i = 0; i < outcount * outchannels; i++ ) \
				outdata[i] = data[i] * ( multiplier ); \
		} \
		else \
			return false; \
	} \
	else \
		return false; \

#define SOUND_CONVERTUPSAMPLE_BOILERPLATE( multiplier ) \
	if( inchannels == 1 ) \
	{ \
		if( outchannels == 1 ) \
		{ \
			for( i = 0; i < outcount; i++ ) \
			{ \
				double j = stepscale * i; \
				outdata[i] = data[(int)j] * ( multiplier ); \
				if( j != (int)j && j < incount ) \
				{ \
					double frac = ( j - (int)j ) * ( multiplier ); \
					outdata[i] += (data[(int)j+1] - data[(int)j]) * frac; \
				} \
			} \
		} \
		else if( outchannels == 2 ) \
		{ \
			for( i = 0; i < outcount; i++ ) \
			{ \
				double j = stepscale * i; \
				outdata[i * 2 + 0] = data[(int)j] * ( multiplier ); \
				if( j != (int)j && j < incount ) \
				{ \
					double frac = ( j - (int)j ) * ( multiplier ); \
					outdata[i * 2 + 0] += (data[(int)j+1] - data[(int)j]) * frac; \
				} \
				outdata[i * 2 + 1] = outdata[i * 2 + 0]; \
			} \
		} \
		else \
			return false; \
	} \
	else if( inchannels == 2 ) \
	{ \
		if( outchannels == 1 ) \
		{ \
			for( i = 0; i < outcount; i++ ) \
			{ \
				double j = stepscale * i; \
				outdata[i] = ( data[((int)j) * 2 + 0] + data[((int)j) * 2 + 1] ) * ( multiplier ) / 2; \
				if( j != (int)j && j < incount ) \
				{ \
					double frac = ( j - (int)j ) * ( multiplier ) / 2; \
					outdata[i] += (data[((int)j + 1 ) * 2 + 0] - data[((int)j) * 2 + 0]) * frac; \
					outdata[i] += (data[((int)j + 1 ) * 2 + 1] - data[((int)j) * 2 + 1]) * frac; \
				} \
			} \
		} \
		else if( outchannels == 2 ) \
		{ \
			for( i = 0; i < outcount; i++ ) \
			{ \
				double j = stepscale * i; \
				outdata[i*2+0] = data[((int)j)*2+0] * ( multiplier ); \
				outdata[i*2+1] = data[((int)j)*2+1] * ( multiplier ); \
				if( j != (int)j && j < incount ) \
				{ \
					double frac = ( j - (int)j ) * ( multiplier ); \
					outdata[i*2+0] += (data[((int)j+1)*2+0] - data[((int)j)*2+0]) * frac; \
					outdata[i*2+1] += (data[((int)j+1)*2+1] - data[((int)j)*2+1]) * frac; \
				} \
			} \
		} \
		else \
			return false; \
	} \
	else \
		return false; \

static qboolean Sound_ConvertNoResample( wavdata_t *sc, int inwidth, int inchannels, int outwidth, int outchannels, int outcount )
{
	size_t i;

	// I could write a generic case here but I also want to make it easier for compiler
	// to unroll these for-loops

	SOUND_FORMATCONVERT_BOILERPLATE( SOUND_CONVERTNORESAMPLE_BOILERPLATE )

	return true;
}

static inline double Sound_ReadSample( const wavdata_t *sc, int width, int index )
{
	return width == 1 ? ((const int8_t *)sc->buffer)[index] / 128.0 : ((const int16_t *)sc->buffer)[index] / 32768.0;
}

// Each new sample is the average of the old ones it replaces. Leaving samples out would
// turn high tones into audible noise.
static qboolean Sound_ConvertDownsample( wavdata_t *sc, int inwidth, int inchannels, int incount, int outwidth, int outchannels, int outcount, double stepscale )
{
	if( inwidth < 1 || inwidth > 2 || outwidth < 1 || outwidth > 2 || inchannels < 1 || inchannels > 2 || outchannels < 1 || outchannels > 2 )
		return false;

	for( int i = 0; i < outcount; i++ )
	{
		const double start = i * stepscale, end = Q_min( start + stepscale, incount );
		double out[2] = { 0.0, 0.0 };
		double total = 0.0;

		for( int j = (int)start; j < end; j++ )
		{
			// the first and the last one can belong to two new samples
			const double weight = Q_min( j + 1, end ) - Q_max( j, start );

			for( int c = 0; c < inchannels; c++ )
				out[c] += Sound_ReadSample( sc, inwidth, j * inchannels + c ) * weight;
			total += weight;
		}

		if( inchannels == 1 )
			out[1] = out[0];
		else if( outchannels == 1 )
			out[0] = ( out[0] + out[1] ) * 0.5;

		for( int c = 0; c < outchannels; c++ )
		{
			const double value = total > 0.0 ? out[c] / total : 0.0;

			if( outwidth == 1 )
				((int8_t *)sound.tempbuffer)[i * outchannels + c] = bound( -128, (int)floor( value * 128.0 + 0.5 ), 127 );
			else
				((int16_t *)sound.tempbuffer)[i * outchannels + c] = bound( -32768, (int)floor( value * 32768.0 + 0.5 ), 32767 );
		}
	}

	return true;
}

static qboolean Sound_ConvertUpsample( wavdata_t *sc, int inwidth, int inchannels, int incount, int outwidth, int outchannels, int outcount, double stepscale )
{
	size_t i;

	incount--; // to not go past last sample while interpolating

	SOUND_FORMATCONVERT_BOILERPLATE( SOUND_CONVERTUPSAMPLE_BOILERPLATE )

	return true;
}

#undef SOUND_FORMATCONVERT_BOILERPLATE
#undef SOUND_CONVERTNORESAMPLE_BOILERPLATE
#undef SOUND_CONVERTUPSAMPLE_BOILERPLATE

/*
================
Sound_ResampleInternal

================
*/
static qboolean Sound_ResampleInternal( wavdata_t *sc, int outrate, int outwidth, int outchannels )
{
	const int inrate = sc->rate;
	const int inwidth = sc->width;
	const int inchannels = sc->channels;
	const int incount = sc->samples;
	const int insize = sc->size;
	qboolean handled = false;

	if( inrate == outrate && inwidth == outwidth && inchannels == outchannels )
		return false;

	double t1 = Platform_DoubleTime();

	double stepscale = (double)inrate / outrate;	// this is usually 0.5, 1, or 2
	int outcount = sc->samples / stepscale;
	sc->size = outcount * outwidth * outchannels;
	sc->channels = outchannels;

	sc->samples = outcount;
	if( FBitSet( sc->flags, SOUND_LOOPED ))
		sc->loop_start = sc->loop_start / stepscale;

	sound.tempbuffer = (byte *)Mem_Realloc( host.soundpool, sound.tempbuffer, sc->size );

	if( inrate == outrate ) // no resampling, just copy data
		handled = Sound_ConvertNoResample( sc, inwidth, inchannels, outwidth, outchannels, outcount );
	else if( inrate > outrate )
		handled = Sound_ConvertDownsample( sc, inwidth, inchannels, incount, outwidth, outchannels, outcount, stepscale );
	else // upsample case, w/ interpolation
		handled = Sound_ConvertUpsample( sc, inwidth, inchannels, incount, outwidth, outchannels, outcount, stepscale );

	if( !handled )
	{
		// restore previously changed data
		sc->rate = inrate;
		sc->width = inwidth;
		sc->channels = inchannels;
		sc->samples = incount;
		sc->size = insize;

		Con_Printf( S_ERROR "%s: unsupported from [%d bit %d Hz %dch] to [%d bit %d Hz %dch]\n", __func__, inwidth * 8, inrate, inchannels, outwidth * 8, outrate, outchannels );

		return false;
	}

	double t2 = Platform_DoubleTime();
	sc->rate = outrate;
	sc->width = outwidth;

	if( t2 - t1 > 0.01f ) // critical, report to mod developer
		Con_Printf( S_WARN "%s: from [%d bit %d Hz %dch] to [%d bit %d Hz %dch] (took %.3fs)\n", __func__, inwidth * 8, inrate, inchannels, outwidth * 8, outrate, outchannels, t2 - t1 );
	else
		Con_Reportf( "%s: from [%d bit %d Hz %dch] to [%d bit %d Hz %dch] (took %.3fs)\n", __func__, inwidth * 8, inrate, inchannels, outwidth * 8, outrate, outchannels, t2 - t1 );

	return true;
}

qboolean Sound_Process( wavdata_t **wav, int rate, int width, int channels, uint flags )
{
	wavdata_t *snd = *wav;
	qboolean result = true;

	// check for buffers
	if( unlikely( !snd || !snd->buffer ))
		return false;

	if( likely( FBitSet( flags, SOUND_RESAMPLE ) && ( width > 0 || rate > 0	|| channels > 0 )))
	{
		result = Sound_ResampleInternal( snd, rate, width, channels );

		if( result )
		{
			snd = Mem_Realloc( host.soundpool, snd, sizeof( *snd ) + snd->size );
			memcpy( snd->buffer, sound.tempbuffer, snd->size );

			Mem_Free( sound.tempbuffer );
			sound.tempbuffer = NULL;
		}
	}

	*wav = snd;

	return result;
}

qboolean Sound_SupportedFileFormat( const char *fileext )
{
	if( !COM_StringEmpty( fileext ))
	{
		for( const loadwavfmt_t *format = sound.loadformats; format && format->ext; format++ )
		{
			if( !Q_stricmp( format->ext, fileext ))
				return true;
		}
	}
	return false;
}

/*
=================
Sound_FindFile

The name of the file that is used for a sound: "x.ogg" for "x.wav",
if there is no "x.wav". Returns the size of the file or -1 if there is none.
=================
*/
fs_offset_t Sound_FindFile( const char *name, char *found, size_t size )
{
	string base;
	fs_offset_t length = FS_FileSize( va( DEFAULT_SOUNDPATH "%s", name ), false );

	Q_strncpy( found, name, size );
	if( length >= 0 || !Sound_SupportedFileFormat( COM_FileExtension( name )))
		return length;

	Q_strncpy( base, name, sizeof( base ));
	COM_StripExtension( base );

	for( const loadwavfmt_t *format = sound.loadformats; format && format->ext; format++ )
	{
		length = FS_FileSize( va( DEFAULT_SOUNDPATH "%s.%s", base, format->ext ), false );
		if( length >= 0 )
		{
			Q_snprintf( found, size, "%s.%s", base, format->ext );
			return length;
		}
	}

	return -1;
}
