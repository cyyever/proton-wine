/*
 * Thin Wine unixcall bridge to the C++26 Flagon Media Engine
 * (audio and video decoders for msauddecmft, wmadmod, msmpeg2vdec, wmvdecod).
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

#include <string.h>

#include "unix_private.h"
#include <flagon_media.h>

#include "d3d9.h"
#include "mfapi.h"
#include "uuids.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

static const GUID guid_raw_aac  = {0x000000ff, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_msadpcm  = {0x00000002, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_msaudio1 = {0x00000160, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_xmaudio2 = {0x00000166, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

static const GUID guid_wmvp   = {MAKEFOURCC('W','M','V','P'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_wvp2   = {MAKEFOURCC('W','V','P','2'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_wmva   = {MAKEFOURCC('W','M','V','A'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_vc1s   = {MAKEFOURCC('V','C','1','S'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_theora = {MAKEFOURCC('t','h','e','o'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_iv50   = {MAKEFOURCC('I','V','5','0'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_mp43   = {MAKEFOURCC('M','P','4','3'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_mp42   = {MAKEFOURCC('M','P','4','2'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_mp4s   = {MAKEFOURCC('M','P','4','S'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
static const GUID guid_m4s2   = {MAKEFOURCC('M','4','S','2'), 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

static const GUID guid_dmo_rgb32  = {D3DFMT_X8R8G8B8, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID guid_dmo_rgb24  = {D3DFMT_R8G8B8,   0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID guid_dmo_rgb565 = {D3DFMT_R5G6B5,   0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID guid_dmo_rgb555 = {D3DFMT_X1R5G5B5, 0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};
static const GUID guid_dmo_rgb8   = {D3DFMT_P8,       0x524f, 0x11ce, {0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70}};

static NTSTATUS ntstatus_from_flagon( flagon_status_t st )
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
    default:                          return STATUS_UNSUCCESSFUL;
    }
}

static flagon_audio_codec_t audio_codec_from_subtype( const GUID *subtype, UINT32 payload_type )
{
    if (IsEqualGUID( subtype, &MFAudioFormat_AAC ))
        return payload_type == 3 ? FLAGON_AUDIO_CODEC_AAC_LATM : FLAGON_AUDIO_CODEC_AAC;
    if (IsEqualGUID( subtype, &guid_raw_aac ) || IsEqualGUID( subtype, &MFAudioFormat_ADTS ))
        return FLAGON_AUDIO_CODEC_AAC;
    if (IsEqualGUID( subtype, &MFAudioFormat_Vorbis ))
        return FLAGON_AUDIO_CODEC_VORBIS;
    if (IsEqualGUID( subtype, &MFAudioFormat_Opus ))
        return FLAGON_AUDIO_CODEC_OPUS;
    if (IsEqualGUID( subtype, &guid_msaudio1 ))
        return FLAGON_AUDIO_CODEC_WMAV1;
    if (IsEqualGUID( subtype, &MFAudioFormat_WMAudioV8 ))
        return FLAGON_AUDIO_CODEC_WMAV2;
    if (IsEqualGUID( subtype, &MFAudioFormat_WMAudioV9 ))
        return FLAGON_AUDIO_CODEC_WMAPRO;
    if (IsEqualGUID( subtype, &MFAudioFormat_WMAudio_Lossless ))
        return FLAGON_AUDIO_CODEC_WMALOSSLESS;
    if (IsEqualGUID( subtype, &guid_xmaudio2 ))
        return FLAGON_AUDIO_CODEC_XMA2;
    if (IsEqualGUID( subtype, &MFAudioFormat_MP3 ))
        return FLAGON_AUDIO_CODEC_MP3;
    if (IsEqualGUID( subtype, &MFAudioFormat_MPEG ))
        return FLAGON_AUDIO_CODEC_MP2;
    if (IsEqualGUID( subtype, &guid_msadpcm ))
        return FLAGON_AUDIO_CODEC_ADPCM_MS;

    return FLAGON_AUDIO_CODEC_NONE;
}

static flagon_video_codec_t video_codec_from_subtype( const GUID *subtype )
{
    if (IsEqualGUID( subtype, &MFVideoFormat_H264 ) ||
        IsEqualGUID( subtype, &MFVideoFormat_H264_ES ))
        return FLAGON_VIDEO_CODEC_H264;
    if (IsEqualGUID( subtype, &MFVideoFormat_WMV1 ))
        return FLAGON_VIDEO_CODEC_WMV1;
    if (IsEqualGUID( subtype, &MFVideoFormat_WMV2 ))
        return FLAGON_VIDEO_CODEC_WMV2;
    if (IsEqualGUID( subtype, &MFVideoFormat_WMV3 ))
        return FLAGON_VIDEO_CODEC_WMV3;
    if (IsEqualGUID( subtype, &guid_wmvp ))
        return FLAGON_VIDEO_CODEC_WMV3IMAGE;
    if (IsEqualGUID( subtype, &guid_wvp2 ))
        return FLAGON_VIDEO_CODEC_VC1IMAGE;
    if (IsEqualGUID( subtype, &guid_wmva ) ||
        IsEqualGUID( subtype, &MFVideoFormat_WVC1 ) ||
        IsEqualGUID( subtype, &guid_vc1s ))
        return FLAGON_VIDEO_CODEC_VC1;
    if (IsEqualGUID( subtype, &MFVideoFormat_VP90 ))
        return FLAGON_VIDEO_CODEC_VP9;
    if (IsEqualGUID( subtype, &MFVideoFormat_AV1 ))
        return FLAGON_VIDEO_CODEC_AV1;
    if (IsEqualGUID( subtype, &guid_theora ))
        return FLAGON_VIDEO_CODEC_THEORA;
    if (IsEqualGUID( subtype, &MEDIASUBTYPE_MPEG1Payload ))
        return FLAGON_VIDEO_CODEC_MPEG1VIDEO;
    if (IsEqualGUID( subtype, &guid_iv50 ))
        return FLAGON_VIDEO_CODEC_INDEO5;
    if (IsEqualGUID( subtype, &guid_mp43 ))
        return FLAGON_VIDEO_CODEC_MSMPEG4V3;
    if (IsEqualGUID( subtype, &guid_mp42 ))
        return FLAGON_VIDEO_CODEC_MSMPEG4V2;
    if (IsEqualGUID( subtype, &guid_mp4s ) ||
        IsEqualGUID( subtype, &guid_m4s2 ))
        return FLAGON_VIDEO_CODEC_MPEG4;

    return FLAGON_VIDEO_CODEC_NONE;
}

static flagon_pix_fmt_t video_pix_fmt_from_guid( const GUID *subtype )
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
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB32 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB32 ) ||
        IsEqualGUID( subtype, &guid_dmo_rgb32 ) ||
        IsEqualGUID( subtype, &MFVideoFormat_ARGB32 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_ARGB32 ))
        return FLAGON_PIX_FMT_BGRA;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB24 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB24 ) ||
        IsEqualGUID( subtype, &guid_dmo_rgb24 ))
        return FLAGON_PIX_FMT_BGR24;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB565 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB565 ) ||
        IsEqualGUID( subtype, &guid_dmo_rgb565 ))
        return FLAGON_PIX_FMT_RGB565;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB555 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB555 ) ||
        IsEqualGUID( subtype, &guid_dmo_rgb555 ))
        return FLAGON_PIX_FMT_RGB555;
    if (IsEqualGUID( subtype, &MFVideoFormat_RGB8 ) ||
        IsEqualGUID( subtype, &MEDIASUBTYPE_RGB8 ) ||
        IsEqualGUID( subtype, &guid_dmo_rgb8 ))
        return FLAGON_PIX_FMT_GRAY8;

    return FLAGON_PIX_FMT_NONE;
}

static flagon_sample_fmt_t sample_fmt_from_winedmo( const struct winedmo_audio_format *fmt )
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

static void fill_video_format( struct flagon_video_format *dst, const struct winedmo_video_format *src )
{
    dst->pix_fmt = video_pix_fmt_from_guid( &src->subtype );
    dst->width = src->width;
    dst->height = src->height;
    dst->stride = src->stride;
    dst->color_range = src->color_range;
    dst->color_space = src->color_space;
}

/* ---------------- Audio Decoder ---------------- */

