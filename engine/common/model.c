/*
model.c - modelloader
Copyright (C) 2007 Uncle Mike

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
#include "worldformat/pxwm_meta.h"
#include "mod_local.h"
#include "sprite.h"
#include "xash3d_mathlib.h"
#include "alias.h"
#include "studio.h"
#include "wadfile.h"
#include "world.h"
#include "enginefeatures.h"
#include "client.h"
#include "server.h"
#include "pxwm_probe.h"

static model_info_t	mod_crcinfo[MAX_MODELS];
static model_t	mod_known[MAX_MODELS];
static int	mod_numknown = 0;
poolhandle_t      com_studiocache;		// cache for submodels
CVAR_DEFINE( mod_studiocache, "r_studiocache", "1", FCVAR_ARCHIVE, "enables studio cache for speedup tracing hitboxes" );
CVAR_DEFINE_AUTO( r_wadtextures, "0", FCVAR_LATCH, "completely ignore textures in the bsp-file if enabled" );
CVAR_DEFINE_AUTO( r_showhull, "0", 0, "draw collision hulls 1-3" );
CVAR_DEFINE_AUTO( r_allow_wad3_luma, "0", FCVAR_LATCH|FCVAR_ARCHIVE, "allow usage of luma textures in wad3 (tilde textures)" );

/*
===============================================================================

			MOD COMMON UTILS

===============================================================================
*/
/*
================
Mod_Modellist_f
================
*/
static void Mod_Modellist_f( void )
{
	int	i, nummodels;
	model_t	*mod;

	Con_Printf( "\n" );
	Con_Printf( "-----------------------------------\n" );

	for( i = nummodels = 0, mod = mod_known; i < mod_numknown; i++, mod++ )
	{
		const char *color_str;

		if( mod->needload == NL_UNREFERENCED )
			continue; // free slot

		switch( mod->type )
		{
		case mod_alias:
			color_str = S_YELLOW;
			break;
		case mod_studio:
			color_str = S_GREEN;
			break;
		case mod_sprite:
			color_str = S_MAGENTA;
			break;
		case mod_brush:
			color_str = mod->name[0] == '*' ? S_CYAN : S_BLUE;
			break;
		default:
			color_str = S_RED;
			break;
		}

		Con_Printf( "%3d:\t%s%s\n" S_DEFAULT, i, color_str, mod->name );
		nummodels++;
	}

	Con_Printf( "-----------------------------------\n" );
	Con_Printf( "%i total models, %i total allocated slots\n", nummodels, mod_numknown );
	Con_Printf( "\n" );
}

static void Mod_UnloadRenderData( model_t *mod )
{
#if !XASH_DEDICATED
	// loader failed before renderer got a chance to process this model
	if( mod->type == mod_bad )
		return;

	switch( mod->type )
	{
	case mod_sprite:
		Mod_SpriteUnloadTextures( mod->cache.data );
		break;
	default:
		break;
	}

	ref.dllFuncs.Mod_ProcessRenderData( mod, false, NULL, 0 );
#endif
}

/*
================
Mod_FreeUserData
================
*/
static void Mod_FreeUserData( model_t *mod )
{
	// ignore submodels and freed models
	if( mod->needload == NL_UNREFERENCED || mod->name[0] == '*' )
		return;

	if( Host_IsDedicated() )
	{
		if( svgame.physFuncs.Mod_ProcessUserData != NULL )
		{
			// let the server.dll free custom data
			svgame.physFuncs.Mod_ProcessUserData( mod, false, NULL );
		}
	}
	else
	{
		Mod_UnloadRenderData( mod );
	}
}

/*
================
Mod_FreeModel
================
*/
void Mod_FreeModel( model_t *mod )
{
	// already freed?
	if( !mod || mod->needload == NL_UNREFERENCED )
		return;

	if(( mod->type != mod_brush && mod->type != mod_pxwm ) || mod->name[0] != '*')
	{
		Mod_FreeUserData( mod );
		Mem_FreePool( &mod->mempool );
	}

	if(( mod->type == mod_brush || mod->type == mod_pxwm ) && FBitSet( mod->flags, MODEL_WORLD ) )
	{
		world.version = 0;
		world.shadowdata = NULL;
		world.deluxedata = NULL;

		// data already freed by Mem_FreePool above
		world.hull_models = NULL;
		world.compressed_phs = NULL;
		world.phsofs = NULL;
	}

	memset( mod, 0, sizeof( *mod ));
}

/*
===============================================================================

			MODEL INITIALIZE\SHUTDOWN

===============================================================================
*/
/*
================
Mod_Init
================
*/
void Mod_Init( void )
{
	com_studiocache = Mem_AllocPool( "Studio Cache" );
	Cvar_RegisterVariable( &mod_studiocache );
	Cvar_RegisterVariable( &r_wadtextures );
	Cvar_RegisterVariable( &r_showhull );
	Cvar_RegisterVariable( &r_allow_wad3_luma );

	Cmd_AddCommand( "mapstats", Mod_PrintWorldStats_f, "show stats for currently loaded map" );
	Cmd_AddCommand( "modellist", Mod_Modellist_f, "display loaded models list" );

	Mod_ResetStudioAPI ();
	Mod_InitStudioHull ();
}

/*
================
Mod_FreeAll
================
*/
void Mod_FreeAll( void )
{
#if !XASH_DEDICATED
	Mod_ReleaseHullPolygons();
#endif
	for( int i = 0; i < mod_numknown; i++ )
		Mod_FreeModel( &mod_known[i] );
	mod_numknown = 0;
}

/*
================
Mod_ClearUserData
================
*/
void Mod_ClearUserData( void )
{
	for( int i = 0; i < mod_numknown; i++ )
		Mod_FreeUserData( &mod_known[i] );
}

/*
================
Mod_Shutdown
================
*/
void Mod_Shutdown( void )
{
	Mod_FreeAll();
	Mem_FreePool( &com_studiocache );
}

