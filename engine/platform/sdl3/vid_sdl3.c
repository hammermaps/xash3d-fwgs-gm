/*
vid_sdl3 - SDL3 vid component
Copyright (C) 2025 Xash3D FWGS contributors

This program is free software: you can redistribute it and/or modify
it under the terms of the GNU General Public License as published by
the Free Software Foundation, either version 3 of the License, or
(at your option) any later version.

This program is distributed in the hope that it will be useful,
but WITHOUT ANY WARRANTY; without even the implied warranty of
MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
GNU General Public License for more details.
*/

#include "xash3d_types.h"
#include "platform_sdl3.h"
#include "vid_common.h"
#include "ref_common.h"
#include "xash3d_mathlib.h"
#include "common.h"
#include "wrect.h"
#include <SDL3/SDL_system.h>
#include <SDL3/SDL_vulkan.h>

#if XASH_WIN32
#include <windows.h>
#endif // XASH_WIN32

static struct
{
	int prev_width;
	int prev_height;

	// size of the window before it went fullscreen
	int windowed_width;
	int windowed_height;

	vidmode_t *vidmodes;
	int num_vidmodes;
} vid_state = { 640, 480 };

static struct
{
	SDL_Renderer *renderer;
	SDL_Texture *tex;
	int width, height;
	SDL_Surface *win;
} sw;

static void GL_SetupAttributes( ref_safegl_context_t safegl )
{
	SDL_GL_ResetAttributes();

	ref.dllFuncs.GL_SetupAttributes( safegl );
}

#if XASH_WIN32
static qboolean WIN_SetWindowIcon( HICON ico )
{
	HWND hwnd = SDL_GetPointerProperty( SDL_GetWindowProperties( host.hWnd ), SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL );

	if( hwnd )
	{
		SendMessage( hwnd, WM_SETICON, ICON_SMALL, (LONG_PTR)ico );
		SendMessage( hwnd, WM_SETICON, ICON_BIG, (LONG_PTR)ico );
		return true;
	}

	Con_Reportf( S_ERROR "%s: %s\n", __func__, SDL_GetError( ));
	return false;
}
#endif

static void VID_SetWindowIcon( SDL_Window *hWnd )
{
	char iconpath[MAX_STRING];

	Q_strncpy( iconpath, GI->iconpath, sizeof( iconpath ));
	COM_ReplaceExtension( iconpath, ".tga", sizeof( iconpath ));

	rgbdata_t *icon = FS_LoadImage( iconpath, NULL, 0 );

	if( icon )
	{
		SDL_Surface *surface = SDL_CreateSurfaceFrom( icon->width, icon->height, SDL_PIXELFORMAT_RGBA32, icon->buffer, 4 * icon->width );

		if( surface )
		{
			if( !SDL_SetWindowIcon( hWnd, surface ))
				Con_PrintSDLError( "SDL_SetWindowIcon" );

			SDL_DestroySurface( surface );
			FS_FreeImage( icon ); // the surface doesn't have its own pixels
			return;
		}

		Con_PrintSDLError( "SDL_CreateSurfaceFrom" );
		FS_FreeImage( icon );
	}

	// ICO support only for Win32
#if XASH_WIN32
	const char *disk_iconpath = FS_GetDiskPath( GI->iconpath, true );

	if( disk_iconpath )
	{
		int len = MultiByteToWideChar( CP_UTF8, 0, disk_iconpath, -1, NULL, 0 );

		if( len >= 0 )
		{
			wchar_t *path = malloc( len * sizeof( *path ));
			HICON ico;

			MultiByteToWideChar( CP_UTF8, 0, disk_iconpath, -1, path, len );
			ico = (HICON)LoadImageW( NULL, path, IMAGE_ICON, 0, 0, LR_LOADFROMFILE|LR_DEFAULTSIZE );

			free( path );

			if( ico && WIN_SetWindowIcon( ico ))
				return;
		}
	}

	WIN_SetWindowIcon( LoadIcon( GetModuleHandle( NULL ), MAKEINTRESOURCE( 101 )));
#endif
}

static qboolean VID_CreateWindowWithSafeGL( const char *title, SDL_Rect *rect, Uint32 flags )
{
	for( ; glw_state.safe < SAFE_LAST; glw_state.safe++ )
	{
		if( glw_state.safe == SAFE_NOMSAA && !gl_msaa_samples.value )
			continue;

		// choose attributes with select safegl level
		GL_SetupAttributes( glw_state.safe );

		host.hWnd = SDL_CreateWindow( title, rect->w, rect->h, flags );

		if( host.hWnd )
		{
			glw_state.context = SDL_GL_CreateContext( host.hWnd );

			// stop if both the window and its context are usable
			if( glw_state.context && SDL_GL_MakeCurrent( host.hWnd, glw_state.context ))
				return true;
		}

		Con_Printf( S_ERROR "%s: couldn't create '%s' with safegl level %d: %s\n", __func__, title, glw_state.safe, SDL_GetError( ));

		if( glw_state.context )
		{
			SDL_GL_DestroyContext( glw_state.context );
			glw_state.context = NULL;
		}

		if( host.hWnd )
		{
			SDL_DestroyWindow( host.hWnd );
			host.hWnd = NULL;
		}
	}

	return false;
}