NTSTATUS audio_decoder_check( void *arg )
{
    struct audio_decoder_check_params *params = arg;

    return ntstatus_from_flagon( flagon_audio_decoder_check(
        audio_codec_from_subtype( &params->subtype, 0 ) ) );
}

NTSTATUS audio_decoder_create( void *arg )
{
    struct audio_decoder_create_params *params = arg;
    const struct winedmo_audio_decoder_config *src = &params->cfg;
    struct flagon_audio_decoder_config cfg;
    flagon_audio_decoder_t *dec = NULL;
    flagon_status_t st;

    memset( &cfg, 0, sizeof(cfg) );
    cfg.codec = audio_codec_from_subtype( &src->subtype, src->payload_type );
    cfg.channels = src->channels;
    cfg.sample_rate = src->sample_rate;
    cfg.bits_per_sample = src->bits_per_sample;
    cfg.block_align = src->block_align;
    cfg.avg_bytes_per_sec = src->avg_bytes_per_sec;
    cfg.channel_mask = src->channel_mask;
    cfg.output.sample_fmt = sample_fmt_from_winedmo( &src->output );
    cfg.output.channels = src->output.channels;
    cfg.output.sample_rate = src->output.sample_rate;
    cfg.output.channel_mask = src->output.channel_mask;

    st = flagon_audio_decoder_create( &cfg, (const void *)(UINT_PTR)params->extradata,
                                      params->extradata_size, &dec );
    if (st != FLAGON_OK)
    {
        WARN( "flagon_audio_decoder_create failed (%d) for subtype %s\n",
              st, debugstr_guid( &src->subtype ) );
        return ntstatus_from_flagon( st );
    }

    params->decoder.handle = (UINT_PTR)dec;
    return STATUS_SUCCESS;
}