/*
===============================================================================

			MODELS MANAGEMENT

===============================================================================
*/
/*
==================
Mod_FindName

never return NULL
==================
*/
model_t *Mod_FindName( const char *filename, qboolean trackCRC )
{
	char	modname[MAX_QPATH];
	model_t	*mod;
	int	i;

	Q_strncpy( modname, filename, sizeof( modname ));

	// search the currently loaded models
	for( i = 0, mod = mod_known; i < mod_numknown; i++, mod++ )
	{
		if( !Q_stricmp( mod->name, modname ))
		{
			if( mod->mempool || mod->name[0] == '*' )
				mod->needload = NL_PRESENT;
			else
				mod->needload = NL_NEEDS_LOADED;

			return mod;
		}
	}

	// find a free model slot spot
	for( i = 0, mod = mod_known; i < mod_numknown; i++, mod++ )
	{
		if( mod->needload == NL_UNREFERENCED )
			break; // this is a valid spot
	}

	if( i == mod_numknown )
	{
		if( mod_numknown == MAX_MODELS )
			Host_Error( "MAX_MODELS limit exceeded (%d)\n", MAX_MODELS );
		mod_numknown++;
	}

	// copy name, so model loader can find model file
	Q_strncpy( mod->name, modname, sizeof( mod->name ));
	if( trackCRC ) mod_crcinfo[i].flags = FCRC_SHOULD_CHECKSUM;
	else mod_crcinfo[i].flags = 0;
	mod->needload = NL_NEEDS_LOADED;
	mod_crcinfo[i].initialCRC = 0;

	return mod;
}

// Source faces of the current PXWM world. Everything lives in the mempool of
// the world model, so the data is only valid as long as this model is loaded.
typedef struct
{
	model_t		*world;
	dmodel_t	*submodels;	// identifies the inline models of this world
	pxwm_meta_face_t *faces;
	vec3_t		*vertices;
	msurface_t	*surfaces;	// one for each texture
	uint32_t	numfaces;
	uint32_t	nummodels;
	struct
	{
		uint32_t	*firstface;	// for each node of hull 0
		uint32_t	*numfaces;
	} *models;
} pxwm_surfaces_t;

static pxwm_surfaces_t pxwm_surfaces;

/*
==================
Mod_LoadPxwmFaces
==================
*/
static void Mod_LoadPxwmFaces( model_t *mod, const pxwm_meta_t *meta )
{
	memset( &pxwm_surfaces, 0, sizeof( pxwm_surfaces ));

	if( !world.loading || !meta->face_count )
		return;

	pxwm_surfaces.world = mod;
	pxwm_surfaces.submodels = mod->submodels;
	pxwm_surfaces.numfaces = meta->face_count;
	pxwm_surfaces.nummodels = meta->clip_model_count;
	pxwm_surfaces.models = Mem_Calloc( mod->mempool, meta->clip_model_count * sizeof( *pxwm_surfaces.models ));
	pxwm_surfaces.faces = Mem_Malloc( mod->mempool, meta->face_count * sizeof( *meta->faces ));
	memcpy( pxwm_surfaces.faces, meta->faces, meta->face_count * sizeof( *meta->faces ));
	pxwm_surfaces.vertices = Mem_Malloc( mod->mempool, meta->face_vertex_count * sizeof( vec3_t ));
	memcpy( pxwm_surfaces.vertices, meta->face_vertices, meta->face_vertex_count * sizeof( vec3_t ));

	// the game code links its materials to these textures
	mod->numtextures = meta->face_texture_count;
	mod->textures = Mem_Calloc( mod->mempool, mod->numtextures * sizeof( *mod->textures ));
	pxwm_surfaces.surfaces = Mem_Calloc( mod->mempool, mod->numtextures * sizeof( msurface_t ));
	for( int i = 0; i < mod->numtextures; i++ )
	{
		// game code sees its own fields at the end of these structures
		texture_t *tex = Mem_Calloc( mod->mempool, sizeof( *tex ) + 64 );
		mtexinfo_t *texinfo = Mem_Calloc( mod->mempool, sizeof( *texinfo ));
		mextrasurf_t *info = Mem_Calloc( mod->mempool, sizeof( *info ));

		// lower case like the names of a loaded bsp
		Q_strnlwr( meta->face_textures[i].name, tex->name, sizeof( tex->name ));
		tex->width = meta->face_textures[i].width;
		tex->height = meta->face_textures[i].height;
		texinfo->texture = tex;
		info->surf = &pxwm_surfaces.surfaces[i];
		pxwm_surfaces.surfaces[i].texinfo = texinfo;
		pxwm_surfaces.surfaces[i].info = info;
		mod->textures[i] = tex;
	}
}

/*
==================
Mod_LinkPxwmFaces

hulls are renumbered on loading, so assign the faces to the new nodes
==================
*/
static void Mod_LinkPxwmFaces( model_t *mod, uint32_t model, const int *source, uint32_t count )
{
	uint32_t *first = Mem_Calloc( mod->mempool, count * sizeof( *first ));
	uint32_t *num = Mem_Calloc( mod->mempool, count * sizeof( *num ));

	for( uint32_t i = 0; i < count; i++ )
	{
		uint32_t lo = 0, hi = pxwm_surfaces.numfaces;

		if( source[i] < 0 )
			continue;

		while( lo < hi )
		{
			const uint32_t mid = lo + ( hi - lo ) / 2;
			if( pxwm_surfaces.faces[mid].node < (uint32_t)source[i] ) lo = mid + 1;
			else hi = mid;
		}

		first[i] = lo;
		while( lo < pxwm_surfaces.numfaces && pxwm_surfaces.faces[lo].node == (uint32_t)source[i] )
			lo++;
		num[i] = lo - first[i];
	}

	pxwm_surfaces.models[model].firstface = first;
	pxwm_surfaces.models[model].numfaces = num;
}

