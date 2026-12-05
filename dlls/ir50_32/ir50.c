/*
 * Intel Indeo 5 Video Decoder
 * Copyright 2023 Shaun Ren for CodeWeavers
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
 *
 */

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include "windef.h"
#include "winbase.h"
#include "wingdi.h"
#include "winuser.h"
#include "commdlg.h"
#include "vfw.h"
#include "initguid.h"
#include "ir50_private.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(ir50_32);

static HINSTANCE IR50_32_hModule;

#define IV50_MAGIC mmioFOURCC('I','V','5','0')
#define compare_fourcc(fcc1, fcc2) (((fcc1)^(fcc2))&~0x20202020)

DEFINE_MEDIATYPE_GUID(MFVideoFormat_IV50, MAKEFOURCC('I','V','5','0'));

struct ir50_instance
{
    struct winedmo_decoder decoder;
    UINT32 out_width;
    UINT32 out_height;
    INT32 out_stride;
    UINT32 out_bpp;
    BYTE *tmp_buf;
    UINT32 tmp_cap;
};

static LRESULT IV50_Open( const ICINFO *icinfo )
{
    struct ir50_instance *inst;

    TRACE("DRV_OPEN %p\n", icinfo);

    if ( icinfo && compare_fourcc( icinfo->fccType, ICTYPE_VIDEO ) )
        return 0;

    if ( winedmo_video_decoder_check( &MFVideoFormat_IV50 ) )
        return 0;

    if ( !(inst = calloc( 1, sizeof(*inst) )) )
        return 0;

    return (LRESULT)inst;
}

static LRESULT decompress_query( ICDECOMPRESSEX *params )
{
    const BITMAPINFO *in = (BITMAPINFO *)params->lpbiSrc, *out = (BITMAPINFO *)params->lpbiDst;

    TRACE("in->planes  = %d\n", in->bmiHeader.biPlanes);
    TRACE("in->bpp     = %d\n", in->bmiHeader.biBitCount);
    TRACE("in->height  = %ld\n", in->bmiHeader.biHeight);
    TRACE("in->width   = %ld\n", in->bmiHeader.biWidth);
    TRACE("in->compr   = %#lx\n", in->bmiHeader.biCompression);
    TRACE("in offset (%d,%d), size %dx%d\n", params->xSrc, params->ySrc, params->dxSrc, params->dySrc);

    if (compare_fourcc(in->bmiHeader.biCompression, IV50_MAGIC))
    {
        TRACE("can't do %#lx compression\n", in->bmiHeader.biCompression);
        return ICERR_BADFORMAT;
    }

    if (params->xSrc || params->ySrc || params->dxSrc != in->bmiHeader.biWidth
            || params->dySrc != in->bmiHeader.biHeight)
    {
        TRACE("nontrivial source rect\n");
        return ICERR_BADFORMAT;
    }

    /* output must be same dimensions as input */
    if ( out )
    {
        TRACE("out->planes = %d\n", out->bmiHeader.biPlanes);
        TRACE("out->bpp    = %d\n", out->bmiHeader.biBitCount);
        TRACE("out->height = %ld\n", out->bmiHeader.biHeight);
        TRACE("out->width  = %ld\n", out->bmiHeader.biWidth);
        TRACE("out->compr  = %#lx\n", out->bmiHeader.biCompression);
        TRACE("out offset (%d,%d), size %dx%d\n", params->xDst, params->yDst, params->dxDst, params->dyDst);

        if (out->bmiHeader.biCompression == BI_RGB)
        {
            if (out->bmiHeader.biBitCount != 32 && out->bmiHeader.biBitCount != 24 && out->bmiHeader.biBitCount != 16)
                return ICERR_BADFORMAT;
        }
        else if (out->bmiHeader.biCompression == BI_BITFIELDS)
        {
            const DWORD *masks = (const DWORD *)(&out->bmiColors[0]);

            if (out->bmiHeader.biBitCount != 16
                    || masks[0] != 0xf800 || masks[1] != 0x07e0 || masks[2] != 0x001f)
                return ICERR_BADFORMAT;
        }
        else
        {
            return ICERR_BADFORMAT;
        }

        if (in->bmiHeader.biWidth != params->dxDst || in->bmiHeader.biHeight != params->dyDst)
        {
            TRACE("incompatible output dimensions requested\n");
            return ICERR_BADPARAM;
        }
    }

    return ICERR_OK;
}