NTSTATUS audio_decoder_destroy( void *arg )
{
    struct audio_decoder_destroy_params *params = arg;

    flagon_audio_decoder_destroy( (flagon_audio_decoder_t *)(UINT_PTR)params->decoder.handle );
    return STATUS_SUCCESS;
}

NTSTATUS audio_decoder_process_input( void *arg )
{
    struct audio_decoder_input_params *params = arg;
    struct flagon_packet pkt;

    pkt.data = (const void *)(UINT_PTR)params->data;
    pkt.size = params->size;
    pkt.flags = 0;
    if (params->flags & WINEDMO_DECODER_PKT_FLAG_HAS_PTS)
        pkt.flags |= FLAGON_PKT_FLAG_HAS_PTS;
    if (params->flags & WINEDMO_DECODER_PKT_FLAG_DISCONTINUITY)
        pkt.flags |= FLAGON_PKT_FLAG_DISCONTINUITY;
    pkt.pts = params->pts;
    pkt.duration = params->duration;

    return ntstatus_from_flagon( flagon_audio_decoder_process_input(
        (flagon_audio_decoder_t *)(UINT_PTR)params->decoder.handle, &pkt ) );
}

NTSTATUS audio_decoder_process_output( void *arg )
{
    struct audio_decoder_output_params *params = arg;
    struct flagon_audio_out_info out_info;
    flagon_status_t st;

    memset( &params->info, 0, sizeof(params->info) );
    st = flagon_audio_decoder_process_output(
        (flagon_audio_decoder_t *)(UINT_PTR)params->decoder.handle,
        (void *)(UINT_PTR)params->dst, params->dst_capacity, &out_info );
    if (st == FLAGON_OK)
    {
        params->info.size = out_info.size;
        params->info.remaining = out_info.remaining;
        params->info.pts = out_info.pts;
        params->info.duration = out_info.duration;
        if (out_info.flags & FLAGON_OUT_FLAG_HAS_PTS)
            params->info.flags |= WINEDMO_DECODER_OUT_FLAG_HAS_PTS;
    }
    return ntstatus_from_flagon( st );
}

NTSTATUS audio_decoder_drain( void *arg )
{
    struct audio_decoder_op_params *params = arg;

    return ntstatus_from_flagon( flagon_audio_decoder_drain(
        (flagon_audio_decoder_t *)(UINT_PTR)params->decoder.handle ) );
}

NTSTATUS audio_decoder_flush( void *arg )
{
    struct audio_decoder_op_params *params = arg;

    return ntstatus_from_flagon( flagon_audio_decoder_flush(
        (flagon_audio_decoder_t *)(UINT_PTR)params->decoder.handle ) );
}

/* ---------------- Video Decoder ---------------- */

NTSTATUS video_decoder_check( void *arg )
{
    struct video_decoder_check_params *params = arg;

    return ntstatus_from_flagon( flagon_video_decoder_check(
        video_codec_from_subtype( &params->subtype ) ) );
}

NTSTATUS video_decoder_create( void *arg )
{
    struct video_decoder_create_params *params = arg;
    const struct winedmo_video_decoder_config *src = &params->cfg;
    struct flagon_video_decoder_config cfg;
    flagon_video_decoder_t *dec = NULL;
    flagon_status_t st;

    memset( &cfg, 0, sizeof(cfg) );
    cfg.codec = video_codec_from_subtype( &src->subtype );
    cfg.codec_tag = src->subtype.Data1;
    cfg.width = src->width;
    cfg.height = src->height;
    if (src->flags & WINEDMO_VIDEO_DECODER_FLAG_LOW_LATENCY)
        cfg.flags |= FLAGON_VIDEO_DEC_FLAG_LOW_LATENCY;
    if (src->flags & WINEDMO_VIDEO_DECODER_FLAG_ALIGN_16)
        cfg.flags |= FLAGON_VIDEO_DEC_FLAG_ALIGN_16;
    if (src->flags & WINEDMO_VIDEO_DECODER_FLAG_EDGE_REPLICATE)
        cfg.flags |= FLAGON_VIDEO_DEC_FLAG_EDGE_REPLICATE;
    fill_video_format( &cfg.output, &src->output );

    st = flagon_video_decoder_create( &cfg, (const void *)(UINT_PTR)params->extradata,
                                      params->extradata_size, &dec );
    if (st != FLAGON_OK)
    {
        WARN( "flagon_video_decoder_create failed (%d) for subtype %s\n",
              st, debugstr_guid( &src->subtype ) );
        return ntstatus_from_flagon( st );
    }

    params->decoder.handle = (UINT_PTR)dec;
    return STATUS_SUCCESS;
}