static qboolean Mod_PxwmPointInFace( const pxwm_meta_face_t *face, const vec3_t normal, const vec3_t point )
{
	const vec3_t *verts = (const vec3_t *)&pxwm_surfaces.vertices[face->first_vertex];
	qboolean front = false, back = false;

	for( uint32_t i = 0; i < face->vertex_count; i++ )
	{
		vec3_t edge, delta, side;

		VectorSubtract( verts[( i + 1 ) % face->vertex_count], verts[i], edge );
		VectorSubtract( point, verts[i], delta );
		CrossProduct( edge, delta, side );

		const float dist = DotProduct( side, normal );
		const float epsilon = VectorLength( edge ) * FRAC_EPSILON;
		if( dist > epsilon ) front = true;
		else if( dist < -epsilon ) back = true;
		if( front && back )
			return false;
	}

	return true;
}

static msurface_t *Mod_PxwmTraceSurface_r( const hull_t *hull, uint32_t model, int num, const vec3_t p1, const vec3_t p2 )
{
	while( num >= 0 )
	{
		const mclipnode32_t *node = &hull->clipnodes32[num];
		const mplane_t *plane = &hull->planes[node->planenum];
		const float t1 = PlaneDiff( p1, plane );
		const float t2 = PlaneDiff( p2, plane );

		if( t1 >= -FRAC_EPSILON && t2 >= -FRAC_EPSILON )
		{
			num = node->children[0];
			continue;
		}

		if( t1 < FRAC_EPSILON && t2 < FRAC_EPSILON )
		{
			num = node->children[1];
			continue;
		}

		const int side = ( t1 < 0.0f );
		const float frac = bound( 0.0f, t1 / ( t1 - t2 ), 1.0f );
		vec3_t mid;
		VectorLerp( p1, frac, p2, mid );

		msurface_t *surf = Mod_PxwmTraceSurface_r( hull, model, node->children[side], p1, mid );
		if( surf ) return surf;

		const uint32_t first = pxwm_surfaces.models[model].firstface[num];
		for( uint32_t i = first; i < first + pxwm_surfaces.models[model].numfaces[num]; i++ )
		{
			if( Mod_PxwmPointInFace( &pxwm_surfaces.faces[i], plane->normal, mid ))
				return &pxwm_surfaces.surfaces[pxwm_surfaces.faces[i].texture];
		}

		return Mod_PxwmTraceSurface_r( hull, model, node->children[side ^ 1], mid, p2 );
	}

	return NULL;
}

/*
==================
Mod_PxwmHasSurfaces

true for the PXWM world and its inline models
==================
*/
qboolean Mod_PxwmHasSurfaces( const model_t *mod )
{
	if( !mod || !pxwm_surfaces.world || pxwm_surfaces.world->type != mod_pxwm )
		return false;
	return mod == pxwm_surfaces.world || ( mod->name[0] == '*' && mod->submodels == pxwm_surfaces.submodels );
}

/*
==================
Mod_PxwmTraceSurface

find the face hit by a line in the space of the model. The returned surface
describes the texture only.
==================
*/
msurface_t *Mod_PxwmTraceSurface( const model_t *mod, const vec3_t start, const vec3_t end )
{
	const uint32_t model = mod->name[0] == '*' ? Q_atoi( mod->name + 1 ) : 0;

	if( model >= pxwm_surfaces.nummodels || !mod->hulls[0].clipnodes32 || !pxwm_surfaces.models[model].firstface )
		return NULL;
	return Mod_PxwmTraceSurface_r( &mod->hulls[0], model, mod->hulls[0].firstclipnode, start, end );
}

/*
==================
Mod_PxwmEmitHull_r

Copies one clipping tree into a compact array that starts at node 0. The PXWM
reader guarantees that children follow their parent, so trees are finite.
==================
*/
static int Mod_PxwmEmitHull_r( const pxwm_meta_t *meta, mclipnode32_t *out, uint32_t *count, int *source, int num )
{
	if( num < 0 )
		return num;

	if( *count >= meta->clip_node_count )
		return CONTENTS_EMPTY; // shared subtrees are never written by the compiler

	const pxwm_meta_clipnode_t *in = &meta->clip_nodes[num];
	const int index = ( *count )++;

	source[index] = num;
	out[index].planenum = in->plane;
	for( int i = 0; i < 2; i++ )
		out[index].children[i] = Mod_PxwmEmitHull_r( meta, out, count, source, in->children[i] );

	return index;
}

/*
==================
Mod_LoadPxwmHulls

Builds the 32-bit clipping hulls of the world and all inline submodels.
==================
*/
static void Mod_LoadPxwmHulls( model_t *mod, const pxwm_meta_t *meta, hull_t (*hulls)[MAX_MAP_HULLS] )
{
	mclipnode32_t *nodes = Mem_Malloc( mod->mempool, ( meta->clip_node_count + 1 ) * sizeof( *nodes ));
	int *source = Mem_Malloc( mod->mempool, ( meta->clip_node_count + 1 ) * sizeof( *source ));
	mplane_t *planes = Mem_Calloc( mod->mempool, meta->clip_plane_count * sizeof( *planes ));
	for( uint32_t i = 0; i < meta->clip_plane_count; i++ )
	{
		VectorCopy( meta->clip_planes[i].normal, planes[i].normal );
		planes[i].dist = meta->clip_planes[i].dist;
		planes[i].type = meta->clip_planes[i].type;
		planes[i].signbits = SignbitsForPlane( planes[i].normal );
	}

	for( uint32_t i = 0; i < meta->clip_model_count; i++ )
	{
		for( int j = 0; j < MAX_MAP_HULLS; j++ )
		{
			// same hull order as in Mod_SetupHull
			static const int sizes[MAX_MAP_HULLS] = { 0, 0, 3, 1 };
			hull_t *hull = &hulls[i][j];
			uint32_t count = 0;

			if( j > 0 )
			{
				VectorCopy( host.player_mins[sizes[j]], hull->clip_mins );
				VectorCopy( host.player_maxs[sizes[j]], hull->clip_maxs );

				if( VectorIsNull( hull->clip_mins ) && VectorIsNull( hull->clip_maxs ))
					continue; // no hull specified
			}

			int head = Mod_PxwmEmitHull_r( meta, nodes, &count, source, meta->clip_models[i].headnode[j] );

			if( head < 0 )
			{
				// keep a valid root node, engine code starts at node 0
				nodes[0].planenum = 0;
				nodes[0].children[0] = nodes[0].children[1] = head;
				source[0] = -1;
				count = 1;
			}

			hull->clipnodes32 = Mem_Malloc( mod->mempool, count * sizeof( *hull->clipnodes32 ));
			memcpy( hull->clipnodes32, nodes, count * sizeof( *hull->clipnodes32 ));
			hull->planes = planes;
			hull->firstclipnode = 0;
			hull->lastclipnode = count - 1;

			if( j == 0 && pxwm_surfaces.models )
				Mod_LinkPxwmFaces( mod, i, source, count );
		}
	}

	Mem_Free( source );
	Mem_Free( nodes );
}