void VID_SaveWindowSize( int width, int height )
{
	qboolean maximized = FBitSet( SDL_GetWindowFlags( host.hWnd ), SDL_WINDOW_MAXIMIZED );
	int      render_w;
	int      render_h;

	if( !SDL_GetWindowSizeInPixels( host.hWnd, &render_w, &render_h ))
	{
		render_w = width;
		render_h = height;

		Con_PrintSDLError( "SDL_GetWindowSizeInPixels" );
	}

	VID_SetDisplayTransform( &render_w, &render_h );
	R_SaveVideoMode( width, height, render_w, render_h, maximized );
}

/*
=================
VID_EnterFullscreen

Without a display mode of that size the window covers the whole desktop.
Returns the mode that was really set, WINDOW_MODE_WINDOWED on an error.
=================
*/
static window_mode_t VID_EnterFullscreen( SDL_DisplayID display, int width, int height, window_mode_t window_mode )
{
	SDL_DisplayMode mode;
	const SDL_DisplayMode *want = NULL;

	if( window_mode == WINDOW_MODE_FULLSCREEN )
	{
		if( SDL_GetClosestFullscreenDisplayMode( display, width, height, 0.0f, true, &mode ))
			want = &mode;
		else
			Con_Printf( S_WARN "%s: no display mode for %dx%d, using borderless fullscreen\n", __func__, width, height );
	}

	if( !SDL_SetWindowFullscreenMode( host.hWnd, want ))
	{
		Con_PrintSDLError( "SDL_SetWindowFullscreenMode" );
		return WINDOW_MODE_WINDOWED;
	}

	if( !SDL_SetWindowFullscreen( host.hWnd, true ))
	{
		Con_PrintSDLError( "SDL_SetWindowFullscreen" );
		return WINDOW_MODE_WINDOWED;
	}

	return want ? WINDOW_MODE_FULLSCREEN : WINDOW_MODE_BORDERLESS;
}

static qboolean VID_CreateWindow( const int input_width, const int input_height, window_mode_t *window_mode )
{
	SDL_Rect rect = { SDL_WINDOWPOS_UNDEFINED, SDL_WINDOWPOS_UNDEFINED, input_width, input_height };
	Uint32   flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN; // shown after its mode is set

	// TODO: disabled for Windows for now
#if !XASH_WIN32
	SetBits( flags, SDL_WINDOW_HIGH_PIXEL_DENSITY );
#endif // !XASH_WIN32

	switch( glw_state.context_type )
	{
	case REF_GL:
		SetBits( flags, SDL_WINDOW_OPENGL );
		break;
	case REF_VULKAN:
		SetBits( flags, SDL_WINDOW_VULKAN );
		break;
	default:
		break;
	}

	if( vid_maximized.value )
		SetBits( flags, SDL_WINDOW_MAXIMIZED );

	if( glw_state.context_type == REF_GL )
		VID_CreateWindowWithSafeGL( GI->title, &rect, flags );
	else
		host.hWnd = SDL_CreateWindow( GI->title, rect.w, rect.h, flags );

	if( !host.hWnd )
		return false;

	SDL_SetWindowMinimumSize( host.hWnd, VID_MIN_WIDTH, VID_MIN_HEIGHT );

	VID_SetWindowIcon( host.hWnd );

	if( glw_state.software )
	{
		char cmd[64];

		if( Sys_GetParmFromCmdLine( "-sdl_renderer", cmd ))
		{
			int sdl_renderer = Q_max( -1, Q_atoi( cmd ));

			sw.renderer = SDL_CreateRenderer( host.hWnd, sdl_renderer < 0 ? NULL : SDL_GetRenderDriver( sdl_renderer ));

			if( !sw.renderer )
			{
				Con_Printf( S_ERROR "%s: SDL_CreateRenderer: %s\n", __func__, SDL_GetError( ));
				goto cleanup;
			}

			Con_Printf( "SDL_Renderer %s initialized\n", SDL_GetRendererName( sw.renderer ));
		}
	}

	if( *window_mode != WINDOW_MODE_WINDOWED )
		*window_mode = VID_EnterFullscreen( SDL_GetDisplayForWindow( host.hWnd ), input_width, input_height, *window_mode );

	SDL_ShowWindow( host.hWnd );
	SDL_RaiseWindow( host.hWnd );
	SDL_SyncWindow( host.hWnd ); // the size is only valid after the window manager has answered

	// update window size
	SDL_GetWindowSize( host.hWnd, &rect.w, &rect.h );
	VID_SaveWindowSize( rect.w, rect.h );

	VID_Info_f();

	return true;

cleanup:
	if( sw.renderer )
	{
		SDL_DestroyRenderer( sw.renderer );
		sw.renderer = NULL;
	}

	if( host.hWnd )
	{
		SDL_DestroyWindow( host.hWnd );
		host.hWnd = NULL;
	}

	return false;
}

