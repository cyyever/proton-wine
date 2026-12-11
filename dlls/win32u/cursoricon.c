/*
 * Cursor and icon support
 *
 * Copyright 1995 Alexandre Julliard
 * Copyright 1996 Martin Von Loewis
 * Copyright 1997 Alex Korobka
 * Copyright 1998 Turchanov Sergey
 * Copyright 2007 Henri Verbeet
 * Copyright 2009 Vincent Povirk for CodeWeavers
 * Copyright 2016 Dmitry Timoshkov
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#if 0
#pragma makedep unix
#endif

#include <assert.h>
#include <pthread.h>
#include "ntgdi_private.h"
#include "ntuser_private.h"
#include "wine/server.h"
#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(cursor);
WINE_DECLARE_DEBUG_CHANNEL(icon);

struct cursoricon_object
{
    HICON                   handle;     /* cursor full handle */
    struct list             entry;      /* entry in shared icons list */
    struct free_icon_params params;     /* opaque params used by 16-bit code */
    UNICODE_STRING          module;     /* module for icons loaded from resources */
    WCHAR                  *resname;    /* resource name for icons loaded from resources */
    HRSRC                   rsrc;       /* resource for shared icons */
    BOOL                    is_shared;  /* whether this object is shared */
    BOOL                    is_icon;    /* whether icon or cursor */
    BOOL                    is_ani;     /* whether this object is a static cursor or an animated cursor */
    BOOL                    published;  /* whether the image was published to the server */
    UINT                    delay;      /* delay between this frame and the next (in jiffies) */
    union
    {
        struct cursoricon_frame  frame; /* frame-specific icon data */
        struct
        {
            UINT  num_frames;           /* number of frames in the icon/cursor */
            UINT  num_steps;            /* number of sequence steps in the icon/cursor */
            HICON *frames;              /* list of animated cursor frames */
        } ani;
    };
};

static struct list icon_cache = LIST_INIT( icon_cache );

static struct cursoricon_object *get_icon_ptr( HICON handle )
{
    struct cursoricon_object *obj = get_user_handle_ptr( handle, NTUSER_OBJ_ICON );
    if (obj == OBJ_OTHER_PROCESS)
    {
        WARN( "icon handle %p from other process\n", handle );
        obj = NULL;
    }
    return obj;
}

static BOOL free_icon_handle( HICON handle );

/* Cursors are per-process user objects, but the cursor shown over a window may
 * be set by a thread of another process sharing its input (for instance an
 * embedded browser process). The owner publishes a serialized copy of the
 * cursor to the server when it is set, and the process receiving
 * WM_WINE_SETCURSOR rebuilds a local proxy cursor for its display driver. */

#define CURSOR_IMAGE_VERSION 1
#define MAX_CURSOR_IMAGE_SIZE (16 * 1024 * 1024)
#define MAX_FOREIGN_CURSORS 32

struct cursor_image_bitmap
{
    INT  width;
    INT  height;
    UINT planes;
    UINT bpp;
    UINT size;      /* size of the bitmap bits, 0 if there is no bitmap */
};

struct cursor_image_frame
{
    UINT  width;
    UINT  height;
    INT   hotspot_x;
    INT   hotspot_y;
    UINT  delay;
    struct cursor_image_bitmap color;
    struct cursor_image_bitmap alpha;
    struct cursor_image_bitmap mask;
};

struct cursor_image_header
{
    UINT  version;
    UINT  is_icon;
    UINT  num_steps;    /* 0 for a static cursor */
    UINT  delay;
    UINT  module_size;  /* size of the module name in bytes */
    UINT  resname_size; /* size of the resource name in bytes, 0 for an integer resource */
    UINT  resname_id;   /* integer resource id */
    UINT  has_resname;
    /* followed by frames, module name, resource name and bitmap bits */
};

struct foreign_cursor
{
    struct list entry;
    HCURSOR     foreign;
    HCURSOR     local;
};

static struct list foreign_cursors = LIST_INIT( foreign_cursors );
static unsigned int foreign_cursor_count;
static pthread_mutex_t foreign_cursor_lock = PTHREAD_MUTEX_INITIALIZER;

static BOOL describe_cursor_bitmap( HBITMAP bitmap, struct cursor_image_bitmap *desc )
{
    BITMAP bm;

    memset( desc, 0, sizeof(*desc) );
    if (!bitmap) return TRUE;
    if (!NtGdiExtGetObjectW( bitmap, sizeof(bm), &bm )) return FALSE;
    if (bm.bmWidth <= 0 || bm.bmHeight <= 0 || bm.bmWidthBytes <= 0) return FALSE;
    if ((size_t)bm.bmWidthBytes * bm.bmHeight > MAX_CURSOR_IMAGE_SIZE) return FALSE;
    desc->width  = bm.bmWidth;
    desc->height = bm.bmHeight;
    desc->planes = bm.bmPlanes;
    desc->bpp    = bm.bmBitsPixel;
    desc->size   = bm.bmWidthBytes * bm.bmHeight;
    return TRUE;
}

