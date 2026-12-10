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

#ifndef __WINE_WINEDMO_UNIXLIB_H
#define __WINE_WINEDMO_UNIXLIB_H

#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"
#include "ntuser.h"

#include "wine/unixlib.h"
#include "wine/winedmo.h"

struct process_attach_params
{
    UINT64 seek_callback;
    UINT64 read_callback;
};

struct stream_context
{
    UINT64 stream; /* client-side stream handle */
    UINT64 length; /* total length of the stream */
    UINT64 position; /* current position in the stream */

    UINT32 capacity; /* total allocated capacity for the buffer */
    UINT32 size; /* current data size in the buffer */
    BYTE buffer[];
};

C_ASSERT( sizeof(struct stream_context) == offsetof( struct stream_context, buffer[0] ) );

struct seek_callback_params
{
    struct dispatch_callback_params dispatch;
    UINT64 context;
    INT64 offset;
};

struct read_callback_params
{
    struct dispatch_callback_params dispatch;
    UINT64 context;
    INT32 size;
};


enum sample_flag
{
    SAMPLE_FLAG_SYNC_POINT = 1,
    SAMPLE_FLAG_INCOMPLETE = 2,
};

struct sample
{
    UINT32 flags;
    INT64 dts;
    INT64 pts;
    UINT64 duration;
    UINT64 size;
    UINT64 data; /* pointer to user memory */
};


struct media_type
{
    GUID major;
    UINT32 format_size;
    union
    {
        void *format;
        WAVEFORMATEX *audio;
        MFVIDEOFORMAT *video;
        UINT64 __pad;
    };
};


struct demuxer_check_params
{
    char mime_type[256];
};

struct demuxer_create_params
{
    UINT64 url;
    UINT64 context;
    struct winedmo_demuxer demuxer;
    char mime_type[256];
    UINT32 stream_count;
    UINT32 pad;
    INT64 duration;
};

struct demuxer_destroy_params
{
    struct winedmo_demuxer demuxer;
    UINT64 context;
};

struct demuxer_read_params
{
    struct winedmo_demuxer demuxer;
    UINT32 stream;
    struct sample sample;
};

struct demuxer_seek_params
{
    struct winedmo_demuxer demuxer;
    INT64 timestamp;
};

struct demuxer_stream_lang_params
{
    struct winedmo_demuxer demuxer;
    UINT32 stream;
    char buffer[32];
};

struct demuxer_stream_name_params
{
    struct winedmo_demuxer demuxer;
    UINT32 stream;
    char buffer[256];
};

struct demuxer_stream_type_params
{
    struct winedmo_demuxer demuxer;
    UINT32 stream;
    struct media_type media_type;
};


struct video_converter_create_params
{
    struct winedmo_video_format input;
    struct winedmo_video_format output;
    struct winedmo_video_converter converter;
};

struct video_converter_destroy_params
{
    struct winedmo_video_converter converter;
};

struct video_converter_convert_params
{
    struct winedmo_video_converter converter;
    UINT64 src;
    UINT64 dst;
    UINT32 src_size;
    UINT32 dst_size;
};

struct audio_resampler_create_params
{
    struct winedmo_audio_format input;
    struct winedmo_audio_format output;
    struct winedmo_audio_resampler resampler;
};

struct audio_resampler_destroy_params
{
    struct winedmo_audio_resampler resampler;
};

struct audio_resampler_push_params
{
    struct winedmo_audio_resampler resampler;
    UINT64 src;
    UINT32 src_size;
    UINT32 flags;
    INT64 pts;
    INT64 duration;
};

struct audio_resampler_pull_params
{
    struct winedmo_audio_resampler resampler;
    UINT64 dst;
    UINT32 dst_capacity;
    UINT32 pad;
    struct winedmo_decoder_output_info info;
};

struct audio_resampler_op_params
{
    struct winedmo_audio_resampler resampler;
};

struct audio_decoder_check_params
{
    GUID subtype;
};

struct audio_decoder_create_params
{
    struct winedmo_audio_decoder_config cfg;
    UINT64 extradata;
    UINT32 extradata_size;
    UINT32 pad;
    struct winedmo_decoder decoder;
};

struct audio_decoder_destroy_params
{
    struct winedmo_decoder decoder;
};

struct audio_decoder_input_params
{
    struct winedmo_decoder decoder;
    UINT64 data;
    UINT32 size;
    UINT32 flags;
    INT64 pts;
    INT64 duration;
};