void VID_Info_f( void )
{
	Uint32 flags = SDL_GetWindowFlags( host.hWnd );
	int    width, height;
	int    render_width, render_height;
	int    x, y;

	SDL_GetWindowSize( host.hWnd, &width, &height );
	SDL_GetWindowSizeInPixels( host.hWnd, &render_width, &render_height );
	SDL_GetWindowPosition( host.hWnd, &x, &y );

	Con_Printf( "Video: " S_GREEN "SDL3" S_DEFAULT "\n" );
	Con_Printf( "Video driver: " S_GREEN "%s" S_DEFAULT "\n", SDL_GetCurrentVideoDriver( ));
	Con_Printf( "Window size: " S_GREEN "%dx%d" S_DEFAULT " (" S_YELLOW "real %dx%d" S_DEFAULT ")\n", width, height, render_width, render_height );
	Con_Printf( "Window position: " S_GREEN "%dx%d" S_DEFAULT "\n", x, y );
	Con_Printf( "Window mode: %s" S_DEFAULT "\n",
		    FBitSet( flags, SDL_WINDOW_FULLSCREEN ) ? S_YELLOW "fullscreen"
		    : S_CYAN "windowed" );
	Con_Printf( "Window bordered: %s" S_DEFAULT "\n", FBitSet( flags, SDL_WINDOW_BORDERLESS ) ? S_RED "false" : S_GREEN "true" );
	Con_Printf( "Window resizable: %s" S_DEFAULT "\n", FBitSet( flags, SDL_WINDOW_RESIZABLE ) ? S_GREEN "true" : S_RED "false" );
	Con_Printf( "Window maximized: %s" S_DEFAULT "\n", FBitSet( flags, SDL_WINDOW_MAXIMIZED ) ? S_GREEN "true" : S_RED "false" );

	SDL_DisplayID display_id = SDL_GetDisplayForWindow( host.hWnd );
	if( display_id )
		Con_Printf( "Window display: " S_GREEN "%u" S_DEFAULT "\n", display_id );
	else
		Con_Printf( "Window display: " S_RED "fail: " S_DEFAULT "%s\n", SDL_GetError( ));

	const SDL_DisplayMode *dm = SDL_GetWindowFullscreenMode( host.hWnd );
	if( dm )
		Con_Printf( "Window display mode: " S_GREEN "%dx%d@%f" S_DEFAULT "\n", dm->w, dm->h, dm->refresh_rate );
	else
		Con_Printf( "Window display mode: " S_GREEN "desktop" S_DEFAULT "\n" );
}

static void R_InitVideoModes( void )
{
	SDL_DisplayID   display = SDL_GetDisplayForWindow( host.hWnd );
	int count;
	SDL_DisplayMode **modes = SDL_GetFullscreenDisplayModes( display, &count );

	if( !modes )
	{
		Con_PrintSDLError( "SDL_GetFullscreenDisplayModes" );
		return;
	}

	vid_state.num_vidmodes = 0;
	vid_state.vidmodes = Mem_Malloc( host.mempool, count * sizeof( *vid_state.vidmodes ));

	for( int i = 0; i < count; i++ )
	{
		int w = modes[i]->w;
		int h = modes[i]->h;

		if( w < VID_MIN_WIDTH || h < VID_MIN_HEIGHT )
			continue;

		int j;

		for( j = 0; j < vid_state.num_vidmodes; j++ )
		{
			if( w == vid_state.vidmodes[j].width && h == vid_state.vidmodes[j].height )
				break;
		}

		if( j != vid_state.num_vidmodes )
			continue;

		j = vid_state.num_vidmodes++;

		vid_state.vidmodes[j].width = w;
		vid_state.vidmodes[j].height = h;

		char buf[MAX_VA_STRING];
		Q_snprintf( buf, sizeof( buf ), "%dx%d", w, h );

		vid_state.vidmodes[j].desc = copystring( buf );
	}

	SDL_free( modes );
}

static void R_FreeVideoModes( void )
{
	if( !vid_state.vidmodes )
		return;

	for( int i = 0; i < vid_state.num_vidmodes; i++ )
		Mem_Free( (char*)vid_state.vidmodes[i].desc );
	Mem_Free( vid_state.vidmodes );

	vid_state.vidmodes = NULL;
	vid_state.num_vidmodes = 0;
}

void Platform_Minimize_f( void )
{
	if( host.hWnd )
		SDL_MinimizeWindow( host.hWnd );
}