NTSTATUS video_decoder_set_output_format( void *arg )
{
    struct video_decoder_set_output_format_params *params = arg;
    struct flagon_video_format out_fmt;

    fill_video_format( &out_fmt, &params->output );
    return ntstatus_from_flagon( flagon_video_decoder_set_output_format(
        (flagon_video_decoder_t *)(UINT_PTR)params->decoder.handle, &out_fmt ) );
}

NTSTATUS video_decoder_destroy( void *arg )
{
    struct video_decoder_destroy_params *params = arg;

    flagon_video_decoder_destroy( (flagon_video_decoder_t *)(UINT_PTR)params->decoder.handle );
    return STATUS_SUCCESS;
}

NTSTATUS video_decoder_process_input( void *arg )
{
    struct video_decoder_input_params *params = arg;
    struct flagon_packet pkt;

    pkt.data = (const void *)(UINT_PTR)params->data;
    pkt.size = params->size;
    pkt.flags = 0;
    if (params->flags & WINEDMO_DECODER_PKT_FLAG_HAS_PTS)
        pkt.flags |= FLAGON_PKT_FLAG_HAS_PTS;
    if (params->flags & WINEDMO_DECODER_PKT_FLAG_DISCONTINUITY)
        pkt.flags |= FLAGON_PKT_FLAG_DISCONTINUITY;
    pkt.pts = params->pts;
    pkt.duration = params->duration;

    return ntstatus_from_flagon( flagon_video_decoder_process_input(
        (flagon_video_decoder_t *)(UINT_PTR)params->decoder.handle, &pkt ) );
}

NTSTATUS video_decoder_process_output( void *arg )
{
    struct video_decoder_output_params *params = arg;
    struct flagon_video_out_info out_info;
    flagon_status_t st;

    memset( &params->info, 0, sizeof(params->info) );
    st = flagon_video_decoder_process_output(
        (flagon_video_decoder_t *)(UINT_PTR)params->decoder.handle,
        (void *)(UINT_PTR)params->dst, params->dst_capacity, params->dst_stride, &out_info );
    if (st == FLAGON_ERR_MEDIA_CHANGED)
    {
        params->info.width = out_info.width;
        params->info.height = out_info.height;
    }
    else if (st == FLAGON_OK)
    {
        params->info.size = out_info.size;
        params->info.width = out_info.width;
        params->info.height = out_info.height;
        params->info.pts = out_info.pts;
        params->info.duration = out_info.duration;
        if (out_info.flags & FLAGON_OUT_FLAG_HAS_PTS)
            params->info.flags |= WINEDMO_DECODER_OUT_FLAG_HAS_PTS;
        if (out_info.flags & FLAGON_OUT_FLAG_KEYFRAME)
            params->info.flags |= WINEDMO_DECODER_OUT_FLAG_KEYFRAME;
    }
    return ntstatus_from_flagon( st );
}

NTSTATUS video_decoder_drain( void *arg )
{
    struct video_decoder_op_params *params = arg;

    return ntstatus_from_flagon( flagon_video_decoder_drain(
        (flagon_video_decoder_t *)(UINT_PTR)params->decoder.handle ) );
}

NTSTATUS video_decoder_flush( void *arg )
{
    struct video_decoder_op_params *params = arg;

    return ntstatus_from_flagon( flagon_video_decoder_flush(
        (flagon_video_decoder_t *)(UINT_PTR)params->decoder.handle ) );
}

#else

#include "unix_private.h"

NTSTATUS audio_decoder_check( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS audio_decoder_create( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS audio_decoder_destroy( void *arg ) { return STATUS_SUCCESS; }
NTSTATUS audio_decoder_process_input( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS audio_decoder_process_output( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS audio_decoder_drain( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS audio_decoder_flush( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS video_decoder_check( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS video_decoder_create( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS video_decoder_set_output_format( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS video_decoder_destroy( void *arg ) { return STATUS_SUCCESS; }
NTSTATUS video_decoder_process_input( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS video_decoder_process_output( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS video_decoder_drain( void *arg ) { return STATUS_NOT_SUPPORTED; }
NTSTATUS video_decoder_flush( void *arg ) { return STATUS_NOT_SUPPORTED; }

#endif /* HAVE_FFMPEG */
