/*
s_mouth.c - animate mouth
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

#include "common.h"
#include "client.h"
#include "sound.h"
#include "mouth_curve.h"

/*
Sounds are mixed some time before they can be heard (_snd_mixahead). So the mixer writes
the movement of a mouth into a queue with the time of the output, and each frame reads
the value that belongs to the sound the player hears now.
*/

#define MOUTH_SLOT		( SOUND_DMA_SPEED / MOUTH_CURVE_RATE )	// output samples per value
#define MOUTH_QUEUE		128	// must be a power of two, longer than the output buffer is filled
#define MOUTH_SPEAKERS	32
#define MOUTH_FULLY_OPEN	64	// value of mouth_t::mouthopen, see CalcBoneAdj

typedef struct mouth_speaker_s
{
	int	entnum;	// 0 is a free entry
	int	last;	// newest slot
	int	slots[MOUTH_QUEUE];
	byte	values[MOUTH_QUEUE];

	// live speech has no curve
	int	raw_slot;
	int	raw_count;
	float	raw_energy;
	float	raw_loud;
	float	raw_value;
} mouth_speaker_t;

static CVAR_DEFINE_AUTO( s_mouth_open, "0.4", FCVAR_ARCHIVE | FCVAR_FILTERABLE, "how far characters open their mouths, 0-1" );
static mouth_speaker_t s_speakers[MOUTH_SPEAKERS];
static double s_mouthtime;	// output time in samples, smoother than snd.soundtime

void SND_InitMouths( void )
{
	Cvar_RegisterVariable( &s_mouth_open );
}

void SND_ClearMouths( void )
{
	for( int i = 0; i < MOUTH_SPEAKERS; i++ )
	{
		if( s_speakers[i].entnum )
			SND_ForceCloseMouth( s_speakers[i].entnum );
	}

	memset( s_speakers, 0, sizeof( s_speakers ));
}

static mouth_speaker_t *SND_FindSpeaker( int entnum )
{
	mouth_speaker_t *free = NULL;

	for( int i = 0; i < MOUTH_SPEAKERS; i++ )
	{
		if( s_speakers[i].entnum == entnum )
			return &s_speakers[i];
		if( !free && !s_speakers[i].entnum )
			free = &s_speakers[i];
	}

	if( free )
	{
		memset( free, 0, sizeof( *free ));
		memset( free->slots, -1, sizeof( free->slots ));
		free->entnum = entnum;
		free->last = free->raw_slot = -1;
	}

	return free;
}

static void SND_QueueMouthValue( mouth_speaker_t *speaker, int slot, byte value )
{
	const int index = slot & ( MOUTH_QUEUE - 1 );

	// an entity can have more than one sound at the same time
	if( speaker->slots[index] != slot || speaker->values[index] < value )
		speaker->values[index] = value;
	speaker->slots[index] = slot;
	speaker->last = Q_max( speaker->last, slot );
}

/*
====================
SND_QueueMouth

The samples from first to last of the sound are heard from the output
time start, count samples long
====================
*/
void SND_QueueMouth( int entnum, wavdata_t *sc, uint start, int count, double first, double last, qboolean use_loop )
{
	mouth_speaker_t *speaker;
	const int length = MouthCurve_Length( sc->samples, sc->rate );

	if( entnum <= 0 || count <= 0 || length <= 0 || ( speaker = SND_FindSpeaker( entnum )) == NULL )
		return;

	if( !sc->mouth )
	{
		float *work = Mem_Malloc( host.soundpool, sizeof( *work ) * length * 2 );

		sc->mouth = Mem_Malloc( host.soundpool, length );
		MouthCurve_Build( sc->buffer, sc->width, sc->channels, sc->rate, sc->samples, work, sc->mouth );
		Mem_Free( work );
	}

	// the slots whose middle is within this part
	for( int slot = ( start + MOUTH_SLOT / 2 ) / MOUTH_SLOT; ; slot++ )
	{
		const int offset = slot * MOUTH_SLOT + MOUTH_SLOT / 2 - (int)start;

		if( offset >= count )
			break;
		if( offset < 0 )
			continue;

		double pos = first + ( last - first ) * offset / count;

		if( pos >= sc->samples )
		{
			if( !use_loop || !FBitSet( sc->flags, SOUND_LOOPED ) || sc->loop_start >= sc->samples )
				break;
			pos = sc->loop_start + fmod( pos - sc->loop_start, sc->samples - sc->loop_start );
		}

		const int index = (int)( pos * MOUTH_CURVE_RATE / sc->rate );
		SND_QueueMouthValue( speaker, slot, sc->mouth[bound( 0, index, length - 1 )] );
	}
}