platform_orientation_t Platform_GetDisplayOrientation( void )
{
	if( host.hWnd )
	{
		SDL_DisplayID display_id = SDL_GetDisplayForWindow( host.hWnd );
		if( display_id )
		{
			switch( SDL_GetCurrentDisplayOrientation( display_id ))
			{
			case SDL_ORIENTATION_LANDSCAPE:
				return ORIENTATION_LANDSCAPE;
			case SDL_ORIENTATION_LANDSCAPE_FLIPPED:
				return ORIENTATION_LANDSCAPE_FLIPPED;
			case SDL_ORIENTATION_PORTRAIT:
				return ORIENTATION_PORTRAIT;
			case SDL_ORIENTATION_PORTRAIT_FLIPPED:
				return ORIENTATION_PORTRAIT_FLIPPED;
			default:
				return ORIENTATION_UNKNOWN;
			}
		}
	}

	return ORIENTATION_UNKNOWN;
}

void GL_UpdateSwapInterval( void )
{
	if( glw_state.context_type != REF_GL )
		return;

	if( FBitSet( gl_vsync.flags, FCVAR_CHANGED ))
	{
		ClearBits( gl_vsync.flags, FCVAR_CHANGED );

		if( !SDL_GL_SetSwapInterval( gl_vsync.value ))
			Con_PrintSDLError( "SDL_GL_SetSwapInterval" );
	}
}

int XVK_GetInstanceExtensions( unsigned int count, const char **pNames )
{
	Uint32 num_extensions = 0;
	const char * const *extensions = SDL_Vulkan_GetInstanceExtensions( &num_extensions );

	if( !extensions )
	{
		Con_Reportf( S_ERROR "Couldn't get Vulkan extensions: %s\n", SDL_GetError( ));
		return -1;
	}

	if( pNames )
	{
		for( Uint32 i = 0; i < num_extensions && i < count; i++ )
			pNames[i] = extensions[i];
	}

	return (int)num_extensions;
}

void *XVK_GetVkGetInstanceProcAddr( void )
{
	return (void *)SDL_Vulkan_GetVkGetInstanceProcAddr( );
}

VkSurfaceKHR XVK_CreateSurface( VkInstance instance )
{
	VkSurfaceKHR surface = 0;

	if( !SDL_Vulkan_CreateSurface( host.hWnd, instance, NULL, &surface ))
	{
		Con_Reportf( S_ERROR "Couldn't create Vulkan surface: %s\n", SDL_GetError( ));
		return 0;
	}

	return surface;
}

qboolean R_Init_Video( ref_graphic_apis_t type )
{
	qboolean retval = false;
	const SDL_DisplayMode *display_mode = SDL_GetCurrentDisplayMode( SDL_GetPrimaryDisplay( ));

	if( display_mode )
		refState.desktopBitsPixel = SDL_BITSPERPIXEL( display_mode->format );

	if( Sys_CheckParm( "-egl" ))
		Con_Printf( S_WARN "%s: -egl option is deprecated\n", __func__ );

	glw_state.context_type = type;

	switch( type )
	{
	case REF_SOFTWARE:
		glw_state.software = true;
		break;
	case REF_VULKAN:
		break;
	case REF_GL:
	{
		string safe;

		if( !glw_state.safe && Sys_GetParmFromCmdLine( "-safegl", safe ))
			glw_state.safe = bound( SAFE_NO, Q_atoi( safe ), SAFE_DONTCARE );

		if( !SDL_GL_LoadLibrary( NULL ))
		{
			Con_Reportf( S_ERROR "Couldn't initialize OpenGL: %s\n", SDL_GetError( ));
			return false;
		}

		break;
	}
	default:
		Host_Error( "Can't initialize unknown context type %d!\n", type );
		break;
	}

	retval = VID_SetMode();
	if( !retval )
		return false;

	switch( type )
	{
	case REF_SOFTWARE:
	case REF_D3D:
	case REF_VULKAN:
		break;
	case REF_GL:
		ref.dllFuncs.GL_InitExtensions();
		break;
	}

	R_InitVideoModes();

	host.renderinfo_changed = false;

	return true;
}

void R_Free_Video( void )
{
	if( sw.renderer )
	{
		SDL_DestroyRenderer( sw.renderer ); // with its texture
		sw.renderer = NULL;
		sw.tex = NULL;
	}

	if( glw_state.context )
	{
		SDL_GL_DestroyContext( glw_state.context );
		glw_state.context = NULL;
	}

	if( host.hWnd )
	{
		SDL_DestroyWindow( host.hWnd );
		host.hWnd = NULL;
	}

	refState.window_mode = WINDOW_MODE_WINDOWED;

	R_FreeVideoModes();

	ref.dllFuncs.GL_ClearExtensions();
}