static BOOL describe_cursor_frame( const struct cursoricon_object *frame_obj, UINT delay,
                                   struct cursor_image_frame *frame, size_t *bits_size )
{
    frame->width     = frame_obj->frame.width;
    frame->height    = frame_obj->frame.height;
    frame->hotspot_x = frame_obj->frame.hotspot.x;
    frame->hotspot_y = frame_obj->frame.hotspot.y;
    frame->delay     = delay;
    if (!describe_cursor_bitmap( frame_obj->frame.color, &frame->color ) ||
        !describe_cursor_bitmap( frame_obj->frame.alpha, &frame->alpha ) ||
        !describe_cursor_bitmap( frame_obj->frame.mask, &frame->mask ) || !frame->mask.size)
        return FALSE;
    *bits_size += frame->color.size + frame->alpha.size + frame->mask.size;
    return *bits_size <= MAX_CURSOR_IMAGE_SIZE;
}

static char *copy_cursor_bitmap_bits( HBITMAP bitmap, const struct cursor_image_bitmap *desc, char *ptr )
{
    if (!desc->size) return ptr;
    if (NtGdiGetBitmapBits( bitmap, desc->size, ptr ) != desc->size) return NULL;
    return ptr + desc->size;
}

/* serialize a cursor owned by the current process; must be called with the object locked */
static void *serialize_cursor_image( struct cursoricon_object *obj, size_t *ret_size )
{
    struct cursoricon_object *frame_objs[256];
    struct cursor_image_header header = {0};
    struct cursor_image_frame *frames;
    UINT i, count = obj->is_ani ? obj->ani.num_steps : 1;
    size_t bits_size = 0, size;
    char *data = NULL, *ptr;

    if (!count || count > ARRAY_SIZE(frame_objs)) return NULL;
    if (!(frames = calloc( count, sizeof(*frames) ))) return NULL;

    for (i = 0; i < count; i++)
    {
        frame_objs[i] = obj->is_ani ? get_icon_ptr( obj->ani.frames[i] ) : obj;
        if (!frame_objs[i] ||
            !describe_cursor_frame( frame_objs[i], obj->is_ani ? frame_objs[i]->delay : 0,
                                    &frames[i], &bits_size ))
        {
            count = i + !!frame_objs[i];
            goto done;
        }
    }

    header.version   = CURSOR_IMAGE_VERSION;
    header.is_icon   = obj->is_icon;
    header.num_steps = obj->is_ani ? count : 0;
    header.delay     = obj->delay;
    if (obj->module.Length)
    {
        header.module_size = obj->module.Length;
        if (IS_INTRESOURCE( obj->resname ))
        {
            header.has_resname = !!obj->resname;
            header.resname_id  = LOWORD( obj->resname );
        }
        else
        {
            header.has_resname  = TRUE;
            header.resname_size = lstrlenW( obj->resname ) * sizeof(WCHAR);
        }
    }

    size = sizeof(header) + count * sizeof(*frames) + header.module_size + header.resname_size + bits_size;
    if (size > MAX_CURSOR_IMAGE_SIZE || !(data = malloc( size ))) goto done;

    ptr = data;
    memcpy( ptr, &header, sizeof(header) );
    ptr += sizeof(header);
    memcpy( ptr, frames, count * sizeof(*frames) );
    ptr += count * sizeof(*frames);
    memcpy( ptr, obj->module.Buffer, header.module_size );
    ptr += header.module_size;
    memcpy( ptr, obj->resname, header.resname_size );
    ptr += header.resname_size;
    for (i = 0; i < count && ptr; i++)
    {
        if ((ptr = copy_cursor_bitmap_bits( frame_objs[i]->frame.color, &frames[i].color, ptr )) &&
            (ptr = copy_cursor_bitmap_bits( frame_objs[i]->frame.alpha, &frames[i].alpha, ptr )))
            ptr = copy_cursor_bitmap_bits( frame_objs[i]->frame.mask, &frames[i].mask, ptr );
    }
    if (ptr) *ret_size = size;
    else
    {
        free( data );
        data = NULL;
    }

done:
    if (obj->is_ani)
        for (i = 0; i < count; i++) if (frame_objs[i]) release_user_handle_ptr( frame_objs[i] );
    free( frames );
    return data;
}

static void publish_cursor_image( HCURSOR cursor )
{
    struct cursoricon_object *obj;
    size_t size = 0;
    void *data;

    if (!(obj = get_user_handle_ptr( cursor, NTUSER_OBJ_ICON )) || obj == OBJ_OTHER_PROCESS) return;
    if (obj->published || (!obj->is_ani && !obj->frame.width))
    {
        release_user_handle_ptr( obj );
        return;
    }
    data = serialize_cursor_image( obj, &size );
    obj->published = TRUE;
    release_user_handle_ptr( obj );

    if (!data)
    {
        WARN( "failed to serialize cursor %p\n", cursor );
        return;
    }
    SERVER_START_REQ( set_cursor_image )
    {
        req->handle = wine_server_user_handle( cursor );
        wine_server_add_data( req, data, size );
        if (wine_server_call( req )) WARN( "failed to publish cursor %p\n", cursor );
    }
    SERVER_END_REQ;
    free( data );
}