static LRESULT IV50_DecompressGetFormat( LPBITMAPINFO in, LPBITMAPINFO out )
{
    TRACE("ICM_DECOMPRESS_GETFORMAT %p %p\n", in, out);

    if (compare_fourcc(in->bmiHeader.biCompression, IV50_MAGIC))
        return ICERR_BADFORMAT;

    if ( out )
    {
        memset(&out->bmiHeader, 0, sizeof(out->bmiHeader));
        out->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        out->bmiHeader.biWidth = in->bmiHeader.biWidth;
        out->bmiHeader.biHeight = abs(in->bmiHeader.biHeight);
        out->bmiHeader.biCompression = BI_RGB;
        out->bmiHeader.biPlanes = 1;
        out->bmiHeader.biBitCount = 24;
        out->bmiHeader.biSizeImage = ((out->bmiHeader.biWidth * 3 + 3) & ~3) * out->bmiHeader.biHeight;
        return ICERR_OK;
    }

    return offsetof(BITMAPINFO, bmiColors[256]);
}

static LRESULT decompress_begin( struct ir50_instance *inst, ICDECOMPRESSEX *params )
{
    const BITMAPINFO *in = (BITMAPINFO *)params->lpbiSrc, *out = (BITMAPINFO *)params->lpbiDst;
    struct winedmo_video_decoder_config cfg = {0};
    const GUID *output_subtype;
    LONG depth, row_stride;
    NTSTATUS status;

    TRACE( "inst %p, in %p, out %p.\n", inst, in, out );

    if ( !inst )
        return ICERR_BADPARAM;

    if (out->bmiHeader.biCompression == BI_BITFIELDS)
        output_subtype = &MFVideoFormat_RGB565;
    else if (out->bmiHeader.biBitCount == 32)
        output_subtype = &MFVideoFormat_RGB32;
    else if ( out->bmiHeader.biBitCount == 24 )
        output_subtype = &MFVideoFormat_RGB24;
    else if ( out->bmiHeader.biBitCount == 16 )
        output_subtype = &MFVideoFormat_RGB555;
    else
        return ICERR_BADFORMAT;

    winedmo_video_decoder_destroy( &inst->decoder );

    depth = out->bmiHeader.biBitCount / 8;
    row_stride = (params->dxDst * depth + 3) & ~3;

    cfg.subtype = MFVideoFormat_IV50;
    cfg.width = in->bmiHeader.biWidth;
    cfg.height = abs( in->bmiHeader.biHeight );
    cfg.flags = WINEDMO_VIDEO_DECODER_FLAG_LOW_LATENCY;
    cfg.output.subtype = *output_subtype;
    cfg.output.width = params->dxDst;
    cfg.output.height = params->dyDst;
    cfg.output.stride = out->bmiHeader.biHeight >= 0 ? -row_stride : row_stride;

    if ( (status = winedmo_video_decoder_create( &cfg, NULL, 0, &inst->decoder )) )
    {
        ERR( "winedmo_video_decoder_create failed, status %#lx.\n", status );
        return ICERR_INTERNAL;
    }

    inst->out_width = params->dxDst;
    inst->out_height = params->dyDst;
    inst->out_stride = row_stride;
    inst->out_bpp = depth;
    return ICERR_OK;
}