/*
==================
Mod_ReadPxwmModelOrigins

Mod_FindModelOrigin for all brush models in one pass, origins is indexed by the
number behind the '*'. The first entity that uses a model wins.
==================
*/
static void Mod_ReadPxwmModelOrigins( const char *entities, vec3_t *origins, uint32_t count )
{
	char	*pfile = (char *)entities;
	string	keyname;
	char	token[2048];
	byte	*seen;

	if( !pfile )
		return;

	seen = Mem_Calloc( host.mempool, count );
	while(( pfile = COM_ParseFile( pfile, token, sizeof( token ))) != NULL && token[0] == '{' )
	{
		vec3_t	origin = { 0.0f, 0.0f, 0.0f };
		uint32_t	index = 0;

		while(( pfile = COM_ParseFile( pfile, token, sizeof( token ))) != NULL && token[0] != '}' )
		{
			Q_strncpy( keyname, token, sizeof( keyname ));
			if(( pfile = COM_ParseFile( pfile, token, sizeof( token ))) == NULL )
				break;

			if( !Q_stricmp( keyname, "model" ) && token[0] == '*' )
				index = (uint32_t)Q_atoi( token + 1 );
			else if( !Q_stricmp( keyname, "origin" ))
				Q_atov( origin, token, 3 );
		}
		if( !pfile )
			break;

		if( index > 0 && index < count && !seen[index] )
		{
			seen[index] = true;
			VectorCopy( origin, origins[index] );
		}
	}
	Mem_Free( seen );
}

