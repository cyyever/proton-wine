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

#ifndef __WINE_WINEDMO_H
#define __WINE_WINEDMO_H

#include <stddef.h>
#include <stdarg.h>

#include "windef.h"
#include "winbase.h"
#include "winternl.h"

#include "mfapi.h"

union winedmo_format
{
    WAVEFORMATEX audio;
    MFVIDEOFORMAT video;
};

struct winedmo_stream
{
    NTSTATUS (CDECL *p_seek)( struct winedmo_stream *stream, UINT64 *pos );
    NTSTATUS (CDECL *p_read)( struct winedmo_stream *stream, BYTE *buffer, ULONG *size );
};

struct winedmo_demuxer { UINT64 handle; };

#define WINEDMO_DEMUX_FLAG_HAS_PTS      1
#define WINEDMO_DEMUX_FLAG_HAS_DTS      2
#define WINEDMO_DEMUX_FLAG_HAS_DURATION 4
#define WINEDMO_DEMUX_FLAG_SYNC_POINT   8

struct winedmo_demux_packet
{
    UINT32 stream;
    UINT32 size;
    UINT32 flags;
    UINT32 pad;
    INT64 pts;
    INT64 dts;
    INT64 duration;
};

NTSTATUS CDECL winedmo_demuxer_check( const char *mime_type );
NTSTATUS CDECL winedmo_demuxer_create( const WCHAR *url, struct winedmo_stream *stream, UINT64 stream_size, INT64 *duration,
                                       UINT *stream_count, WCHAR *mime_type, struct winedmo_demuxer *demuxer );
NTSTATUS CDECL winedmo_demuxer_destroy( struct winedmo_demuxer *demuxer );
NTSTATUS CDECL winedmo_demuxer_read( struct winedmo_demuxer demuxer, UINT *stream, DMO_OUTPUT_DATA_BUFFER *buffer, UINT *buffer_size );
NTSTATUS CDECL winedmo_demuxer_read_raw( struct winedmo_demuxer demuxer, void *dst, UINT32 capacity,
                                         struct winedmo_demux_packet *pkt );
NTSTATUS CDECL winedmo_demuxer_seek( struct winedmo_demuxer demuxer, INT64 timestamp );
NTSTATUS CDECL winedmo_demuxer_stream_lang( struct winedmo_demuxer demuxer, UINT stream, WCHAR *buffer, UINT len );
NTSTATUS CDECL winedmo_demuxer_stream_name( struct winedmo_demuxer demuxer, UINT stream, WCHAR *buffer, UINT len );
NTSTATUS CDECL winedmo_demuxer_stream_type( struct winedmo_demuxer demuxer, UINT stream,
                                            GUID *major, union winedmo_format **format );

struct winedmo_video_converter { UINT64 handle; };

struct winedmo_video_format
{
    GUID subtype;
    UINT32 width;
    UINT32 height;
    INT32 stride;       /* signed: negative = bottom-up RGB, 0 = default top-down */
    UINT32 color_range; /* 0 = limited (16-235), 1 = full (0-255) */
    UINT32 color_space; /* 0 = auto (BT.601 SD / BT.709 HD), 1 = BT.601, 2 = BT.709 */
};

NTSTATUS CDECL winedmo_video_converter_create( const struct winedmo_video_format *input,
                                               const struct winedmo_video_format *output,
                                               struct winedmo_video_converter *converter );
NTSTATUS CDECL winedmo_video_converter_destroy( struct winedmo_video_converter *converter );
NTSTATUS CDECL winedmo_video_converter_convert( struct winedmo_video_converter converter,
                                                const void *src, UINT32 src_size,
                                                void *dst, UINT32 dst_size );

struct winedmo_audio_resampler { UINT64 handle; };