static void *fetch_cursor_image( HCURSOR cursor, size_t *ret_size )
{
    data_size_t size = 4096, total = 0;
    void *data = NULL;
    NTSTATUS status;

    for (;;)
    {
        free( data );
        if (!(data = malloc( size ))) return NULL;
        SERVER_START_REQ( get_cursor_image )
        {
            req->handle = wine_server_user_handle( cursor );
            wine_server_set_reply( req, data, size );
            if (!(status = wine_server_call( req ))) total = reply->total;
        }
        SERVER_END_REQ;
        if (status || total > MAX_CURSOR_IMAGE_SIZE)
        {
            free( data );
            return NULL;
        }
        if (total <= size) break;
        size = total;
    }
    *ret_size = total;
    return data;
}

static HBITMAP create_cursor_bitmap( const struct cursor_image_bitmap *desc, const char **ptr, const char *end )
{
    HBITMAP bitmap;

    if (!desc->size) return 0;
    if (desc->size > end - *ptr) return 0;
    bitmap = NtGdiCreateBitmap( desc->width, desc->height, desc->planes, desc->bpp, *ptr );
    *ptr += desc->size;
    return bitmap;
}

static void delete_cursor_frames( struct cursoricon_frame *frames, UINT count )
{
    UINT i;

    for (i = 0; i < count; i++)
    {
        if (frames[i].color) NtGdiDeleteObjectApp( frames[i].color );
        if (frames[i].alpha) NtGdiDeleteObjectApp( frames[i].alpha );
        if (frames[i].mask)  NtGdiDeleteObjectApp( frames[i].mask );
    }
}

static HCURSOR create_cursor_from_image( const char *data, size_t size )
{
    const struct cursor_image_header *header = (const void *)data;
    const struct cursor_image_frame *image_frames;
    const char *ptr, *end = data + size;
    struct cursoricon_frame *frames = NULL;
    struct cursoricon_desc desc = {0};
    UNICODE_STRING module, res_name;
    DWORD *rates = NULL, *seq = NULL;
    UINT i, count;
    HCURSOR cursor = 0;

    if (size < sizeof(*header) || header->version != CURSOR_IMAGE_VERSION) return 0;
    count = header->num_steps ? header->num_steps : 1;
    if (count > 256 || (size - sizeof(*header)) / sizeof(*image_frames) < count) return 0;
    image_frames = (const void *)(header + 1);
    ptr = (const char *)(image_frames + count);
    if ((size_t)(end - ptr) < (size_t)header->module_size + header->resname_size) return 0;
    if ((header->module_size | header->resname_size) & 1) return 0;

    if (!(frames = calloc( count, sizeof(*frames) ))) return 0;
    if (header->num_steps && (!(rates = calloc( count, sizeof(*rates) )) || !(seq = calloc( count, sizeof(*seq) ))))
        goto done;

    module.Buffer = (WCHAR *)ptr;
    module.Length = module.MaximumLength = header->module_size;
    ptr += header->module_size;
    if (header->resname_size)
    {
        res_name.Buffer = (WCHAR *)ptr;
        res_name.Length = res_name.MaximumLength = header->resname_size;
    }
    else
    {
        res_name.Buffer = (WCHAR *)(ULONG_PTR)header->resname_id;
        res_name.Length = res_name.MaximumLength = 0;
    }
    ptr += header->resname_size;

    for (i = 0; i < count; i++)
    {
        const struct cursor_image_frame *src = &image_frames[i];

        frames[i].width     = src->width;
        frames[i].height    = src->height;
        frames[i].hotspot.x = src->hotspot_x;
        frames[i].hotspot.y = src->hotspot_y;
        frames[i].color     = create_cursor_bitmap( &src->color, &ptr, end );
        frames[i].alpha     = create_cursor_bitmap( &src->alpha, &ptr, end );
        frames[i].mask      = create_cursor_bitmap( &src->mask, &ptr, end );
        if (!frames[i].mask || (src->color.size && !frames[i].color) || (src->alpha.size && !frames[i].alpha))
        {
            delete_cursor_frames( frames, i + 1 );
            goto done;
        }
        if (rates) rates[i] = src->delay;
        if (seq) seq[i] = i;
    }

    desc.num_steps   = header->num_steps;
    desc.num_frames  = header->num_steps;
    desc.delay       = header->delay;
    desc.frames      = frames;
    desc.frame_seq   = seq;
    desc.frame_rates = rates;
    if (!(cursor = alloc_cursoricon_handle( header->is_icon )))
    {
        delete_cursor_frames( frames, count );
        goto done;
    }
    if (!NtUserSetCursorIconData( cursor, header->module_size ? &module : NULL,
                                  header->has_resname ? &res_name : NULL, &desc ))
    {
        /* a static cursor fails before taking ownership of its bitmaps */
        if (!header->num_steps) delete_cursor_frames( frames, count );
        free_icon_handle( cursor );
        cursor = 0;
    }

done:
    free( seq );
    free( rates );
    free( frames );
    return cursor;
}