/*
==================
Mod_LoadPxwmModel

Metadata loader for PXWM maps. Renderer/geometry data is supplied by the
PrimeXT client renderer adapter through Mod_ProcessRenderData; dedicated
servers keep the lightweight metadata-only path.
==================
*/
static void Mod_LoadPxwmModelFromMeta( model_t *mod, const pxwm_meta_t *meta, qboolean *loaded )
{
	char		poolname[MAX_VA_STRING];
	mleaf_t		*leaf;
	dmodel_t	*submodel;
	size_t		entlen;
	int		a;

	if( loaded ) *loaded = false;

	Q_snprintf( poolname, sizeof( poolname ), "^2%s^7", mod->name );
	mod->mempool = Mem_AllocPool( poolname );
	mod->type = mod_pxwm;

	for( a = 0; a < 3; ++a )
	{
		mod->mins[a] = (float)meta->world_min[a];
		mod->maxs[a] = (float)meta->world_max[a];
	}
	mod->radius = sqrtf( ( mod->maxs[0] - mod->mins[0] ) * ( mod->maxs[0] - mod->mins[0] )
		+ ( mod->maxs[1] - mod->mins[1] ) * ( mod->maxs[1] - mod->mins[1] )
		+ ( mod->maxs[2] - mod->mins[2] ) * ( mod->maxs[2] - mod->mins[2] )) * 0.5f;

	entlen = strlen( meta->entities ) + 1;
	mod->entities = Mem_Malloc( mod->mempool, entlen );
	memcpy( mod->entities, meta->entities, entlen );

	// A single empty leaf keeps engine visibility/entity-link helpers valid;
	// PXWM collision and rendering are supplied by the PrimeXT adapters.
	leaf = Mem_Calloc( mod->mempool, sizeof( *leaf ));
	leaf->contents = CONTENTS_EMPTY;
	leaf->cluster = -1;
	mod->leafs = leaf;
	// PXWM has no BSP leaf list; the single leaf exists only as the point
	// contents root. numleafs=0 keeps R_MarkWorldVisibleFaces from walking
	// leafs[1..numleafs] on a metadata-only model.
	mod->numleafs = 0;
	mod->nodes = (mnode_t *)leaf;

	// Inline brush submodel slot count must include every *N referenced by
	// the entity lump, otherwise SV init does not precache them.
	uint32_t numsubmodels = 1;
	for( uint32_t i = 0; i < meta->submodel_count; ++i )
	{
		const char *name = meta->submodels[i].name;
		int index = 0;
		if( !name || name[0] != '*' )
			continue;
		for( name++; *name >= '0' && *name <= '9'; ++name )
			index = index * 10 + ( *name - '0' );
		if( index >= 1 && (uint32_t)( index + 1 ) > numsubmodels )
			numsubmodels = (uint32_t)( index + 1 );
	}

	submodel = Mem_Calloc( mod->mempool, numsubmodels * sizeof( *submodel ));
	for( a = 0; a < 3; ++a )
	{
		submodel[0].mins[a] = mod->mins[a];
		submodel[0].maxs[a] = mod->maxs[a];
	}
	submodel[0].headnode[0] = 0;
	mod->submodels = submodel;
	mod->numsubmodels = numsubmodels;
	mod->firstmodelsurface = 0;
	mod->nummodelsurfaces = 0;

	hull_t (*hulls)[MAX_MAP_HULLS] = NULL;
	if( meta->clip_model_count )
	{
		hulls = Mem_Calloc( mod->mempool, meta->clip_model_count * sizeof( *hulls ));
		Mod_LoadPxwmFaces( mod, meta );
		Mod_LoadPxwmHulls( mod, meta, hulls );
		if( world.loading )
			world.version = QBSP2_VERSION; // selects 32-bit clipnodes

		memcpy( mod->hulls, hulls[0], sizeof( mod->hulls ));
		mod->planes = mod->hulls[0].planes;
		mod->numplanes = meta->clip_plane_count;
		for( a = 0; a < 3; ++a )
		{
			// spread the mins / maxs by a unit like for the bsp worldmodel
			mod->mins[a] = submodel[0].mins[a] = meta->clip_models[0].mins[a] - 1.0f;
			mod->maxs[a] = submodel[0].maxs[a] = meta->clip_models[0].maxs[a] + 1.0f;
		}
		mod->radius = RadiusFromBounds( mod->mins, mod->maxs );
	}

	vec3_t *origins = Mem_Calloc( mod->mempool, numsubmodels * sizeof( *origins ));
	Mod_ReadPxwmModelOrigins( mod->entities, origins, numsubmodels );

	// Recreate inline brush submodels (*1, *2, ...) from PXWM entity-owned
	// geometry bounds. They share the lightweight box-hull path with the
	// PXWM world model; rendering/collision data is provided by the adapters.
	for( uint32_t i = 0; i < meta->submodel_count; ++i )
	{
		const pxwm_meta_submodel_t *sm = &meta->submodels[i];
		model_t *submod;

		if( !sm->name || sm->name[0] != '*' )
			continue;
		submod = Mod_FindName( sm->name, true );
		if( !submod )
			continue;
		memset( submod, 0, sizeof( *submod ));
		Q_strncpy( submod->name, sm->name, sizeof( submod->name ));
		submod->type = mod_pxwm;
		submod->needload = NL_PRESENT;
		for( a = 0; a < 3; ++a )
		{
			submod->mins[a] = (float)sm->mins[a];
			submod->maxs[a] = (float)sm->maxs[a];
		}
		submod->radius = sqrtf( ( submod->maxs[0] - submod->mins[0] ) * ( submod->maxs[0] - submod->mins[0] )
			+ ( submod->maxs[1] - submod->mins[1] ) * ( submod->maxs[1] - submod->mins[1] )
			+ ( submod->maxs[2] - submod->mins[2] ) * ( submod->maxs[2] - submod->mins[2] )) * 0.5f;
		{
			const char *name = sm->name + 1;
			int index = 0;
			while( *name >= '0' && *name <= '9' )
				index = index * 10 + ( *name++ - '0' );
			if( index > 0 && (uint32_t)( index ) < mod->numsubmodels )
			{
				for( a = 0; a < 3; ++a )
				{
					mod->submodels[index].mins[a] = (float)sm->mins[a];
					mod->submodels[index].maxs[a] = (float)sm->maxs[a];
				}
				mod->submodels[index].headnode[0] = 0;
			}

			if( hulls && index > 0 && (uint32_t)index < meta->clip_model_count )
			{
				const pxwm_meta_clipmodel_t *cm = &meta->clip_models[index];
				vec3_t origin = { 0.0f, 0.0f, 0.0f };

				// with real hulls it's a regular brush model without surfaces;
				// the leaf root makes surface lookups fail gracefully
				submod->type = mod_brush;
				submod->numframes = 2;
				submod->leafs = mod->leafs;
				submod->nodes = mod->nodes;
				submod->planes = mod->planes;
				submod->numplanes = mod->numplanes;
				submod->entities = mod->entities;
				submod->submodels = mod->submodels;
				submod->numsubmodels = mod->numsubmodels;
				memcpy( submod->hulls, hulls[index], sizeof( submod->hulls ));

				for( a = 0; a < 3; ++a )
				{
					// spread the mins / maxs by a unit like for bsp submodels
					submod->mins[a] = mod->submodels[index].mins[a] = cm->mins[a] - 1.0f;
					submod->maxs[a] = mod->submodels[index].maxs[a] = cm->maxs[a] + 1.0f;
				}
				submod->radius = RadiusFromBounds( submod->mins, submod->maxs );

				// mark models that have origin brushes
				VectorCopy( origins[index], origin );
				VectorCopy( origin, mod->submodels[index].origin );
				if( !VectorIsNull( origin ))
					SetBits( submod->flags, MODEL_HAS_ORIGIN );
				if( FBitSet( cm->flags, PXWM_CLIPMODEL_LIQUID ))
					SetBits( submod->flags, MODEL_LIQUID );
				if( FBitSet( cm->flags, PXWM_CLIPMODEL_CONVEYOR ))
					SetBits( submod->flags, MODEL_CONVEYOR );
				if( FBitSet( cm->flags, PXWM_CLIPMODEL_TRANSPARENT ))
					SetBits( submod->flags, MODEL_TRANSPARENT );
			}
		}
	}

	Mem_Free( origins );

	Con_Reportf( "PXWM model %s: %u cells, %u entities, %u materials, cell_size=%u\n",
		mod->name, meta->cell_count, meta->entity_count, meta->material_count, meta->cell_size );
	if( world.loading ) Mod_SetWorldModel( mod );
	if( loaded ) *loaded = true;
}

typedef struct
{
	file_t *file;
	fs_offset_t length;
} mod_pxwm_stream_t;