struct winedmo_audio_format
{
    UINT32 format_tag;      /* WAVE_FORMAT_PCM (1) or WAVE_FORMAT_IEEE_FLOAT (3) */
    UINT32 channels;
    UINT32 sample_rate;
    UINT32 bits_per_sample; /* 8, 16, 24, 32 */
    UINT32 channel_mask;    /* 0 = default layout for channel count */
};

struct winedmo_decoder_packet;
struct winedmo_decoder_output_info;

NTSTATUS CDECL winedmo_audio_resampler_create( const struct winedmo_audio_format *input,
                                               const struct winedmo_audio_format *output,
                                               struct winedmo_audio_resampler *resampler );
NTSTATUS CDECL winedmo_audio_resampler_destroy( struct winedmo_audio_resampler *resampler );
NTSTATUS CDECL winedmo_audio_resampler_push( struct winedmo_audio_resampler resampler,
                                             const struct winedmo_decoder_packet *pkt );
NTSTATUS CDECL winedmo_audio_resampler_pull( struct winedmo_audio_resampler resampler,
                                             void *dst, UINT32 dst_capacity,
                                             struct winedmo_decoder_output_info *info );
NTSTATUS CDECL winedmo_audio_resampler_drain( struct winedmo_audio_resampler resampler );
NTSTATUS CDECL winedmo_audio_resampler_flush( struct winedmo_audio_resampler resampler );

struct winedmo_decoder { UINT64 handle; };

#define WINEDMO_AUDIO_DECODER_FLAG_PARSE_STREAM 1

struct winedmo_audio_decoder_config
{
    GUID subtype;
    UINT32 channels;
    UINT32 sample_rate;
    UINT32 bits_per_sample;
    UINT32 block_align;
    UINT32 avg_bytes_per_sec;
    UINT32 payload_type;      /* AAC HEAACWAVEINFO wPayloadType: 0=raw, 1=ADTS, 3=LOAS */
    UINT32 channel_mask;      /* input channel mask (0 = default) */
    UINT32 flags;
    struct winedmo_audio_format output;
};

#define WINEDMO_DECODER_PKT_FLAG_HAS_PTS       1
#define WINEDMO_DECODER_PKT_FLAG_DISCONTINUITY 2

struct winedmo_decoder_packet
{
    const void *data;
    UINT32 size;
    UINT32 flags;
    INT64 pts;                /* 100ns MF units */
    INT64 duration;           /* 100ns MF units */
};

#define WINEDMO_DECODER_OUT_FLAG_HAS_PTS       1
#define WINEDMO_DECODER_OUT_FLAG_KEYFRAME      2

struct winedmo_decoder_output_info
{
    UINT32 size;              /* bytes written to dst */
    union
    {
        UINT32 remaining;     /* audio: bytes still queued in FIFO after this read */
        UINT32 width;         /* video: decoded frame width (also set on STATUS_MEDIA_CHANGED) */
    };
    INT64 pts;                /* 100ns MF units */
    INT64 duration;           /* 100ns MF units */
    UINT32 flags;
    union
    {
        UINT32 pad;
        UINT32 height;        /* video: decoded frame height (also set on STATUS_MEDIA_CHANGED) */
    };
};

NTSTATUS CDECL winedmo_audio_decoder_check( const GUID *subtype );
NTSTATUS CDECL winedmo_audio_decoder_create( const struct winedmo_audio_decoder_config *cfg,
                                             const void *extradata, UINT32 extradata_size,
                                             struct winedmo_decoder *out );
NTSTATUS CDECL winedmo_audio_decoder_destroy( struct winedmo_decoder *dec );
NTSTATUS CDECL winedmo_audio_decoder_process_input( struct winedmo_decoder dec,
                                                    const struct winedmo_decoder_packet *pkt );
NTSTATUS CDECL winedmo_audio_decoder_process_output( struct winedmo_decoder dec,
                                                     void *dst, UINT32 dst_capacity,
                                                     struct winedmo_decoder_output_info *info );
NTSTATUS CDECL winedmo_audio_decoder_drain( struct winedmo_decoder dec );
NTSTATUS CDECL winedmo_audio_decoder_flush( struct winedmo_decoder dec );