int GL_SetAttribute( int attr, int val )
{
	switch( attr )
	{
#define MAP_REF_API_ATTRIBUTE_TO_SDL( name ) case REF_ ## name: return SDL_GL_SetAttribute( SDL_ ## name, val ) ? 0 : -1;
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_RED_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_GREEN_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_BLUE_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_ALPHA_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_DOUBLEBUFFER );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_DEPTH_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_STENCIL_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_MULTISAMPLEBUFFERS );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_MULTISAMPLESAMPLES );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_ACCELERATED_VISUAL );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_MAJOR_VERSION );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_MINOR_VERSION );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_FLAGS );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_SHARE_WITH_CURRENT_CONTEXT );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_FRAMEBUFFER_SRGB_CAPABLE );
	case REF_GL_CONTEXT_PROFILE_MASK:
#if !XASH_WIN32
		if( val == REF_GL_CONTEXT_PROFILE_ES )
		{
			SDL_SetHint( SDL_HINT_OPENGL_ES_DRIVER, "1" );
			SDL_SetHint( SDL_HINT_VIDEO_FORCE_EGL, "1" );
		}
#endif
		return SDL_GL_SetAttribute( SDL_GL_CONTEXT_PROFILE_MASK, val ) ? 0 : -1;
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_RELEASE_BEHAVIOR );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_RESET_NOTIFICATION );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_NO_ERROR );
#undef MAP_REF_API_ATTRIBUTE_TO_SDL
	}

	return -1;
}

int GL_GetAttribute( int attr, int *val )
{
	switch( attr )
	{
#define MAP_REF_API_ATTRIBUTE_TO_SDL( name ) case REF_ ## name: return SDL_GL_GetAttribute( SDL_ ## name, val ) ? 0 : -1;
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_RED_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_GREEN_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_BLUE_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_ALPHA_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_DOUBLEBUFFER );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_DEPTH_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_STENCIL_SIZE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_MULTISAMPLEBUFFERS );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_MULTISAMPLESAMPLES );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_ACCELERATED_VISUAL );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_MAJOR_VERSION );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_MINOR_VERSION );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_FLAGS );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_SHARE_WITH_CURRENT_CONTEXT );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_FRAMEBUFFER_SRGB_CAPABLE );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_PROFILE_MASK );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_RELEASE_BEHAVIOR );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_RESET_NOTIFICATION );
	MAP_REF_API_ATTRIBUTE_TO_SDL( GL_CONTEXT_NO_ERROR );
#undef MAP_REF_API_ATTRIBUTE_TO_SDL
	}

	return 0;
}

void GL_SwapBuffers( void )
{
	SDL_GL_SwapWindow( host.hWnd );
}

void *GL_GetProcAddress( const char *name )
{
	void *func = SDL_GL_GetProcAddress( name );

	if( !func )
	{
		Con_Reportf( S_ERROR "%s failed for %s\n", __func__, name );
	}

	return func;
}

qboolean SW_CreateBuffer( int width, int height, uint *stride, uint *bpp, uint *r, uint *g, uint *b )
{
	sw.width = width;
	sw.height = height;

	if( sw.renderer )
	{
		SDL_PixelFormat format = SDL_GetWindowPixelFormat( host.hWnd );
		SDL_SetRenderLogicalPresentation( sw.renderer, refState.width, refState.height, SDL_LOGICAL_PRESENTATION_LETTERBOX );

		if( sw.tex )
		{
			SDL_DestroyTexture( sw.tex );
			sw.tex = NULL;
		}

		// guess
		if( format == SDL_PIXELFORMAT_UNKNOWN )
		{
			if( refState.desktopBitsPixel == 16 )
				format = SDL_PIXELFORMAT_RGB565;
			else
				format = SDL_PIXELFORMAT_RGBA8888;
		}

		// we can only copy fast 16 or 32 bits
		// SDL_Renderer does not allow zero-copy, so 24 bits will be ineffective
		if( SDL_BYTESPERPIXEL( format ) != 2 && SDL_BYTESPERPIXEL( format ) != 4 )
			format = SDL_PIXELFORMAT_RGBA8888;

		sw.tex = SDL_CreateTexture( sw.renderer, format, SDL_TEXTUREACCESS_STREAMING, width, height );

		// fallback
		if( !sw.tex && format != SDL_PIXELFORMAT_RGBA8888 )
		{
			format = SDL_PIXELFORMAT_RGBA8888;
			sw.tex = SDL_CreateTexture( sw.renderer, format, SDL_TEXTUREACCESS_STREAMING, width, height );
		}

		if( !sw.tex )
		{
			SDL_DestroyRenderer( sw.renderer );
			sw.renderer = NULL;
		}
		else
		{
			void *pixels;
			int pitch;

			if( SDL_LockTexture( sw.tex, NULL, &pixels, &pitch ))
			{
				// lock successfull, release
				SDL_UnlockTexture( sw.tex );

				// enough for building blitter tables
				int bits;
				uint amask;
				SDL_GetMasksForPixelFormat( format, &bits, r, g, b, &amask );
				*bpp = SDL_BYTESPERPIXEL( format );
				*stride = pitch / *bpp;

				return true;
			}

			// fallback to surf
			SDL_DestroyTexture( sw.tex );
			sw.tex = NULL;
			SDL_DestroyRenderer( sw.renderer );
			sw.renderer = NULL;
		}
	}

	if( !sw.renderer )
	{
		sw.win = SDL_GetWindowSurface( host.hWnd );

		// sdl will create renderer if hw framebuffer unavailiable, so cannot fallback here
		// if it is failed, it is not possible to draw with SDL in REF_SOFTWARE mode
		if( !sw.win )
		{
			Sys_Warn( "failed to initialize software output, try running with -glblit flag" );
			return false;
		}

		const SDL_PixelFormatDetails *details = SDL_GetPixelFormatDetails( sw.win->format );

		if( !details )
		{
			Sys_Warn( "failed to initialize software output, try running with -glblit flag" );
			return false;
		}

		*bpp = details->bytes_per_pixel;
		*r = details->Rmask;
		*g = details->Gmask;
		*b = details->Bmask;
		*stride = sw.win->pitch / details->bytes_per_pixel;

		return true;
	}

	// we can't create ref_soft buffer
	return false;
}