static int Mod_PxwmStreamRead( void *userdata, uint64_t offset, void *out, size_t size )
{
	mod_pxwm_stream_t *ctx = (mod_pxwm_stream_t *)userdata;
	if( offset > (uint64_t)ctx->length || size > (uint64_t)ctx->length - offset )
		return 0;
	if( FS_Seek( ctx->file, (fs_offset_t)offset, SEEK_SET ) < 0 )
		return 0;
	return FS_Read( ctx->file, out, (fs_offset_t)size ) == (fs_offset_t)size;
}

/*
==================
Mod_LoadPxwmModel

Metadata loader for PXWM maps loaded from an in-memory buffer.
==================
*/
static void Mod_LoadPxwmModel( model_t *mod, void *buffer, size_t buffersize, qboolean *loaded )
{
	pxwm_meta_t	meta;
	char		error[256];

	if( loaded ) *loaded = false;
	if( !PXWM_MetaLoad( (const unsigned char *)buffer, buffersize, &meta, error, sizeof( error )))
	{
		Con_Printf( S_ERROR "PXWM load failed: %s\n", error );
		return;
	}
	Mod_LoadPxwmModelFromMeta( mod, &meta, loaded );
	PXWM_MetaFree( &meta );
}

/*
==================
Mod_LoadPxwmModelStream

Loads only the PXWM metadata chunks from an open engine file instead of
allocating the complete map buffer. The renderer/server adapters continue to
load geometry/collision lazily through their own PXWM paths.
==================
*/
static qboolean Mod_LoadPxwmModelStream( model_t *mod, file_t *file, qboolean *loaded )
{
	pxwm_meta_t	meta;
	char		error[256];
	mod_pxwm_stream_t stream;

	if( loaded ) *loaded = false;
	stream.file = file;
	stream.length = FS_FileLength( file );
	if( stream.length <= 0
		|| !PXWM_MetaLoadStream( Mod_PxwmStreamRead, &stream, (uint64_t)stream.length, &meta, error, sizeof( error )))
	{
		Con_Printf( S_ERROR "PXWM load failed: %s\n", stream.length <= 0 ? "empty PXWM file" : error );
		return false;
	}
	Mod_LoadPxwmModelFromMeta( mod, &meta, loaded );
	PXWM_MetaFree( &meta );
	return loaded && *loaded;
}

/* Returns an open file if name starts with a valid PXWM magic, otherwise NULL. */
static file_t *Mod_ProbePxwmFile( const char *name )
{
	file_t *f = FS_Open( name, "rb", false );
	byte magic[4];

	if( !f ) return NULL;
	if( FS_Read( f, magic, sizeof( magic )) == (fs_offset_t)sizeof( magic )
		&& memcmp( magic, "PXWM", 4 ) == 0 )
		return f;
	FS_Close( f );
	return NULL;
}

