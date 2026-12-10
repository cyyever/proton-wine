/*
 * Thin Wine unixcall bridge to the C++26 Flagon Media Engine
 * (video color conversion/scaling and audio resampling).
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

#include "config.h"

#ifdef HAVE_FFMPEG

#include "unix_private.h"
#include <flagon_media.h>

#include "d3d9.h"
#include "mfapi.h"
#include "uuids.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

extern const GUID MFVideoFormat_ABGR32;

static const GUID dmo_rgb32_guid  = {D3DFMT_X8R8G8B8, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID dmo_rgb24_guid  = {D3DFMT_R8G8B8,   0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID dmo_rgb565_guid = {D3DFMT_R5G6B5,   0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID dmo_rgb555_guid = {D3DFMT_X1R5G5B5, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID dmo_rgb8_guid   = {D3DFMT_P8,       0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};

NTSTATUS ntstatus_from_flagon( flagon_status_t st )
{
    switch (st)
    {
    case FLAGON_OK:                   return STATUS_SUCCESS;
    case FLAGON_ERR_INVALID_ARG:      return STATUS_INVALID_PARAMETER;
    case FLAGON_ERR_NOT_SUPPORTED:    return STATUS_NOT_SUPPORTED;
    case FLAGON_ERR_NO_MEMORY:        return STATUS_NO_MEMORY;
    case FLAGON_ERR_BUFFER_TOO_SMALL: return STATUS_BUFFER_TOO_SMALL;
    case FLAGON_ERR_NEED_MORE_INPUT:  return STATUS_NO_MORE_ENTRIES;
    case FLAGON_ERR_BUSY:             return STATUS_DEVICE_BUSY;
    case FLAGON_ERR_MEDIA_CHANGED:    return STATUS_MEDIA_CHANGED;
    case FLAGON_ERR_EOF:              return STATUS_END_OF_FILE;
    case FLAGON_ERR_NOT_FOUND:        return STATUS_NOT_FOUND;
    default:                          return STATUS_UNSUCCESSFUL;
    }
}

flagon_pix_fmt_t pix_fmt_from_guid( const GUID *subtype )
{
    if (IsEqualGUID( subtype, &MFVideoFormat_NV12 ))
        return FLAGON_PIX_FMT_NV12;
    if (IsEqualGUID( subtype, &MFVideoFormat_I420 ) ||
        IsEqualGUID( subtype, &MFVideoFormat_IYUV ) ||
        IsEqualGUID( subtype, &MFVideoFormat_420O ))
        return FLAGON_PIX_FMT_I420;
    if (IsEqualGUID( subtype, &MFVideoFormat_YV12 ))
        return FLAGON_PIX_FMT_YV12;
    if (IsEqualGUID( subtype, &MFVideoFormat_YUY2 ))
        return FLAGON_PIX_FMT_YUY2;
    if (IsEqualGUID( subtype, &MFVideoFormat_UYVY ))
        return FLAGON_PIX_FMT_UYVY;
    if (IsEqualGUID( subtype, &MFVideoFormat_YVYU ))
        return FLAGON_PIX_FMT_YVYU;
    if (IsEqualGUID( subtype, &MFVideoFormat_AYUV ))
        return FLAGON_PIX_FMT_AYUV;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB32 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB32 ) ||
        IsEqualGUID( subtype, &dmo_rgb32_guid ) ||
        IsEqualGUID( subtype, &MFVideoFormat_ARGB32 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_ARGB32 ))
        return FLAGON_PIX_FMT_BGRA;
    if (IsEqualGUID( subtype, &MFVideoFormat_ABGR32 ))
        return FLAGON_PIX_FMT_RGBA;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB24 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB24 ) ||
        IsEqualGUID( subtype, &dmo_rgb24_guid ))
        return FLAGON_PIX_FMT_BGR24;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB565 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB565 ) ||
        IsEqualGUID( subtype, &dmo_rgb565_guid ))
        return FLAGON_PIX_FMT_RGB565;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB555 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB555 ) ||
        IsEqualGUID( subtype, &dmo_rgb555_guid ))
        return FLAGON_PIX_FMT_RGB555;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB8 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB8 ) ||
        IsEqualGUID( subtype, &dmo_rgb8_guid ))
        return FLAGON_PIX_FMT_GRAY8;

    return FLAGON_PIX_FMT_NONE;
}

flagon_sample_fmt_t sample_fmt_from_winedmo( const struct winedmo_audio_format *fmt )
{
    if (fmt->format_tag == WAVE_FORMAT_IEEE_FLOAT)
    {
        if (fmt->bits_per_sample == 32) return FLAGON_SAMPLE_FMT_F32;
        if (fmt->bits_per_sample == 64) return FLAGON_SAMPLE_FMT_F64;
        return FLAGON_SAMPLE_FMT_NONE;
    }
    if (fmt->format_tag == WAVE_FORMAT_PCM)
    {
        switch (fmt->bits_per_sample)
        {
        case 8:  return FLAGON_SAMPLE_FMT_U8;
        case 16: return FLAGON_SAMPLE_FMT_S16;
        case 24: return FLAGON_SAMPLE_FMT_S24;
        case 32: return FLAGON_SAMPLE_FMT_S32;
        default: return FLAGON_SAMPLE_FMT_NONE;
        }
    }
    return FLAGON_SAMPLE_FMT_NONE;
}

void fill_video_format( struct flagon_video_format *dst, const struct winedmo_video_format *src )
{
    dst->pix_fmt = pix_fmt_from_guid( &src->subtype );
    dst->width = src->width;
    dst->height = src->height;
    dst->stride = src->stride;
    dst->color_range = src->color_range;
    dst->color_space = src->color_space;
}

static void fill_audio_format( struct flagon_audio_format *dst, const struct winedmo_audio_format *src )
{
    dst->sample_fmt = sample_fmt_from_winedmo( src );
    dst->channels = src->channels;
    dst->sample_rate = src->sample_rate;
    dst->channel_mask = src->channel_mask;
}

NTSTATUS video_converter_create( void *arg )
{
    struct video_converter_create_params *params = arg;
    struct flagon_video_format in_fmt, out_fmt;
    flagon_video_converter_t *conv = NULL;
    flagon_status_t st;

    fill_video_format( &in_fmt, &params->input );
    fill_video_format( &out_fmt, &params->output );

    st = flagon_video_converter_create( &in_fmt, &out_fmt, &conv );
    if (st != FLAGON_OK)
    {
        WARN( "flagon_video_converter_create failed (%d): src %s -> dst %s\n",
              st, debugstr_guid( &params->input.subtype ), debugstr_guid( &params->output.subtype ) );
        return ntstatus_from_flagon( st );
    }

    params->converter.handle = (UINT_PTR)conv;
    return STATUS_SUCCESS;
}

NTSTATUS video_converter_destroy( void *arg )
{
    struct video_converter_destroy_params *params = arg;

    flagon_video_converter_destroy( (flagon_video_converter_t *)(UINT_PTR)params->converter.handle );
    return STATUS_SUCCESS;
}

NTSTATUS video_converter_convert( void *arg )
{
    struct video_converter_convert_params *params = arg;

    return ntstatus_from_flagon( flagon_video_converter_convert(
        (flagon_video_converter_t *)(UINT_PTR)params->converter.handle,
        (const void *)(UINT_PTR)params->src, params->src_size,
        (void *)(UINT_PTR)params->dst, params->dst_size ) );
}

NTSTATUS audio_resampler_create( void *arg )
{
    struct audio_resampler_create_params *params = arg;
    struct flagon_audio_format in_fmt, out_fmt;
    flagon_audio_resampler_t *r = NULL;
    flagon_status_t st;

    fill_audio_format( &in_fmt, &params->input );
    fill_audio_format( &out_fmt, &params->output );

    st = flagon_audio_resampler_create( &in_fmt, &out_fmt, &r );
    if (st != FLAGON_OK)
    {
        WARN( "flagon_audio_resampler_create failed (%d): in(tag=%u,bits=%u) -> out(tag=%u,bits=%u)\n",
              st, params->input.format_tag, params->input.bits_per_sample,
              params->output.format_tag, params->output.bits_per_sample );
        return ntstatus_from_flagon( st );
    }

    params->resampler.handle = (UINT_PTR)r;
    return STATUS_SUCCESS;
}

NTSTATUS audio_resampler_destroy( void *arg )
{
    struct audio_resampler_destroy_params *params = arg;

    flagon_audio_resampler_destroy( (flagon_audio_resampler_t *)(UINT_PTR)params->resampler.handle );
    return STATUS_SUCCESS;
}

NTSTATUS audio_resampler_push( void *arg )
{
    struct audio_resampler_push_params *params = arg;
    struct flagon_packet pkt;

    pkt.data = (const void *)(UINT_PTR)params->src;
    pkt.size = params->src_size;
    pkt.flags = 0;
    if (params->flags & WINEDMO_DECODER_PKT_FLAG_HAS_PTS)
        pkt.flags |= FLAGON_PKT_FLAG_HAS_PTS;
    if (params->flags & WINEDMO_DECODER_PKT_FLAG_DISCONTINUITY)
        pkt.flags |= FLAGON_PKT_FLAG_DISCONTINUITY;
    pkt.pts = params->pts;
    pkt.duration = params->duration;

    return ntstatus_from_flagon( flagon_audio_resampler_push_packet(
        (flagon_audio_resampler_t *)(UINT_PTR)params->resampler.handle, &pkt ) );
}

NTSTATUS audio_resampler_pull( void *arg )
{
    struct audio_resampler_pull_params *params = arg;
    struct flagon_audio_out_info out_info;
    flagon_status_t st;

    memset( &params->info, 0, sizeof(params->info) );
    st = flagon_audio_resampler_pull_info(
        (flagon_audio_resampler_t *)(UINT_PTR)params->resampler.handle,
        (void *)(UINT_PTR)params->dst, params->dst_capacity, &out_info );
    params->info.remaining = out_info.remaining;
    if (st == FLAGON_OK)
    {
        params->info.size = out_info.size;
        params->info.pts = out_info.pts;
        params->info.duration = out_info.duration;
        if (out_info.flags & FLAGON_OUT_FLAG_HAS_PTS)
            params->info.flags |= WINEDMO_DECODER_OUT_FLAG_HAS_PTS;
    }
    return ntstatus_from_flagon( st );
}

NTSTATUS audio_resampler_drain( void *arg )
{
    struct audio_resampler_op_params *params = arg;

    return ntstatus_from_flagon( flagon_audio_resampler_drain(
        (flagon_audio_resampler_t *)(UINT_PTR)params->resampler.handle ) );
}

NTSTATUS audio_resampler_flush( void *arg )
{
    struct audio_resampler_op_params *params = arg;

    return ntstatus_from_flagon( flagon_audio_resampler_flush(
        (flagon_audio_resampler_t *)(UINT_PTR)params->resampler.handle ) );
}

#endif /* HAVE_FFMPEG */