/* return a local cursor equivalent to a cursor owned by another process */
static HCURSOR get_foreign_cursor( HCURSOR handle )
{
    struct foreign_cursor *entry, *evicted = NULL;
    HCURSOR local = 0;
    size_t size;
    void *data;

    pthread_mutex_lock( &foreign_cursor_lock );
    LIST_FOR_EACH_ENTRY( entry, &foreign_cursors, struct foreign_cursor, entry )
    {
        if (entry->foreign != handle) continue;
        list_remove( &entry->entry );
        list_add_head( &foreign_cursors, &entry->entry );
        local = entry->local;
        break;
    }
    pthread_mutex_unlock( &foreign_cursor_lock );
    if (local) return local;

    if (!(data = fetch_cursor_image( handle, &size )))
    {
        WARN( "no image published for cursor %p\n", handle );
        return 0;
    }
    local = create_cursor_from_image( data, size );
    free( data );
    if (!local || !(entry = malloc( sizeof(*entry) )))
    {
        if (local) free_icon_handle( local );
        return 0;
    }
    entry->foreign = handle;
    entry->local = local;

    pthread_mutex_lock( &foreign_cursor_lock );
    list_add_head( &foreign_cursors, &entry->entry );
    if (++foreign_cursor_count > MAX_FOREIGN_CURSORS)
    {
        evicted = LIST_ENTRY( list_tail( &foreign_cursors ), struct foreign_cursor, entry );
        list_remove( &evicted->entry );
        foreign_cursor_count--;
    }
    pthread_mutex_unlock( &foreign_cursor_lock );

    if (evicted)
    {
        free_icon_handle( evicted->local );
        free( evicted );
    }
    TRACE( "using local cursor %p for cursor %p from other process\n", local, handle );
    return local;
}

BOOL process_wine_setcursor( HWND hwnd, HWND window, HCURSOR handle )
{
    struct cursoricon_object *obj;
    HCURSOR local;

    TRACE( "hwnd %p, window %p, hcursor %p\n", hwnd, window, handle );
    if (handle && (obj = get_user_handle_ptr( handle, NTUSER_OBJ_ICON )))
    {
        if (obj != OBJ_OTHER_PROCESS) release_user_handle_ptr( obj );
        else if ((local = get_foreign_cursor( handle ))) handle = local;
    }
    user_driver->pSetCursor( window, handle );
    return TRUE;
}

/***********************************************************************
 *	     NtUserShowCursor    (win32u.@)
 */
INT WINAPI NtUserShowCursor( BOOL show )
{
    int increment = show ? 1 : -1;
    int count;

    SERVER_START_REQ( set_cursor )
    {
        req->flags = SET_CURSOR_COUNT;
        req->show_count = increment;
        wine_server_call( req );
        count = reply->prev_count + increment;
    }
    SERVER_END_REQ;

    TRACE("%d, count=%d\n", show, count );
    return count;
}

/***********************************************************************
 *	     NtUserSetCursor (win32u.@)
 */
HCURSOR WINAPI NtUserSetCursor( HCURSOR cursor )
{
    struct cursoricon_object *obj;
    HCURSOR old_cursor;
    BOOL ret;

    TRACE( "%p\n", cursor );

    if (cursor) publish_cursor_image( cursor );

    SERVER_START_REQ( set_cursor )
    {
        req->flags = SET_CURSOR_HANDLE;
        req->handle = wine_server_user_handle( cursor );
        if ((ret = !wine_server_call_err( req )))
            old_cursor = wine_server_ptr_handle( reply->prev_handle );
    }
    SERVER_END_REQ;
    if (!ret) return 0;

    check_for_events( QS_INPUT );

    if (!(obj = get_icon_ptr( old_cursor ))) return 0;
    release_user_handle_ptr( obj );
    return old_cursor;
}

/***********************************************************************
 *	     NtUserGetCursor (win32u.@)
 */
HCURSOR WINAPI NtUserGetCursor(void)
{
    HCURSOR ret;

    SERVER_START_REQ( set_cursor )
    {
        req->flags = 0;
        wine_server_call( req );
        ret = wine_server_ptr_handle( reply->prev_handle );
    }
    SERVER_END_REQ;
    return ret;
}

HICON alloc_cursoricon_handle( BOOL is_icon )
{
    struct cursoricon_object *obj;
    HICON handle;

    if (!(obj = calloc( 1, sizeof(*obj) ))) return NULL;
    obj->is_icon = is_icon;
    if (!(handle = alloc_user_handle( obj, NTUSER_OBJ_ICON ))) free( obj );
    else obj->handle = handle;
    return handle;
}

static struct cursoricon_object *get_icon_frame_ptr( HICON handle, UINT step )
{
    struct cursoricon_object *obj, *ret;

    if (!(obj = get_icon_ptr( handle ))) return NULL;
    if (!obj->is_ani) return obj;
    if (step >= obj->ani.num_steps)
    {
        release_user_handle_ptr( obj );
        return NULL;
    }
    ret = get_icon_ptr( obj->ani.frames[step] );
    release_user_handle_ptr( obj );
    return ret;
}

