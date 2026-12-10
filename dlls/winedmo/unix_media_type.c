/*
 * Copyright 2024 Rémi Bernon for CodeWeavers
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

#include "initguid.h"
#include "unix_private.h"

#include "d3d9.h"
#include "mfapi.h"
#include "uuids.h"

#include "wine/debug.h"

#ifdef HAVE_FFMPEG

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

DEFINE_MEDIATYPE_GUID( MFVideoFormat_ABGR32, D3DFMT_A8B8G8R8 );

static void wave_format_ex_init( const struct flagon_stream_info *info, WAVEFORMATEX *format,
                                 UINT32 format_size, WORD format_tag )
{
    memset( format, 0, format_size );
    format->cbSize = format_size - sizeof(*format);
    format->wFormatTag = format_tag;
    format->nChannels = info->channels;
    format->nSamplesPerSec = info->sample_rate;
    format->wBitsPerSample = info->bits_per_sample;
    format->nBlockAlign = info->block_align;
    format->nAvgBytesPerSec = info->avg_bytes_per_sec;
}

static NTSTATUS wave_format_extensible_from_info( const struct flagon_stream_info *info,
                                                  WAVEFORMATEXTENSIBLE *format, UINT32 *format_size,
                                                  UINT wave_format_size, const GUID *subtype )
{
    UINT32 capacity = *format_size;

    *format_size = max( wave_format_size, (UINT)(sizeof(*format) + info->extradata_size) );
    if (*format_size > capacity) return STATUS_BUFFER_TOO_SMALL;

    wave_format_ex_init( info, &format->Format, *format_size, WAVE_FORMAT_EXTENSIBLE );
    if (info->extradata_size && info->extradata)
        memcpy( format + 1, info->extradata, info->extradata_size );
    format->Samples.wValidBitsPerSample = 0;
    format->dwChannelMask = info->channel_mask;
    format->SubFormat = *subtype;
    return STATUS_SUCCESS;
}

static NTSTATUS wave_format_ex_from_info( const struct flagon_stream_info *info,
                                          WAVEFORMATEX *format, UINT32 *format_size,
                                          UINT32 wave_format_size, WORD format_tag )
{
    UINT32 capacity = *format_size;

    *format_size = max( wave_format_size, (UINT32)(sizeof(*format) + info->extradata_size) );
    if (*format_size > capacity) return STATUS_BUFFER_TOO_SMALL;

    wave_format_ex_init( info, format, *format_size, format_tag );
    if (info->extradata_size && info->extradata)
        memcpy( format + 1, info->extradata, info->extradata_size );
    return STATUS_SUCCESS;
}

static NTSTATUS heaac_wave_format_from_info( const struct flagon_stream_info *info,
                                             HEAACWAVEINFO *format, UINT32 *format_size )
{
    UINT32 capacity = *format_size;

    *format_size = sizeof(*format) + info->extradata_size;
    if (*format_size > capacity) return STATUS_BUFFER_TOO_SMALL;

    wave_format_ex_init( info, &format->wfx, *format_size, WAVE_FORMAT_MPEG_HEAAC );
    if (info->extradata_size && info->extradata)
        memcpy( format + 1, info->extradata, info->extradata_size );
    format->wPayloadType = 0;
    format->wAudioProfileLevelIndication = 0;
    format->wStructType = 0;
    return STATUS_SUCCESS;
}

static NTSTATUS audio_format_from_info( const struct flagon_stream_info *info,
                                        void *format, UINT32 *format_size )
{
    UINT wave_format_size = sizeof(WAVEFORMATEX);
    UINT channels = info->channels ? info->channels : 1;

    switch (info->codec_kind)
    {
    case FLAGON_DEMUX_CODEC_AAC:
        return heaac_wave_format_from_info( info, format, format_size );
    case FLAGON_DEMUX_CODEC_MP1:
        wave_format_size = sizeof(MPEG1WAVEFORMAT);
        break;
    case FLAGON_DEMUX_CODEC_MP3:
        wave_format_size = sizeof(MPEGLAYER3WAVEFORMAT);
        break;
    case FLAGON_DEMUX_CODEC_WMAV1:
        wave_format_size = sizeof(MSAUDIO1WAVEFORMAT);
        break;
    case FLAGON_DEMUX_CODEC_WMAV2:
        wave_format_size = sizeof(WMAUDIO2WAVEFORMAT);
        break;
    case FLAGON_DEMUX_CODEC_WMAPRO:
    case FLAGON_DEMUX_CODEC_WMAVOICE:
    case FLAGON_DEMUX_CODEC_WMALOSSLESS:
        wave_format_size = sizeof(WMAUDIO3WAVEFORMAT);
        break;
    default:
        break;
    }

    if (info->codec_tag == WAVE_FORMAT_EXTENSIBLE || (info->codec_tag >> 16) ||
        channels > 2 || info->codec_kind == FLAGON_DEMUX_CODEC_VORBIS)
    {
        GUID subtype = MFAudioFormat_Base;

        if (info->codec_kind == FLAGON_DEMUX_CODEC_VORBIS) subtype = MFAudioFormat_Vorbis;
        else subtype.Data1 = info->codec_tag;

        wave_format_size += sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        return wave_format_extensible_from_info( info, format, format_size, wave_format_size, &subtype );
    }

    return wave_format_ex_from_info( info, format, format_size, wave_format_size, info->codec_tag );
}

static GUID subtype_from_raw_pix( flagon_demux_raw_pix_fmt_t fmt )
{
    switch (fmt)
    {
    case FLAGON_DEMUX_RAW_PIX_I420:   return MFVideoFormat_I420;
    case FLAGON_DEMUX_RAW_PIX_YUY2:   return MFVideoFormat_YUY2;
    case FLAGON_DEMUX_RAW_PIX_UYVY:   return MFVideoFormat_UYVY;
    case FLAGON_DEMUX_RAW_PIX_RGB32:  return MFVideoFormat_RGB32;
    case FLAGON_DEMUX_RAW_PIX_ABGR32: return MFVideoFormat_ABGR32;
    case FLAGON_DEMUX_RAW_PIX_ARGB32: return MFVideoFormat_ARGB32;
    case FLAGON_DEMUX_RAW_PIX_RGB24:  return MFVideoFormat_RGB24;
    case FLAGON_DEMUX_RAW_PIX_NV12:   return MFVideoFormat_NV12;
    case FLAGON_DEMUX_RAW_PIX_NV21:   return MFVideoFormat_NV21;
    case FLAGON_DEMUX_RAW_PIX_P010:   return MFVideoFormat_P010;
    case FLAGON_DEMUX_RAW_PIX_RGB565: return MFVideoFormat_RGB565;
    case FLAGON_DEMUX_RAW_PIX_RGB555: return MFVideoFormat_RGB555;
    case FLAGON_DEMUX_RAW_PIX_RGB8:   return MFVideoFormat_RGB8;
    default:                          return MFVideoFormat_Base;
    }
}

static NTSTATUS video_format_from_info( const struct flagon_stream_info *info, MFVIDEOFORMAT *format,
                                        UINT32 *format_size, UINT32 align )
{
    UINT32 capacity = *format_size;

    *format_size = sizeof(*format) + info->extradata_size;
    if (*format_size > capacity) return STATUS_BUFFER_TOO_SMALL;

    memset( format, 0, *format_size );
    format->dwSize = *format_size;

    if (info->codec_kind == FLAGON_DEMUX_CODEC_RAWVIDEO && info->raw_pix_fmt != FLAGON_DEMUX_RAW_PIX_NONE)
        format->guidFormat = subtype_from_raw_pix( info->raw_pix_fmt );
    else
    {
        format->guidFormat = MFVideoFormat_Base;
        switch (info->codec_kind)
        {
        case FLAGON_DEMUX_CODEC_MPEG1VIDEO: format->guidFormat = MEDIASUBTYPE_MPEG1Payload; break;
        case FLAGON_DEMUX_CODEC_H264:       format->guidFormat.Data1 = MFVideoFormat_H264.Data1; break;
        case FLAGON_DEMUX_CODEC_VP9:        format->guidFormat.Data1 = MFVideoFormat_VP90.Data1; break;
        case FLAGON_DEMUX_CODEC_AV1:        format->guidFormat.Data1 = MFVideoFormat_AV1.Data1; break;
        case FLAGON_DEMUX_CODEC_HEVC:       format->guidFormat.Data1 = MFVideoFormat_HEVC.Data1; break;
        default:                            format->guidFormat.Data1 = info->codec_tag; break;
        }
    }

    format->videoInfo.dwWidth = (info->width + align) & ~align;
    format->videoInfo.dwHeight = (info->height + align) & ~align;
    if (format->videoInfo.dwWidth != info->width || format->videoInfo.dwHeight != info->height)
    {
        format->videoInfo.MinimumDisplayAperture.Area.cx = info->width;
        format->videoInfo.MinimumDisplayAperture.Area.cy = info->height;
    }
    format->videoInfo.GeometricAperture = format->videoInfo.MinimumDisplayAperture;
    format->videoInfo.PanScanAperture = format->videoInfo.MinimumDisplayAperture;

    if (info->sar_num && info->sar_den)
    {
        format->videoInfo.PixelAspectRatio.Numerator = info->sar_num;
        format->videoInfo.PixelAspectRatio.Denominator = info->sar_den;
    }
    else
    {
        format->videoInfo.PixelAspectRatio.Numerator = 1;
        format->videoInfo.PixelAspectRatio.Denominator = 1;
    }

    if (info->fps_num && info->fps_den)
    {
        format->videoInfo.FramesPerSecond.Numerator = info->fps_num;
        format->videoInfo.FramesPerSecond.Denominator = info->fps_den;
    }

    if (info->extradata_size && info->extradata)
        memcpy( format + 1, info->extradata, info->extradata_size );

    return STATUS_SUCCESS;
}

NTSTATUS media_type_from_stream_info( const struct flagon_stream_info *info, UINT32 align,
                                      struct media_type *media_type )
{
    if (info->media_type == FLAGON_STREAM_TYPE_AUDIO)
    {
        media_type->major = MFMediaType_Audio;
        return audio_format_from_info( info, media_type->audio, &media_type->format_size );
    }

    if (info->media_type == FLAGON_STREAM_TYPE_VIDEO)
    {
        media_type->major = MFMediaType_Video;
        return video_format_from_info( info, media_type->video, &media_type->format_size, align );
    }

    FIXME( "Unknown stream media_type %u\n", info->media_type );
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* HAVE_FFMPEG */