void *SW_LockBuffer( void )
{
	if( sw.renderer )
	{
		void *pixels;
		int stride;

		if( !SDL_LockTexture( sw.tex, NULL, &pixels, &stride ))
			Sys_Error( "%s: %s", __func__, SDL_GetError( ));
		return pixels;
	}

	// ensure it not changed (do we really need this?)
	sw.win = SDL_GetWindowSurface( host.hWnd );

	// prevent buffer overrun
	if( !sw.win || sw.win->w < sw.width || sw.win->h < sw.height  )
		return NULL;

	// real window pixels (x11 shm region, dma buffer, etc)
	// or SDL_Renderer texture if not supported
	SDL_LockSurface( sw.win );
	return sw.win->pixels;
}

void SW_UnlockBuffer( void )
{
	if( sw.renderer )
	{
		SDL_FRect src =
		{
			.w = sw.width,
			.h = sw.height,
		};
		SDL_FRect dst = src;
		SDL_UnlockTexture( sw.tex );

		SDL_SetTextureBlendMode( sw.tex, SDL_BLENDMODE_NONE );

		SDL_RenderTexture( sw.renderer, sw.tex, &src, &dst );
		SDL_RenderPresent( sw.renderer );

		return;
	}

	// already blitted
	SDL_UnlockSurface( sw.win );

	SDL_UpdateWindowSurface( host.hWnd );
}

ref_window_type_t R_GetWindowHandle( void **handle, ref_window_type_t type )
{
	if( type == REF_WINDOW_TYPE_SDL3 )
	{
		if( handle )
			*handle = host.hWnd;
		return REF_WINDOW_TYPE_SDL3;
	}

	if( type == REF_WINDOW_TYPE_SDL2 )
		return REF_WINDOW_TYPE_NULL;

	const char *driver = SDL_GetCurrentVideoDriver();

	if( !driver )
	{
		Con_PrintSDLError( "SDL_GetCurrentVideoDriver" );
		return REF_WINDOW_TYPE_NULL;
	}

	SDL_PropertiesID pid = SDL_GetWindowProperties( host.hWnd );

	if( !pid )
	{
		Con_PrintSDLError( "SDL_GetWindowProperties" );
		return REF_WINDOW_TYPE_NULL;
	}

	if( !Q_strcmp( driver, "windows" ))
	{
		if( !type || type == REF_WINDOW_TYPE_WIN32 )
		{
			if( handle )
				*handle = SDL_GetPointerProperty( pid, SDL_PROP_WINDOW_WIN32_HWND_POINTER, NULL );
			return REF_WINDOW_TYPE_WIN32;
		}
	}
	else if( !Q_strcmp( driver, "x11" ))
	{
		if( !type || type == REF_WINDOW_TYPE_X11 )
		{
			if( handle )
				*handle = (void *)(uintptr_t)SDL_GetNumberProperty( pid, SDL_PROP_WINDOW_X11_WINDOW_NUMBER, 0 );
			return REF_WINDOW_TYPE_X11;
		}
	}
	else if( !Q_strcmp( driver, "wayland" ))
	{
		if( !type || type == REF_WINDOW_TYPE_WAYLAND )
		{
			if( handle )
				*handle = SDL_GetPointerProperty( pid, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL );
			return REF_WINDOW_TYPE_WAYLAND;
		}
	}
	else if( !Q_strcmp( driver, "cocoa" ))
	{
		if( !type || type == REF_WINDOW_TYPE_MACOS )
		{
			if( handle )
				*handle = SDL_GetPointerProperty( pid, SDL_PROP_WINDOW_COCOA_WINDOW_POINTER, NULL );
			return REF_WINDOW_TYPE_MACOS;
		}
	}

	if( handle )
		*handle = NULL;
	return REF_WINDOW_TYPE_NULL;
}