static LRESULT decompress( struct ir50_instance *inst, ICDECOMPRESSEX *params )
{
    struct winedmo_decoder_packet pkt = {0};
    struct winedmo_decoder_output_info info = {0};
    LONG depth, dst_stride, copy_bytes, y;
    BOOL direct;
    BYTE *dst_buf;
    UINT32 dst_cap;
    NTSTATUS status;

    TRACE( "inst %p, params %p.\n", inst, params );

    if ( !inst )
        return ICERR_BADPARAM;

    if ( !inst->decoder.handle )
    {
        LRESULT r = decompress_begin( inst, params );
        if ( r != ICERR_OK )
            return r;
    }

    pkt.data = params->lpSrc;
    pkt.size = params->lpbiSrc->biSizeImage;

    if ( (status = winedmo_video_decoder_process_input( inst->decoder, &pkt )) )
    {
        ERR( "winedmo_video_decoder_process_input failed, status %#lx.\n", status );
        return ICERR_INTERNAL;
    }

    depth = params->lpbiDst->biBitCount / 8;
    dst_stride = (params->lpbiDst->biWidth * depth + 3) & ~3;
    direct = !params->xDst && !params->yDst
            && params->dxDst == params->lpbiDst->biWidth
            && params->dyDst == abs( params->lpbiDst->biHeight );

    if ( direct )
    {
        dst_buf = params->lpDst;
        dst_cap = params->lpbiDst->biSizeImage ? params->lpbiDst->biSizeImage : (UINT32)(dst_stride * params->dyDst);
    }
    else
    {
        dst_cap = (UINT32)inst->out_stride * inst->out_height;
        if ( inst->tmp_cap < dst_cap )
        {
            BYTE *new_buf = realloc( inst->tmp_buf, dst_cap );
            if ( !new_buf )
                return ICERR_MEMORY;
            inst->tmp_buf = new_buf;
            inst->tmp_cap = dst_cap;
        }
        dst_buf = inst->tmp_buf;
    }

    status = winedmo_video_decoder_process_output( inst->decoder, dst_buf, dst_cap, 0, &info );
    if ( status == STATUS_MEDIA_CHANGED )
        status = winedmo_video_decoder_process_output( inst->decoder, dst_buf, dst_cap, 0, &info );

    if ( status == STATUS_NO_MORE_ENTRIES )
    {
        TRACE("no output received.\n");
        return ICERR_OK;
    }
    if ( status != STATUS_SUCCESS )
    {
        ERR( "winedmo_video_decoder_process_output failed, status %#lx.\n", status );
        return ICERR_INTERNAL;
    }

    if ( !direct )
    {
        BYTE *output = (BYTE *)params->lpDst + params->yDst * dst_stride + params->xDst * depth;
        copy_bytes = params->dxDst * depth;
        for ( y = 0; y < params->dyDst; ++y )
            memcpy( output + y * dst_stride, dst_buf + y * inst->out_stride, copy_bytes );
    }

    return ICERR_OK;
}

static LRESULT IV50_GetInfo( ICINFO *icinfo, DWORD dwSize )
{
    TRACE("ICM_GETINFO %p %lu\n", icinfo, dwSize);

    if ( !icinfo ) return sizeof(ICINFO);
    if ( dwSize < sizeof(ICINFO) ) return 0;

    icinfo->dwSize       = sizeof(ICINFO);
    icinfo->fccType      = ICTYPE_VIDEO;
    icinfo->fccHandler   = IV50_MAGIC;
    icinfo->dwFlags      = 0;
    icinfo->dwVersion    = ICVERSION;
    icinfo->dwVersionICM = ICVERSION;

    LoadStringW( IR50_32_hModule, IDS_NAME, icinfo->szName, ARRAY_SIZE(icinfo->szName) );
    LoadStringW( IR50_32_hModule, IDS_DESCRIPTION, icinfo->szDescription, ARRAY_SIZE(icinfo->szDescription) );
    /* msvfw32 will fill icinfo->szDriver for us */

    return sizeof(ICINFO);
}

static void fill_decompressex_params( ICDECOMPRESSEX *params,
        BITMAPINFOHEADER *src, BITMAPINFOHEADER *dst )
{
    memset( params, 0, sizeof(*params) );
    params->lpbiSrc = src;
    params->lpbiDst = dst;
    params->dxSrc = src->biWidth;
    params->dySrc = src->biHeight;
    if (dst)
    {
        params->dxDst = dst->biWidth;
        params->dyDst = abs(dst->biHeight);
    }
}

/***********************************************************************
 *              DriverProc (IR50_32.@)
 */