/*
==================
Mod_LoadModel

Loads a model into the cache
==================
*/
static model_t *Mod_LoadModel( model_t *mod, qboolean crash )
{
	char		tempname[MAX_QPATH];
	fs_offset_t		length = 0;
	qboolean		loaded, loaded2 = false;
	qboolean		pxwm_stream = false;
	byte		*buf = NULL;

	if( !mod )
	{
		Host_Error( "%s: mod == NULL\n", __func__ );
		return NULL;
	}

	// check if already loaded (or inline bmodel)
	if( mod->mempool || mod->name[0] == '*' )
	{
		mod->needload = NL_PRESENT;
		return mod;
	}

	if( mod->needload != NL_NEEDS_LOADED )
	{
		Host_Error( "%s: trying to load model not marked for loading (%d)\n", __func__, mod->needload );
		return NULL;
	}

	// store modelname to show error
	Q_strncpy( tempname, mod->name, sizeof( tempname ));
	COM_FixSlashes( tempname );

	// Stream PXWM metadata directly from the engine file without allocating
	// the complete map buffer. Only do this when the requested name already
	// has the native .pxwm extension; maps/<name>.bsp must keep priority over a
	// sibling maps/<name>.pxwm (the .pxwm fallback below is used only when the
	// .bsp file is absent).
	file_t *pxwm_file = NULL;
	if( Q_strlen( tempname ) > 5
		&& !Q_stricmp( tempname + Q_strlen( tempname ) - 5, ".pxwm" ))
	{
		pxwm_file = Mod_ProbePxwmFile( tempname );
	}
	if( pxwm_file )
	{
		Con_Reportf( "loading %s\n", mod->name );
		mod->needload = NL_PRESENT;
		mod->type = mod_bad;
		if( !Mod_LoadPxwmModelStream( mod, pxwm_file, &loaded ))
		{
			FS_Close( pxwm_file );
			if( crash ) Host_Error( "Could not load model %s\n", tempname );
			return NULL;
		}
		FS_Close( pxwm_file );
		pxwm_stream = true;
		goto after_load;
	}

	buf = FS_LoadFile( tempname, &length, false );

	// Optional PXWM maps use the same maps/<name>.bsp lookup path; if the BSP
	// is absent, try the native .pxwm extension before reporting failure.
	if(( !buf || length < sizeof( uint )) && Q_strlen( tempname ) > 4
		&& !Q_stricmp( tempname + Q_strlen( tempname ) - 4, ".bsp" ))
	{
		char pxwmname[MAX_QPATH];
		Q_strncpy( pxwmname, tempname, sizeof( pxwmname ));
		Q_strncpy( pxwmname + Q_strlen( pxwmname ) - 4, ".pxwm", 6 );
		byte *pxwmbuf = FS_LoadFile( pxwmname, &length, false );
		if( pxwmbuf && length >= sizeof( uint ))
		{
			buf = pxwmbuf;
			Q_strncpy( tempname, pxwmname, sizeof( tempname ));
		}
		else if( pxwmbuf )
			Mem_Free( pxwmbuf );
	}

	if( !buf || length < sizeof( uint ))
	{
		memset( mod, 0, sizeof( model_t ));

		if( crash ) Host_Error( "Could not load model %s from disk\n", tempname );
		else Con_Printf( S_ERROR "Could not load model %s from disk\n", tempname );

		return NULL;
	}

	Con_Reportf( "loading %s\n", mod->name );
	mod->needload = NL_PRESENT;
	mod->type = mod_bad;

	// call the apropriate loader
	switch( *(uint *)buf )
	{
	case LittleLong( IDSTUDIOHEADER ):
		Mod_LoadStudioModel( mod, buf, length, &loaded );
		break;
	case LittleLong( IDSPRITEHEADER ):
		Mod_LoadSpriteModel( mod, buf, length, &loaded );
		break;
	case LittleLong( IDALIASHEADER ):
		Mod_LoadAliasModel( mod, buf, length, &loaded );
		break;
	case LittleLong( Q1BSP_VERSION ):
	case LittleLong( HLBSP_VERSION ):
	case LittleLong( QBSP2_VERSION ):
		Mod_LoadBrushModel( mod, buf, length, &loaded );
		break;
	default:
		if( length >= 4 && memcmp( buf, "PXWM", 4 ) == 0 )
		{
			pxwm_probe_info_t info;
			int probe = PXWM_ProbeHeader( buf, (size_t)length, &info );

			if( probe != PXWM_PROBE_OK )
			{
				Mem_Free( buf );
				if( crash )
					Host_Error( "%s is an invalid PXWM map: %s\n", tempname, PXWM_ProbeErrorString( probe ));
				else
					Con_Printf( S_ERROR "%s is an invalid PXWM map: %s\n", tempname, PXWM_ProbeErrorString( probe ));
				return NULL;
			}
			Mod_LoadPxwmModel( mod, buf, (size_t)length, &loaded );
			break;
		}
		Mem_Free( buf );
		if( crash ) Host_Error( "%s has unknown format\n", tempname );
		else Con_Printf( S_ERROR "%s has unknown format\n", tempname );
		return NULL;
	}

after_load:
	if( loaded )
	{
		if( world.loading )
			SetBits( mod->flags, MODEL_WORLD ); // mark worldmodel

		if( Host_IsDedicated() )
		{
			if( svgame.physFuncs.Mod_ProcessUserData != NULL )
			{
				// let the server.dll load custom data
				svgame.physFuncs.Mod_ProcessUserData( mod, true, buf );
			}
			loaded2 = true;
		}
#if !XASH_DEDICATED
		else
		{
			loaded2 = ref.dllFuncs.Mod_ProcessRenderData( mod, true, buf, length );
		}
#endif
	}

	if( mod->type == mod_alias )
	{
		aliashdr_t *hdr = mod->cache.data;
		if( hdr ) // clean up temporary pointer after passing the alias model to the renderer
			hdr->pposeverts = NULL;
	}

	if( !loaded || !loaded2 )
	{
		Mod_FreeModel( mod );
		Mem_Free( buf );

		if( crash ) Host_Error( "Could not load model %s\n", tempname );
		else Con_Printf( S_ERROR "Could not load model %s\n", tempname );

		return NULL;
	}

	model_info_t *p = &mod_crcinfo[mod - mod_known];
	mod->needload = NL_PRESENT;

	if( buf && length > 0 && FBitSet( p->flags, FCRC_SHOULD_CHECKSUM ))
	{
		uint32_t currentCRC;

		CRC32_Init( &currentCRC );
		CRC32_ProcessBuffer( &currentCRC, buf, length );
		currentCRC = CRC32_Final( currentCRC );

		if( FBitSet( p->flags, FCRC_CHECKSUM_DONE ))
		{
			if( currentCRC != p->initialCRC )
				Host_Error( "%s has a bad checksum\n", tempname );
		}
		else
		{
			SetBits( p->flags, FCRC_CHECKSUM_DONE );
			p->initialCRC = currentCRC;
		}
	}
	if( buf ) Mem_Free( buf );
	(void)pxwm_stream;

	return mod;
}

/*
==================
Mod_ForName

Loads in a model for the given name
==================
*/
model_t *Mod_ForName( const char *name, qboolean crash, qboolean trackCRC )
{
	if( COM_StringEmptyOrNULL( name ))
		return NULL;

	model_t *mod = Mod_FindName( name, trackCRC );
	return Mod_LoadModel( mod, crash );
}

/*
==================
Mod_PurgeStudioCache

free studio cache on change level
==================
*/
static void Mod_PurgeStudioCache( void )
{
	// refresh hull data
	SetBits( r_showhull.flags, FCVAR_CHANGED );
#if !XASH_DEDICATED
	Mod_ReleaseHullPolygons();
#endif
	// release previois map
	Mod_FreeModel( mod_known );	// world is stuck on slot #0 always

	// we should release all the world submodels
	// and clear studio sequences
	for( int i = 1; i < mod_numknown; i++ )
	{
		if( mod_known[i].needload == NL_UNREFERENCED )
			continue;

		if( mod_known[i].type == mod_studio )
			mod_known[i].submodels = NULL;

		if( mod_known[i].name[0] == '*' )
			Mod_FreeModel( &mod_known[i] );
		else
			mod_known[i].needload = NL_FREE_UNUSED;
	}

	Mem_EmptyPool( com_studiocache );
	Mod_ClearStudioCache();
}

/*
==================
Mod_LoadWorld

Loads in the map and all submodels
==================
*/
model_t *Mod_LoadWorld( const char *name, qboolean preload )
{
	// already loaded?
	if( !Q_stricmp( mod_known->name, name ))
		return mod_known;

	// free sequence files on studiomodels
	Mod_PurgeStudioCache();

	model_t *pworld = Mod_FindName( name, false );

	// FIXME: probably shouldn't be handled as an error
	if( pworld != mod_known )
	{
		Host_Error( "%s: %s is already loaded as a regular model\n", __func__, name );
		return NULL;
	}

	// load the newmap
	world.loading = true;
	if( preload ) Mod_LoadModel( pworld, true );
	world.loading = false;

	return pworld;
}