struct audio_decoder_output_params
{
    struct winedmo_decoder decoder;
    UINT64 dst;
    UINT32 dst_capacity;
    UINT32 pad;
    struct winedmo_decoder_output_info info;
};

struct audio_decoder_op_params
{
    struct winedmo_decoder decoder;
};

struct video_decoder_check_params
{
    GUID subtype;
};

struct video_decoder_create_params
{
    struct winedmo_video_decoder_config cfg;
    UINT64 extradata;
    UINT32 extradata_size;
    UINT32 pad;
    struct winedmo_decoder decoder;
};

struct video_decoder_set_output_format_params
{
    struct winedmo_decoder decoder;
    struct winedmo_video_format output;
};

struct video_decoder_destroy_params
{
    struct winedmo_decoder decoder;
};

struct video_decoder_input_params
{
    struct winedmo_decoder decoder;
    UINT64 data;
    UINT32 size;
    UINT32 flags;
    INT64 pts;
    INT64 duration;
};

struct video_decoder_output_params
{
    struct winedmo_decoder decoder;
    UINT64 dst;
    UINT32 dst_capacity;
    INT32 dst_stride;
    struct winedmo_decoder_output_info info;
};

struct video_decoder_op_params
{
    struct winedmo_decoder decoder;
};

struct reader_create_params
{
    struct winedmo_demuxer demuxer;
    UINT32 stream_count;
    UINT32 pad;
    struct winedmo_reader reader;
};

struct reader_destroy_params
{
    struct winedmo_reader reader;
};

struct reader_configure_video_params
{
    struct winedmo_reader reader;
    struct winedmo_video_decoder_config dec_cfg;
    struct winedmo_video_format raw_in_fmt;
    UINT64 extradata;
    UINT64 default_duration;
    UINT32 stream_idx;
    UINT32 extradata_size;
    UINT32 is_raw;
    UINT32 reset_if_started;
};

struct reader_configure_audio_params
{
    struct winedmo_reader reader;
    struct winedmo_audio_decoder_config dec_cfg;
    struct winedmo_audio_format raw_in_fmt;
    UINT64 extradata;
    UINT32 stream_idx;
    UINT32 extradata_size;
    UINT32 is_raw;
    UINT32 max_chunk_bytes;
    UINT32 reset_if_started;
    UINT32 pad;
};

struct reader_set_stream_mode_params
{
    struct winedmo_reader reader;
    UINT32 stream_idx;
    INT32 selected;
    INT32 read_compressed;
    UINT32 pad;
};

struct reader_seek_params
{
    struct winedmo_reader reader;
    INT64 start_pts;
    INT64 stop_pts;
    UINT32 has_stop;
    UINT32 pad;
};

struct reader_read_sample_params
{
    struct winedmo_reader reader;
    UINT64 dst;
    INT32 target_stream;
    UINT32 dst_capacity;
    struct winedmo_reader_sample_info info;
};


enum unix_funcs
{
    unix_process_attach,

    unix_demuxer_check,
    unix_demuxer_create,
    unix_demuxer_destroy,
    unix_demuxer_read,
    unix_demuxer_seek,
    unix_demuxer_stream_lang,
    unix_demuxer_stream_name,
    unix_demuxer_stream_type,

    unix_video_converter_create,
    unix_video_converter_destroy,
    unix_video_converter_convert,

    unix_audio_resampler_create,
    unix_audio_resampler_destroy,
    unix_audio_resampler_push,
    unix_audio_resampler_pull,
    unix_audio_resampler_drain,
    unix_audio_resampler_flush,

    unix_audio_decoder_check,
    unix_audio_decoder_create,
    unix_audio_decoder_destroy,
    unix_audio_decoder_process_input,
    unix_audio_decoder_process_output,
    unix_audio_decoder_drain,
    unix_audio_decoder_flush,

    unix_video_decoder_check,
    unix_video_decoder_create,
    unix_video_decoder_set_output_format,
    unix_video_decoder_destroy,
    unix_video_decoder_process_input,
    unix_video_decoder_process_output,
    unix_video_decoder_drain,
    unix_video_decoder_flush,

    unix_reader_create,
    unix_reader_destroy,
    unix_reader_configure_video,
    unix_reader_configure_audio,
    unix_reader_set_stream_mode,
    unix_reader_seek,
    unix_reader_read_sample,

    unix_funcs_count,
};

#define UNIX_CALL( func, params ) (__wine_unixlib_handle ? WINE_UNIX_CALL( unix_##func, params ) : STATUS_PROCEDURE_NOT_FOUND)

#endif /* __WINE_WINEDMO_UNIXLIB_H */