static BOOL free_icon_handle( HICON handle )
{
    struct cursoricon_object *obj = free_user_handle( handle, NTUSER_OBJ_ICON );

    if (obj == OBJ_OTHER_PROCESS) WARN( "icon handle %p from other process\n", handle );
    else if (obj)
    {
        struct free_icon_params params = obj->params;
        void *ret_ptr;
        ULONG ret_len;
        UINT i;

        assert( !obj->rsrc );  /* shared icons can't be freed */

        if (!obj->is_ani)
        {
            if (obj->frame.alpha) NtGdiDeleteObjectApp( obj->frame.alpha );
            if (obj->frame.color) NtGdiDeleteObjectApp( obj->frame.color );
            if (obj->frame.mask)  NtGdiDeleteObjectApp( obj->frame.mask );
        }
        else
        {
            for (i = 0; i < obj->ani.num_steps; i++)
            {
                HICON hFrame = obj->ani.frames[i];

                if (hFrame)
                {
                    UINT j;

                    free_icon_handle( obj->ani.frames[i] );
                    for (j = 0; j < obj->ani.num_steps; j++)
                    {
                        if (obj->ani.frames[j] == hFrame) obj->ani.frames[j] = 0;
                    }
                }
            }
            free( obj->ani.frames );
        }
        if (!IS_INTRESOURCE( obj->resname )) free( obj->resname );
        if (obj->module.Length) free(obj->module.Buffer);
        free( obj );
        KeUserDispatchCallback( &params.dispatch, sizeof(params), &ret_ptr, &ret_len );
        user_driver->pDestroyCursorIcon( handle );
        return TRUE;
    }
    return FALSE;
}

/***********************************************************************
 *	     NtUserDestroyCursor (win32u.@)
 */
BOOL WINAPI NtUserDestroyCursor( HCURSOR cursor, ULONG arg )
{
    struct cursoricon_object *obj;
    BOOL shared, ret;

    TRACE( "%p\n", cursor );

    if (!(obj = get_icon_ptr( cursor ))) return FALSE;
    shared = obj->is_shared;
    release_user_handle_ptr( obj );
    ret = NtUserGetCursor() != cursor;
    if (!shared) free_icon_handle( cursor );
    return ret;
}

/***********************************************************************
 *	     NtUserSetCursorIconData (win32u.@)
 */
BOOL WINAPI NtUserSetCursorIconData( HCURSOR cursor, UNICODE_STRING *module, UNICODE_STRING *res_name,
                                     struct cursoricon_desc *desc )
{
    struct cursoricon_object *obj;
    UINT i, j;

    if (!(obj = get_icon_ptr( cursor ))) return FALSE;

    if (obj->is_ani || obj->frame.width)
    {
        /* already initialized */
        release_user_handle_ptr( obj );
        RtlSetLastWin32Error( ERROR_INVALID_CURSOR_HANDLE );
        return FALSE;
    }

    obj->delay = desc->delay;

    if (desc->num_steps)
    {
        if (!(obj->ani.frames = calloc( desc->num_steps, sizeof(*obj->ani.frames) )))
        {
            release_user_handle_ptr( obj );
            return FALSE;
        }
        obj->is_ani = TRUE;
        obj->ani.num_steps  = desc->num_steps;
        obj->ani.num_frames = desc->num_frames;
    }
    else obj->frame = desc->frames[0];

    if (!res_name)
        obj->resname = NULL;
    else if (res_name->Length)
    {
        obj->resname = malloc( res_name->Length + sizeof(WCHAR) );
        if (obj->resname)
        {
            memcpy( obj->resname, res_name->Buffer, res_name->Length );
            obj->resname[res_name->Length / sizeof(WCHAR)] = 0;
        }
    }
    else
        obj->resname = MAKEINTRESOURCEW( LOWORD(res_name->Buffer) );

    if (module && module->Length && (obj->module.Buffer = malloc( module->Length )))
    {
        memcpy( obj->module.Buffer, module->Buffer, module->Length );
        obj->module.Length = module->Length;
    }

    if (obj->is_ani)
    {
        /* Setup the animated frames in the correct sequence */
        for (i = 0; i < desc->num_steps; i++)
        {
            struct cursoricon_desc frame_desc;
            DWORD frame_id;

            if (obj->ani.frames[i]) continue; /* already set */

            frame_id = desc->frame_seq ? desc->frame_seq[i] : i;
            if (frame_id >= obj->ani.num_frames)
            {
                frame_id = obj->ani.num_frames - 1;
                ERR_(cursor)( "Sequence indicates frame past end of list, corrupt?\n" );
            }
            memset( &frame_desc, 0, sizeof(frame_desc) );
            frame_desc.delay  = desc->frame_rates ? desc->frame_rates[i] : desc->delay;
            frame_desc.frames = &desc->frames[frame_id];
            if (!(obj->ani.frames[i] = alloc_cursoricon_handle( obj->is_icon )) ||
                !NtUserSetCursorIconData( obj->ani.frames[i], NULL, NULL, &frame_desc ))
            {
                release_user_handle_ptr( obj );
                return 0;
            }

            if (desc->frame_seq)
            {
                for (j = i + 1; j < obj->ani.num_steps; j++)
                {
                    if (desc->frame_seq[j] == frame_id) obj->ani.frames[j] = obj->ani.frames[i];
                }
            }
        }
    }