/*
==================
Mod_FreeUnused

Purge all unused models
==================
*/
void Mod_FreeUnused( void )
{
	model_t	*mod;
	int	i;

	// never tries to release worldmodel
	for( i = 1, mod = &mod_known[1]; i < mod_numknown; i++, mod++ )
	{
		if( mod->needload == NL_FREE_UNUSED )
			Mod_FreeModel( mod );
	}
}

/*
===============================================================================

			MODEL ROUTINES

===============================================================================
*/
/*
===============
Mod_Calloc

===============
*/
void *GAME_EXPORT Mod_Calloc( int number, size_t size )
{
	if( number <= 0 || size <= 0 )
		return NULL;

	cache_user_t *cu = (cache_user_t *)Mem_Calloc( com_studiocache, sizeof( cache_user_t ) + number * size );
	cu->data = (void *)cu; // make sure that cu->data is not NULL

	return cu;
}

/*
===============
Mod_CacheCheck

===============
*/
void *GAME_EXPORT Mod_CacheCheck( cache_user_t *c )
{
	if( !c->data )
		return NULL;

	if( !Mem_IsAllocatedExt( com_studiocache, c->data ))
		return NULL;

	return c->data;
}

/*
===============
Mod_LoadCacheFile

===============
*/
void GAME_EXPORT Mod_LoadCacheFile( const char *filename, cache_user_t *cu )
{
	char	modname[MAX_QPATH];
	fs_offset_t	size;

	if( !cu || COM_StringEmptyOrNULL( filename ))
		return;

	if( cu->data )
	{
		Host_Error( "%s: already allocated\n", __func__ );
		return;
	}

	Q_strncpy( modname, filename, sizeof( modname ));
	COM_FixSlashes( modname );

	byte *buf = FS_LoadFile( modname, &size, false );
	if( !buf || !size )
	{
		Host_Error( "%s: ^1can't load %s^7\n", __func__, filename );
		return;
	}

	// R_StudioGetAnim reads the sequence group header and bounds animindex by its length
	cu->data = Mem_Calloc( com_studiocache, Q_max( size, (fs_offset_t)sizeof( studioseqhdr_t )));
	memcpy( cu->data, buf, size );
	Mem_Free( buf );

	studioseqhdr_t *pseqhdr = cu->data;
	if( LittleLong( IDSEQGRPHEADER ) == *(uint *)pseqhdr )
		pseqhdr->length = size;

	// this handles when studio model renderer tries to load sequence files on it's own
	// which is what they always do in HLSDK
#if XASH_BIG_ENDIAN
	if( size >= sizeof( int ) && LittleLong( IDSEQGRPHEADER ) == *(uint *)cu->data )
	{
		studiohdr_t *phdr = (studiohdr_t *)REF_GET_PARM( PARM_GET_STUDIO_HDR, 0 );
		if( !phdr )
			return;

		mstudioseqdesc_t *pseq = (mstudioseqdesc_t *)((byte *)phdr + phdr->seqindex );

		for( int i = 0; i < phdr->numseq; i++ )
		{
			if( pseq[i].seqgroup == 0 )
				continue;

			mstudioseqgroup_t *pgrp = (mstudioseqgroup_t *)((byte *)phdr + phdr->seqgroupindex ) + pseq[i].seqgroup;

			// assuming filename passes seqgroup's name
			if( !Q_stricmp( pgrp->name, filename ))
				Mod_SwapStudioSeqGroupAnims( phdr, &pseq[i], (byte *)cu->data );
		}
	}
#endif
}

/*
==================
Mod_ValidateCRC

==================
*/
qboolean Mod_ValidateCRC( const char *name, uint32_t crc )
{
	model_t *mod = Mod_FindName( name, true );
	model_info_t *p = &mod_crcinfo[mod - mod_known];

	if( !FBitSet( p->flags, FCRC_CHECKSUM_DONE ))
		return true;
	if( p->initialCRC == crc )
		return true;
	return false;
}

/*
==================
Mod_NeedCRC

==================
*/
void Mod_NeedCRC( const char *name, qboolean needCRC )
{
	model_t *mod = Mod_FindName( name, true );
	model_info_t *p = &mod_crcinfo[mod - mod_known];

	if( needCRC ) SetBits( p->flags, FCRC_SHOULD_CHECKSUM );
	else ClearBits( p->flags, FCRC_SHOULD_CHECKSUM );
}

#if XASH_LLVM_LIBFUZZER

static const uint8_t *fuzz_data;
static size_t fuzz_size;

static byte *Fuzz_LoadFile( const char *path, fs_offset_t *filesizeptr, qboolean gamedironly )
{
	byte *buf = Mem_Malloc( host.mempool, fuzz_size );
	memcpy( buf, fuzz_data, fuzz_size );
	*filesizeptr = fuzz_size;
	return buf;
}

int EXPORT Fuzz_Mod_LoadModel( const uint8_t *Data, size_t Size );
int EXPORT Fuzz_Mod_LoadModel( const uint8_t *Data, size_t Size )
{
	model_t mod = { .name = "test", .needload = NL_NEEDS_LOADED };

	Memory_Init();

	host.type = HOST_DEDICATED;
	host.mempool = Mem_AllocPool( "fuzzing pool" );
	fuzz_data = Data;
	fuzz_size = Size;
	refState.draw_surfaces = NULL;

	g_fsapi.LoadFile = Fuzz_LoadFile;

	if( Mod_LoadModel( &mod, false ) && mod.mempool )
		Mem_FreePool( &mod.mempool );

	Mem_FreePool( &host.mempool );

	return 0;
}

#endif // XASH_LLVM_LIBFUZZER