int R_MaxVideoModes( void )
{
	return vid_state.num_vidmodes;
}

struct vidmode_s *R_GetVideoMode( int num )
{
	if( !vid_state.vidmodes || num < 0 || num >= R_MaxVideoModes( ))
		return NULL;

	return &vid_state.vidmodes[num];
}

qboolean VID_SetMode( void )
{
	int screen_width = Cvar_VariableInteger( "width" );
	int screen_height = Cvar_VariableInteger( "height" );

	if( screen_width < VID_MIN_WIDTH || screen_height < VID_MIN_HEIGHT )
	{
		// first start, nothing is saved yet
#if defined( DEFAULT_MODE_WIDTH ) && defined( DEFAULT_MODE_HEIGHT )
		screen_width = DEFAULT_MODE_WIDTH;
		screen_height = DEFAULT_MODE_HEIGHT;
#else
		const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode( SDL_GetPrimaryDisplay( ));

		screen_width = mode ? mode->w : vid_state.prev_width;
		screen_height = mode ? mode->h : vid_state.prev_height;
#endif
	}

#if XASH_MOBILE_PLATFORM
	if( Q_strcmp( vid_fullscreen.string, DEFAULT_FULLSCREEN ))
	{
		Cvar_DirectSet( &vid_fullscreen, DEFAULT_FULLSCREEN );
		Con_Reportf( S_ERROR "%s: windowed unavailable on this platform\n", __func__ );
	}
#endif

	window_mode_t window_mode = bound( 0, vid_fullscreen.value, WINDOW_MODE_COUNT - 1 );
	SetBits( gl_vsync.flags, FCVAR_CHANGED );

	rserr_t err = R_ChangeDisplaySettings( screen_width, screen_height, window_mode );

	switch( err )
	{
	case rserr_ok:
		vid_state.prev_width = screen_width;
		vid_state.prev_height = screen_height;

		return true;
		break;
	case rserr_invalid_fullscreen:
		Cvar_DirectSetValue( &vid_fullscreen, WINDOW_MODE_WINDOWED );
		Sys_Warn( "%s: fullscreen unavailable in this mode!", __func__ );

		// try same but windowed
		err = R_ChangeDisplaySettings( screen_width, screen_height, WINDOW_MODE_WINDOWED );
		if( err == rserr_ok )
			return true;
		break;
	case rserr_invalid_mode:
		Sys_Warn( "%s: invalid mode, engine will run in %dx%d", __func__, vid_state.prev_width, vid_state.prev_height );
		break;
	default:
		Sys_Warn( "%s: unknown error, engine will revert to %dx%d", __func__, vid_state.prev_width, vid_state.prev_height );
		break;
	}

	// revert to last successful mode
	err = R_ChangeDisplaySettings( vid_state.prev_width, vid_state.prev_height, WINDOW_MODE_WINDOWED );
	if( err != rserr_ok )
	{
		Sys_Warn( "%s: could not revert to safe mode!", __func__ );
		return false;
	}

	return true;
}

static qboolean VID_GetDisplayBounds( SDL_DisplayID display_id, SDL_Window *hWnd, SDL_Rect *rect )
{
	if( !SDL_GetDisplayUsableBounds( display_id, rect ))
	{
		memset( rect, 0, sizeof( *rect ));
		return false;
	}

	wrect_t wrc = { 0 };
	if( hWnd )
	{
		SDL_GetWindowBordersSize( hWnd, &wrc.top, &wrc.left, &wrc.bottom, &wrc.right );
	}
	else
	{
#if XASH_WIN32
		wrc.left = GetSystemMetrics( SM_CYSIZEFRAME );
		wrc.right = wrc.bottom = wrc.left;
		wrc.top = GetSystemMetrics( SM_CYSMCAPTION ) + wrc.left;
#endif // XASH_WIN32
	}

	rect->x += wrc.left + wrc.right;
	rect->y += wrc.top + wrc.bottom;
	rect->w -= ( wrc.left + wrc.right ) * 2;
	rect->h -= ( wrc.top + wrc.bottom ) * 2;

	return true;
}