/*
====================
SND_QueueMouthRaw

live speech in the ring buffer of a raw channel
====================
*/
void SND_QueueMouthRaw( int entnum, const portable_samplepair_t *buf, uint mask, uint start, int count )
{
	mouth_speaker_t *speaker;

	if( entnum <= 0 || count <= 0 || ( speaker = SND_FindSpeaker( entnum )) == NULL )
		return;

	for( uint time = start; time != start + count; time++ )
	{
		const int slot = time / MOUTH_SLOT;

		if( slot != speaker->raw_slot )
		{
			if( speaker->raw_count > 0 )
			{
				const float loudness = sqrt( speaker->raw_energy / speaker->raw_count );
				speaker->raw_loud = Q_max( Q_max( speaker->raw_loud * 0.998f, loudness ), 0.03f );
				const float target = bound( 0.0f, loudness / speaker->raw_loud * 1.15f - 0.15f, 1.0f );

				speaker->raw_value += ( target - speaker->raw_value ) * ( target > speaker->raw_value ? 0.33f : 0.15f );
				SND_QueueMouthValue( speaker, speaker->raw_slot, speaker->raw_value * 255 );
			}

			speaker->raw_slot = slot;
			speaker->raw_count = 0;
			speaker->raw_energy = 0.0f;
		}

		const float sample = buf[time & mask].left / 32768.0f;
		speaker->raw_energy += sample * sample;
		speaker->raw_count++;
	}
}

static float SND_GetMouthValue( const mouth_speaker_t *speaker, int slot )
{
	const int index = slot & ( MOUTH_QUEUE - 1 );
	return speaker->slots[index] == slot ? speaker->values[index] / 255.0f : 0.0f;
}

/*
====================
SND_UpdateMouths

called once per frame
====================
*/
void SND_UpdateMouths( void )
{
	// the output takes the sound in blocks, which is too coarse for a smooth movement
	const double error = snd.soundtime - ( s_mouthtime + host.frametime * SOUND_DMA_SPEED );

	s_mouthtime += host.frametime * SOUND_DMA_SPEED;
	if( fabs( error ) > SOUND_DMA_SPEED * 0.1 )
		s_mouthtime = snd.soundtime;
	else
		s_mouthtime += error * Q_min( 1.0, host.frametime * 5.0 );

	const double pos = s_mouthtime / MOUTH_SLOT - 0.5;
	const int slot = (int)floor( pos );
	const float frac = pos - slot;

	for( int i = 0; i < MOUTH_SPEAKERS; i++ )
	{
		mouth_speaker_t *speaker = &s_speakers[i];
		cl_entity_t *ent;

		if( !speaker->entnum )
			continue;

		const float value = SND_GetMouthValue( speaker, slot ) * ( 1.0f - frac ) + SND_GetMouthValue( speaker, slot + 1 ) * frac;

		if(( ent = CL_GetEntityByIndex( speaker->entnum )) != NULL )
			ent->mouth.mouthopen = value * bound( 0.0f, s_mouth_open.value, 1.0f ) * MOUTH_FULLY_OPEN + 0.5f;

		if( speaker->last < slot )
		{
			SND_ForceCloseMouth( speaker->entnum );
			speaker->entnum = 0;
		}
	}
}

void SND_ForceInitMouth( int entnum )
{
	cl_entity_t *clientEntity = CL_GetEntityByIndex( entnum );

	if( clientEntity )
	{
		clientEntity->mouth.mouthopen = 0;
		clientEntity->mouth.sndavg = 0;
		clientEntity->mouth.sndcount = 0;
	}
}

void SND_ForceCloseMouth( int entnum )
{
	cl_entity_t *clientEntity = CL_GetEntityByIndex( entnum );

	if( clientEntity )
		clientEntity->mouth.mouthopen = 0;
}