LRESULT WINAPI IV50_DriverProc( DWORD_PTR dwDriverId, HDRVR hdrvr, UINT msg,
                                LPARAM lParam1, LPARAM lParam2 )
{
    struct ir50_instance *inst = (struct ir50_instance *)dwDriverId;
    LRESULT r = ICERR_UNSUPPORTED;

    TRACE("%Id %p %04x %08Ix %08Ix\n", dwDriverId, hdrvr, msg, lParam1, lParam2);

    switch( msg )
    {
    case DRV_LOAD:
        TRACE("DRV_LOAD\n");
        r = 1;
        break;

    case DRV_OPEN:
        r = IV50_Open((ICINFO *)lParam2);
        break;

    case DRV_CLOSE:
        TRACE("DRV_CLOSE\n");
        if ( inst )
        {
            winedmo_video_decoder_destroy( &inst->decoder );
            free( inst->tmp_buf );
            free( inst );
        }
        r = 1;
        break;

    case DRV_ENABLE:
    case DRV_DISABLE:
    case DRV_FREE:
        break;

    case ICM_GETINFO:
        r = IV50_GetInfo( (ICINFO *) lParam1, (DWORD) lParam2 );
        break;

    case ICM_DECOMPRESS_QUERY:
    {
        ICDECOMPRESSEX params;

        fill_decompressex_params( &params, (BITMAPINFOHEADER *)lParam1, (BITMAPINFOHEADER *)lParam2 );
        return decompress_query( &params );
    }

    case ICM_DECOMPRESSEX_QUERY:
        return decompress_query( (ICDECOMPRESSEX *)lParam1 );

    case ICM_DECOMPRESS_GET_FORMAT:
        r = IV50_DecompressGetFormat( (LPBITMAPINFO) lParam1, (LPBITMAPINFO) lParam2 );
        break;

    case ICM_DECOMPRESS_GET_PALETTE:
        FIXME("ICM_DECOMPRESS_GET_PALETTE\n");
        break;

    case ICM_DECOMPRESS:
    {
        const ICDECOMPRESS *params = (ICDECOMPRESS *)lParam1;
        ICDECOMPRESSEX ex_params;

        fill_decompressex_params( &ex_params, params->lpbiInput, params->lpbiOutput );
        ex_params.dwFlags = params->dwFlags;
        ex_params.lpSrc = params->lpInput;
        ex_params.lpDst = params->lpOutput;
        return decompress( inst, &ex_params );
    }

    case ICM_DECOMPRESSEX:
        return decompress( inst, (ICDECOMPRESSEX *)lParam1 );

    case ICM_DECOMPRESS_BEGIN:
    {
        ICDECOMPRESSEX params;

        fill_decompressex_params( &params, (BITMAPINFOHEADER *)lParam1, (BITMAPINFOHEADER *)lParam2 );
        return decompress_begin( inst, &params );
    }

    case ICM_DECOMPRESSEX_BEGIN:
        return decompress_begin( inst, (ICDECOMPRESSEX *)lParam1 );

    case ICM_DECOMPRESS_END:
    case ICM_DECOMPRESSEX_END:
        if ( inst )
            winedmo_video_decoder_destroy( &inst->decoder );
        r = ICERR_OK;
        break;

    case ICM_COMPRESS_QUERY:
        r = ICERR_BADFORMAT;
        /* fall through */
    case ICM_COMPRESS_GET_FORMAT:
    case ICM_COMPRESS_END:
    case ICM_COMPRESS:
        FIXME("compression not implemented\n");
        break;

    case ICM_CONFIGURE:
        break;

    default:
        FIXME("Unknown message: %04x %Id %Id\n", msg, lParam1, lParam2);
    }

    return r;
}

/***********************************************************************
 *              DllMain
 */
BOOL WINAPI DllMain(HINSTANCE hModule, DWORD dwReason, LPVOID lpReserved)
{
    TRACE("(%p,%lu,%p)\n", hModule, dwReason, lpReserved);

    switch (dwReason)
    {
    case DLL_PROCESS_ATTACH:
        DisableThreadLibraryCalls(hModule);
        IR50_32_hModule = hModule;
        break;
    }
    return TRUE;
}