static rserr_t VID_SetScreenResolution( int width, int height, window_mode_t *window_mode )
{
	const SDL_DisplayID display_id = SDL_GetDisplayForWindow( host.hWnd );
	int out_width, out_height;

	if( refState.window_mode == WINDOW_MODE_WINDOWED && *window_mode != WINDOW_MODE_WINDOWED )
	{
		SDL_GetWindowSize( host.hWnd, &vid_state.windowed_width, &vid_state.windowed_height );
	}
	else if( refState.window_mode != WINDOW_MODE_WINDOWED && *window_mode == WINDOW_MODE_WINDOWED && vid_state.windowed_width )
	{
		// only if no other size was chosen together with the mode
		SDL_GetWindowSize( host.hWnd, &out_width, &out_height );

		if( width == out_width && height == out_height )
		{
			width = vid_state.windowed_width;
			height = vid_state.windowed_height;
		}
	}

	switch( *window_mode )
	{
	case WINDOW_MODE_BORDERLESS:
	case WINDOW_MODE_FULLSCREEN:
		*window_mode = VID_EnterFullscreen( display_id, width, height, *window_mode );

		if( *window_mode == WINDOW_MODE_WINDOWED )
			return rserr_invalid_fullscreen;
		break;
	case WINDOW_MODE_WINDOWED:
		if( !SDL_SetWindowFullscreen( host.hWnd, false ))
		{
			Con_PrintSDLError( "SDL_SetWindowFullscreen" );

			// TODO: appropriate error type when going back from fullscreen to windowed?
			return rserr_unknown;
		}

		// otherwise the size below would belong to the fullscreen window
		SDL_SyncWindow( host.hWnd );

		SDL_SetWindowResizable( host.hWnd, true );
		SDL_SetWindowBordered( host.hWnd, true );

		if( !FBitSet( SDL_GetWindowFlags( host.hWnd ), SDL_WINDOW_MAXIMIZED ))
		{
			const SDL_DisplayMode *dm;
			qboolean center_window = false;

			if(( dm = SDL_GetDesktopDisplayMode( display_id )) != NULL && width >= dm->w && height >= dm->h )
			{
				SDL_SetWindowSize( host.hWnd, dm->w, dm->h );
				// Con_Printf( "%s: activating fake fullscreen mode\n", __func__ );
				center_window = true;
			}
			else
			{
				SDL_SetWindowSize( host.hWnd, width, height );

				SDL_Rect r;
				if( VID_GetDisplayBounds( display_id, host.hWnd, &r ))
				{
					int x, y;
					SDL_GetWindowPosition( host.hWnd, &x, &y );

					if( x <= r.x || y <= r.y )
						center_window = true;
				}
			}

			if( center_window )
				SDL_SetWindowPosition( host.hWnd, SDL_WINDOWPOS_CENTERED_DISPLAY( display_id ), SDL_WINDOWPOS_CENTERED_DISPLAY( display_id ));
		}

		break;
	default:
		Con_Printf( S_WARN "%s: got invalid mode %d", __func__, *window_mode );
	}

	SDL_SyncWindow( host.hWnd );

	SDL_GetWindowSize( host.hWnd, &out_width, &out_height );

	Con_Printf( "%s: Setting video mode to %dx%d %s\n", __func__, out_width, out_height,
		    *window_mode == WINDOW_MODE_BORDERLESS ? "borderless"
		    : *window_mode == WINDOW_MODE_FULLSCREEN ? "fullscreen" : "windowed" );

	VID_SaveWindowSize( out_width, out_height );

	// set icon that could've been lost after changing modes
	VID_SetWindowIcon( host.hWnd );

	return rserr_ok;
}

rserr_t R_ChangeDisplaySettings( int width, int height, window_mode_t window_mode )
{
	rserr_t err;

	if( !host.hWnd )
	{
		// create window if not exists
		if( !VID_CreateWindow( width, height, &window_mode ))
			return rserr_invalid_mode;
	}
	else
	{
		err = VID_SetScreenResolution( width, height, &window_mode );
		if( err != rserr_ok )
			return err;
	}

	const SDL_DisplayMode *display_mode = SDL_GetWindowFullscreenMode( host.hWnd );

	if( !display_mode )
		display_mode = SDL_GetCurrentDisplayMode( SDL_GetDisplayForWindow( host.hWnd ));

	if( display_mode )
		refState.desktopBitsPixel = SDL_BITSPERPIXEL( display_mode->format );

	refState.window_mode = window_mode;

	// show what was really set, without asking for another change
	if( (int)vid_fullscreen.value != window_mode )
	{
		Cvar_DirectSetValue( &vid_fullscreen, window_mode );
		host.renderinfo_changed = false;
	}

	return rserr_ok;
}

void Platform_GetWindowInsets( void *window, float insets[4] )
{
	SDL_Rect safe;
	int width, height;

	insets[0] = insets[1] = insets[2] = insets[3] = 0.0f;
	if( !window || !SDL_GetWindowSize( window, &width, &height ) || width <= 0 || height <= 0 )
		return;
	if( !SDL_GetWindowSafeArea( window, &safe ) || safe.w <= 0 || safe.h <= 0 )
		return;

	insets[0] = (float)safe.x / width;
	insets[1] = (float)safe.y / height;
	insets[2] = (float)( width - safe.x - safe.w ) / width;
	insets[3] = (float)( height - safe.y - safe.h ) / height;
}
