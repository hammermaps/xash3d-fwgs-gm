#if defined(XASH_ENGINE)
/***
*
*	Copyright (c) 1996-2002, Valve LLC. All rights reserved.
*
*	This product contains software technology licensed from Id
*	Software, Inc. ("Id Technology").  Id Technology (c) 1996 Id Software, Inc.
*	All Rights Reserved.
*
*   Use, distribution, and modification of this source code and/or resulting
*   object code is restricted to non-commercial enhancements to products from
*   Valve LLC.  All other use, distribution, or modification is prohibited
*   without written permission from Valve LLC.
*
****/

#ifndef CUSTOMENTITY_H
#define CUSTOMENTITY_H

// Custom Entities

// Start/End Entity is encoded as 16 bits of entity index, and 4 bits of attachment (4:16)
#define BEAMENT_ENTITY( x )		((x) & 0xFFFF)
#define BEAMENT_ATTACHMENT( x )	(((x)>>16) & 0xF)
#define BEAMENT_INDEX( entity, attachment )	(((entity) & 0xFFFF) | (((attachment) & 0xF) << 16))

// Beam types, encoded as a byte
enum
{
	BEAM_POINTS = 0,
	BEAM_ENTPOINT,
	BEAM_ENTS,
	BEAM_HOSE,
};

#define BEAM_FSINE		0x10
#define BEAM_FSOLID		0x20
#define BEAM_FSHADEIN	0x40
#define BEAM_FSHADEOUT	0x80

#endif//CUSTOMENTITY_H
#else
/***
*
*	Copyright (c) 1996-2002, Valve LLC. All rights reserved.
*	
*	This product contains software technology licensed from Id 
*	Software, Inc. ("Id Technology").  Id Technology (c) 1996 Id Software, Inc. 
*	All Rights Reserved.
*
*   Use, distribution, and modification of this source code and/or resulting
*   object code is restricted to non-commercial enhancements to products from
*   Valve LLC.  All other use, distribution, or modification is prohibited
*   without written permission from Valve LLC.
*
****/

#ifndef CUSTOMENTITY_H
#define CUSTOMENTITY_H

// Custom Entities

// Start/End Entity is encoded as 16 bits of entity index, and 4 bits of attachment (4:16)
#define BEAMENT_ENTITY( x )		((x) & 0xFFFF)
#define BEAMENT_ATTACHMENT( x )	(((x)>>16) & 0xF)
#define BEAMENT_INDEX( entity, attachment )	(((entity) & 0xFFFF) | (((attachment) & 0xF) << 16))

// Beam types, encoded as a byte
enum 
{
	BEAM_POINTS = 0,
	BEAM_ENTPOINT,
	BEAM_ENTS,
	BEAM_HOSE,
};

#define BEAM_FSINE		0x10
#define BEAM_FSOLID		0x20
#define BEAM_FSHADEIN	0x40
#define BEAM_FSHADEOUT	0x80

#endif//CUSTOMENTITY_H
#endif