    if (desc->flags & LR_SHARED)
    {
        obj->is_shared = TRUE;
        if (obj->module.Length)
        {
            obj->rsrc = desc->rsrc;
            list_add_head( &icon_cache, &obj->entry );
        }
    }

    release_user_handle_ptr( obj );
    return TRUE;
}

/***********************************************************************
 *	     NtUserFindExistingCursorIcon (win32u.@)
 */
HICON WINAPI NtUserFindExistingCursorIcon( UNICODE_STRING *module, UNICODE_STRING *res_name, void *desc )
{
    struct cursoricon_object *ptr;
    HICON ret = 0;

    user_lock();
    LIST_FOR_EACH_ENTRY( ptr, &icon_cache, struct cursoricon_object, entry )
    {
        if (ptr->module.Length != module->Length) continue;
        if (memcmp( ptr->module.Buffer, module->Buffer, module->Length )) continue;
        /* We pass rsrc as desc argument, this is not compatible with Windows */
        if (ptr->rsrc != desc) continue;
        ret = ptr->handle;
        break;
    }
    user_unlock();
    return ret;
}

/***********************************************************************
 *	     NtUserGetIconSize (win32u.@)
 */
BOOL WINAPI NtUserGetIconSize( HICON handle, UINT step, LONG *width, LONG *height )
{
    struct cursoricon_object *obj;

    if (!(obj = get_icon_frame_ptr( handle, step )))
    {
        RtlSetLastWin32Error( ERROR_INVALID_CURSOR_HANDLE );
        return FALSE;
    }

    *width  = obj->frame.width;
    *height = obj->frame.height * 2;
    release_user_handle_ptr( obj );
    return TRUE;
}

/**********************************************************************
 *           NtUserGetCursorFrameInfo (win32u.@)
 */
HCURSOR WINAPI NtUserGetCursorFrameInfo( HCURSOR cursor, DWORD istep, DWORD *rate_jiffies,
                                         DWORD *num_steps )
{
    struct cursoricon_object *obj;
    HCURSOR ret = 0;
    UINT icon_steps;

    if (!rate_jiffies || !num_steps) return 0;

    if (!(obj = get_icon_ptr( cursor ))) return 0;

    TRACE( "%p => %d %p %p\n", cursor, istep, rate_jiffies, num_steps );

    icon_steps = obj->is_ani ? obj->ani.num_steps : 1;
    if (istep < icon_steps || !obj->is_ani)
    {
        UINT icon_frames = 1;

        if (obj->is_ani)
            icon_frames = obj->ani.num_frames;
        if (obj->is_ani && icon_frames > 1)
            ret = obj->ani.frames[istep];
        else
            ret = cursor;
        if (icon_frames == 1)
        {
            *rate_jiffies = 0;
            *num_steps = 1;
        }
        else if (icon_steps == 1)
        {
            *num_steps = ~0;
            *rate_jiffies = obj->delay;
        }
        else if (istep < icon_steps)
        {
            struct cursoricon_object *frame;

            *num_steps = icon_steps;
            frame = get_icon_ptr( obj->ani.frames[istep] );
            if (obj->ani.num_steps == 1)
                *num_steps = ~0;
            else
                *num_steps = obj->ani.num_steps;
            *rate_jiffies = frame->delay;
            release_user_handle_ptr( frame );
        }
    }

    release_user_handle_ptr( obj );
    return ret;
}

/***********************************************************************
 *             copy_bitmap
 *
 * Helper function to duplicate a bitmap.
 */
static HBITMAP copy_bitmap( HBITMAP bitmap )
{
    HDC src, dst = 0;
    HBITMAP new_bitmap = 0;
    BITMAP bmp;

    if (!bitmap) return 0;
    if (!NtGdiExtGetObjectW( bitmap, sizeof(bmp), &bmp )) return 0;

    if ((src = NtGdiCreateCompatibleDC( 0 )) && (dst = NtGdiCreateCompatibleDC( 0 )))
    {
        NtGdiSelectBitmap( src, bitmap );
        if ((new_bitmap = NtGdiCreateCompatibleBitmap( src, bmp.bmWidth, bmp.bmHeight )))
        {
            NtGdiSelectBitmap( dst, new_bitmap );
            NtGdiBitBlt( dst, 0, 0, bmp.bmWidth, bmp.bmHeight, src, 0, 0, SRCCOPY, 0, 0 );
        }
    }
    NtGdiDeleteObjectApp( dst );
    NtGdiDeleteObjectApp( src );
    return new_bitmap;
}

/**********************************************************************
 *           NtUserGetIconInfo (win32u.@)
 */