#define WINEDMO_VIDEO_DECODER_FLAG_LOW_LATENCY     1
#define WINEDMO_VIDEO_DECODER_FLAG_ALIGN_16        2
#define WINEDMO_VIDEO_DECODER_FLAG_EDGE_REPLICATE  4

struct winedmo_video_decoder_config
{
    GUID subtype;
    UINT32 width;
    UINT32 height;
    UINT32 flags;
    UINT32 pad;
    struct winedmo_video_format output;
};

NTSTATUS CDECL winedmo_video_decoder_check( const GUID *subtype );
NTSTATUS CDECL winedmo_video_decoder_create( const struct winedmo_video_decoder_config *cfg,
                                             const void *extradata, UINT32 extradata_size,
                                             struct winedmo_decoder *out );
NTSTATUS CDECL winedmo_video_decoder_set_output_format( struct winedmo_decoder dec,
                                                        const struct winedmo_video_format *out );
NTSTATUS CDECL winedmo_video_decoder_destroy( struct winedmo_decoder *dec );
NTSTATUS CDECL winedmo_video_decoder_process_input( struct winedmo_decoder dec,
                                                    const struct winedmo_decoder_packet *pkt );
NTSTATUS CDECL winedmo_video_decoder_process_output( struct winedmo_decoder dec,
                                                     void *dst, UINT32 dst_capacity,
                                                     INT32 dst_stride,
                                                     struct winedmo_decoder_output_info *info );
NTSTATUS CDECL winedmo_video_decoder_drain( struct winedmo_decoder dec );
NTSTATUS CDECL winedmo_video_decoder_flush( struct winedmo_decoder dec );

struct winedmo_reader
{
    UINT64 handle;
};

#define WINEDMO_READER_SAMPLE_FLAG_CLEANPOINT    0x1
#define WINEDMO_READER_SAMPLE_FLAG_DISCONTINUITY 0x2

struct winedmo_reader_sample_info
{
    UINT32 stream;
    UINT32 size;
    UINT64 pts;
    UINT64 duration;
    UINT32 flags;
    UINT32 video_width;
    UINT32 video_height;
    UINT32 pad;
};

NTSTATUS CDECL winedmo_reader_create( struct winedmo_demuxer demuxer, UINT32 stream_count,
                                      struct winedmo_reader *out );
NTSTATUS CDECL winedmo_reader_destroy( struct winedmo_reader *reader );
NTSTATUS CDECL winedmo_reader_configure_video( struct winedmo_reader reader, UINT32 stream_idx,
                                               const struct winedmo_video_decoder_config *dec_cfg,
                                               const void *extradata, UINT32 extradata_size,
                                               UINT32 is_raw,
                                               const struct winedmo_video_format *raw_in_fmt,
                                               UINT64 default_duration, UINT32 reset_if_started );
NTSTATUS CDECL winedmo_reader_configure_audio( struct winedmo_reader reader, UINT32 stream_idx,
                                               const struct winedmo_audio_decoder_config *dec_cfg,
                                               const void *extradata, UINT32 extradata_size,
                                               UINT32 is_raw,
                                               const struct winedmo_audio_format *raw_in_fmt,
                                               UINT32 max_chunk_bytes, UINT32 reset_if_started );
NTSTATUS CDECL winedmo_reader_set_stream_mode( struct winedmo_reader reader, UINT32 stream_idx,
                                               INT32 selected, INT32 read_compressed );
NTSTATUS CDECL winedmo_reader_seek( struct winedmo_reader reader, INT64 start_pts,
                                    UINT32 has_stop, INT64 stop_pts );
NTSTATUS CDECL winedmo_reader_read_sample( struct winedmo_reader reader, INT32 target_stream,
                                           void *dst, UINT32 dst_capacity,
                                           struct winedmo_reader_sample_info *info );

#endif /* __WINE_WINEDMO_H */