BOOL WINAPI NtUserGetIconInfo( HICON icon, ICONINFO *info, UNICODE_STRING *module,
                               UNICODE_STRING *res_name, DWORD *bpp, LONG unk )
{
    struct cursoricon_object *obj, *frame_obj;
    BOOL ret = TRUE;

    if (!(obj = get_icon_ptr( icon )))
    {
        RtlSetLastWin32Error( ERROR_INVALID_CURSOR_HANDLE );
        return FALSE;
    }
    if (!(frame_obj = get_icon_frame_ptr( icon, 0 )))
    {
        release_user_handle_ptr( obj );
        return FALSE;
    }

    TRACE( "%p => %dx%d\n", icon, frame_obj->frame.width, frame_obj->frame.height );

    info->fIcon        = obj->is_icon;
    info->xHotspot     = frame_obj->frame.hotspot.x;
    info->yHotspot     = frame_obj->frame.hotspot.y;
    info->hbmColor     = copy_bitmap( frame_obj->frame.color );
    info->hbmMask      = copy_bitmap( frame_obj->frame.mask );
    if (!info->hbmMask || (!info->hbmColor && frame_obj->frame.color))
    {
        NtGdiDeleteObjectApp( info->hbmMask );
        NtGdiDeleteObjectApp( info->hbmColor );
        ret = FALSE;
    }
    else if (obj->module.Length)
    {
        if (module)
        {
            size_t size = min( module->MaximumLength, obj->module.Length );
            if (size) memcpy( module->Buffer, obj->module.Buffer, size );
            module->Length = size / sizeof(WCHAR); /* length in chars, not bytes */
        }
        if (res_name)
        {
            if (IS_INTRESOURCE( obj->resname ))
            {
                res_name->Buffer = obj->resname;
                res_name->Length = 0;
            }
            else
            {
                size_t size = min( res_name->MaximumLength, lstrlenW( obj->resname) * sizeof(WCHAR) );
                if (size) memcpy( res_name->Buffer, obj->resname, size );
                res_name->Length = size / sizeof(WCHAR); /* length in chars, not bytes */
            }
        }
    }
    else
    {
        if (module) module->Length = 0;
        if (res_name)
        {
            res_name->Length = 0;
            res_name->Buffer = NULL;
        }
    }
    release_user_handle_ptr( frame_obj );
    release_user_handle_ptr( obj );
    return ret;
}

/******************************************************************************
 *	     NtUserDrawIconEx (win32u.@)
 */
BOOL WINAPI NtUserDrawIconEx( HDC hdc, INT x0, INT y0, HICON icon, INT width,
                              INT height, UINT step, HBRUSH brush, UINT flags )
{
    struct cursoricon_object *obj;
    HBITMAP offscreen_bitmap = 0;
    HDC hdc_dest, mem_dc;
    COLORREF old_fg, old_bg;
    INT x, y, nStretchMode;
    BOOL result = FALSE;

    TRACE_(icon)( "(hdc=%p,pos=%d.%d,hicon=%p,extend=%d.%d,step=%d,br=%p,flags=0x%08x)\n",
                  hdc, x0, y0, icon, width, height, step, brush, flags );

    if (!(obj = get_icon_frame_ptr( icon, step )))
    {
        FIXME_(icon)("Error retrieving icon frame %d\n", step);
        return FALSE;
    }
    if (!(mem_dc = NtGdiCreateCompatibleDC( hdc )))
    {
        release_user_handle_ptr( obj );
        return FALSE;
    }

    if (flags & DI_NOMIRROR)
        FIXME_(icon)("Ignoring flag DI_NOMIRROR\n");

    /* Calculate the size of the destination image.  */
    if (width == 0)
    {
        if (flags & DI_DEFAULTSIZE)
            width = get_system_metrics( SM_CXICON );
        else
            width = obj->frame.width;
    }
    if (height == 0)
    {
        if (flags & DI_DEFAULTSIZE)
            height = get_system_metrics( SM_CYICON );
        else
            height = obj->frame.height;
    }

    if (get_gdi_object_type( brush ) == NTGDI_OBJ_BRUSH)
    {
        HBRUSH prev_brush;
        RECT r;

        SetRect(&r, 0, 0, width, width);

        if (!(hdc_dest = NtGdiCreateCompatibleDC(hdc))) goto failed;
        if (!(offscreen_bitmap = NtGdiCreateCompatibleBitmap(hdc, width, height)))
        {
            NtGdiDeleteObjectApp( hdc_dest );
            goto failed;
        }
        NtGdiSelectBitmap( hdc_dest, offscreen_bitmap );

        prev_brush = NtGdiSelectBrush( hdc_dest, brush );
        NtGdiPatBlt( hdc_dest, r.left, r.top, r.right - r.left, r.bottom - r.top, PATCOPY );
        if (prev_brush) NtGdiSelectBrush( hdc_dest, prev_brush );
        x = y = 0;
    }
    else
    {
        hdc_dest = hdc;
        x = x0;
        y = y0;
    }

    nStretchMode = set_stretch_blt_mode( hdc, STRETCH_DELETESCANS );
    NtGdiGetAndSetDCDword( hdc, NtGdiSetTextColor, RGB(0,0,0), &old_fg );
    NtGdiGetAndSetDCDword( hdc, NtGdiSetBkColor, RGB(255,255,255), &old_bg );

    if (obj->frame.alpha && (flags & DI_IMAGE))
    {
        BOOL alpha_blend = TRUE;

        if (get_gdi_object_type( hdc_dest ) == NTGDI_OBJ_MEMDC)
        {
            BITMAP bm;
            HBITMAP bmp = NtGdiGetDCObject( hdc_dest, NTGDI_OBJ_SURF );
            alpha_blend = NtGdiExtGetObjectW( bmp, sizeof(bm), &bm ) && bm.bmBitsPixel > 8;
        }
        if (alpha_blend)
        {
            NtGdiSelectBitmap( mem_dc, obj->frame.alpha );
            if (NtGdiAlphaBlend( hdc_dest, x, y, width, height, mem_dc,
                                 0, 0, obj->frame.width, obj->frame.height,
                                 MAKEFOURCC( AC_SRC_OVER, 0, 255, AC_SRC_ALPHA ), 0 ))
                goto done;
        }
    }

    if (flags & DI_MASK)
    {
        DWORD rop = (flags & DI_IMAGE) ? SRCAND : SRCCOPY;
        NtGdiSelectBitmap( mem_dc, obj->frame.mask );
        NtGdiStretchBlt( hdc_dest, x, y, width, height,
                         mem_dc, 0, 0, obj->frame.width, obj->frame.height, rop, 0 );
    }

    if (flags & DI_IMAGE)
    {
        if (obj->frame.color)
        {
            DWORD rop = (flags & DI_MASK) ? SRCINVERT : SRCCOPY;
            NtGdiSelectBitmap( mem_dc, obj->frame.color );
            NtGdiStretchBlt( hdc_dest, x, y, width, height,
                             mem_dc, 0, 0, obj->frame.width, obj->frame.height, rop, 0 );
        }
        else
        {
            DWORD rop = (flags & DI_MASK) ? SRCINVERT : SRCCOPY;
            NtGdiSelectBitmap( mem_dc, obj->frame.mask );
            NtGdiStretchBlt( hdc_dest, x, y, width, height,
                             mem_dc, 0, obj->frame.height, obj->frame.width,
                             obj->frame.height, rop, 0 );
        }
    }

done:
    if (offscreen_bitmap) NtGdiBitBlt( hdc, x0, y0, width, height, hdc_dest, 0, 0, SRCCOPY, 0, 0 );

    NtGdiGetAndSetDCDword( hdc, NtGdiSetTextColor, old_fg, NULL );
    NtGdiGetAndSetDCDword( hdc, NtGdiSetBkColor, old_bg, NULL );
    nStretchMode = set_stretch_blt_mode( hdc, nStretchMode );

    result = TRUE;
    if (hdc_dest != hdc) NtGdiDeleteObjectApp( hdc_dest );
    if (offscreen_bitmap) NtGdiDeleteObjectApp( offscreen_bitmap );
failed:
    NtGdiDeleteObjectApp( mem_dc );
    release_user_handle_ptr( obj );
    return result;
}

ULONG_PTR get_icon_param( HICON handle )
{
    ULONG_PTR ret = 0;
    struct cursoricon_object *obj = get_user_handle_ptr( handle, NTUSER_OBJ_ICON );

    if (obj == OBJ_OTHER_PROCESS) WARN( "icon handle %p from other process\n", handle );
    else if (obj)
    {
        ret = obj->params.param;
        release_user_handle_ptr( obj );
    }
    return ret;
}

ULONG_PTR set_icon_param( HICON handle, const struct free_icon_params *params )
{
    ULONG_PTR ret = 0;
    struct cursoricon_object *obj = get_user_handle_ptr( handle, NTUSER_OBJ_ICON );

    if (obj == OBJ_OTHER_PROCESS) WARN( "icon handle %p from other process\n", handle );
    else if (obj)
    {
        ret = obj->params.param;
        obj->params = *params;
        release_user_handle_ptr( obj );
    }
    return ret;
}

/******************************************************************************
 *	     CopyImage (win32u.so)
 */
HANDLE WINAPI CopyImage( HANDLE hwnd, UINT type, INT dx, INT dy, UINT flags )
{
    void *ret_ptr;
    ULONG ret_len;
    NTSTATUS ret;
    struct copy_image_params params =
        { .hwnd = hwnd, .type = type, .dx = dx, .dy = dy, .flags = flags };

    ret = KeUserModeCallback( NtUserCopyImage, &params, sizeof(params), &ret_ptr, &ret_len );
    if (!ret && ret_len == sizeof(HANDLE)) return *(HANDLE *)ret_ptr;
    return 0;
}

/******************************************************************************
 *           LoadImage (win32u.so)
 */
HANDLE WINAPI LoadImageW( HINSTANCE hinst, const WCHAR *name, UINT type,
                          INT dx, INT dy, UINT flags )
{
    void *ret_ptr;
    ULONG ret_len;
    NTSTATUS ret;
    struct load_image_params params =
        { .hinst = hinst, .name = name, .type = type, .dx = dx, .dy = dy, .flags = flags };

    if (HIWORD(name))
    {
        ERR( "name %s not supported in Unix modules\n", debugstr_w( name ));
        return 0;
    }
    ret = KeUserModeCallback( NtUserLoadImage, &params, sizeof(params), &ret_ptr, &ret_len );
    if (!ret && ret_len == sizeof(HANDLE)) return *(HANDLE *)ret_ptr;
    return 0;
}
