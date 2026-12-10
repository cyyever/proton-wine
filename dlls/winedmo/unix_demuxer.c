/*
 * Thin Wine unixcall bridge to the C++26 Flagon Media Engine demuxer.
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
#include "unix_private.h"

#include "wine/debug.h"

#ifdef HAVE_FFMPEG

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

struct winedmo_unix_demuxer
{
    flagon_demuxer_t *impl;
    struct stream_context *stream_context;
};

static struct winedmo_unix_demuxer *get_demuxer( struct winedmo_demuxer demuxer )
{
    return (struct winedmo_unix_demuxer *)(UINT_PTR)demuxer.handle;
}

NTSTATUS demuxer_check( void *arg )
{
    struct demuxer_check_params *params = arg;
    return ntstatus_from_flagon( flagon_demuxer_check( params->mime_type ) );
}

NTSTATUS demuxer_create( void *arg )
{
    struct demuxer_create_params *params = arg;
    struct stream_context *ctx = (struct stream_context *)(UINT_PTR)params->context;
    const char *url = (const char *)(UINT_PTR)params->url;
    struct flagon_demux_open_info open_info;
    struct winedmo_unix_demuxer *d;
    flagon_status_t st;

    TRACE( "context %p, url %s\n", ctx, debugstr_a(url) );

    if (!(d = calloc( 1, sizeof(*d) ))) return STATUS_NO_MEMORY;
    d->stream_context = ctx;

    st = flagon_demuxer_create( url, unix_read_callback, unix_seek_callback, ctx, &open_info, &d->impl );
    if (st != FLAGON_OK)
    {
        WARN( "flagon_demuxer_create failed (%d)\n", st );
        free( d );
        return ntstatus_from_flagon( st );
    }

    params->demuxer.handle = (UINT_PTR)d;
    params->stream_count = open_info.stream_count;
    params->duration = open_info.duration;
    memcpy( params->mime_type, open_info.mime_type, sizeof(params->mime_type) );
    return STATUS_SUCCESS;
}

NTSTATUS demuxer_destroy( void *arg )
{
    struct demuxer_destroy_params *params = arg;
    struct winedmo_unix_demuxer *d = get_demuxer( params->demuxer );

    TRACE( "demuxer %p\n", d );
    if (!d) return STATUS_SUCCESS;

    params->context = (UINT_PTR)d->stream_context;
    flagon_demuxer_destroy( d->impl );
    free( d );
    return STATUS_SUCCESS;
}

NTSTATUS demuxer_read( void *arg )
{
    struct demuxer_read_params *params = arg;
    struct winedmo_unix_demuxer *d = get_demuxer( params->demuxer );
    struct flagon_demux_packet_info pkt_info;
    flagon_status_t st;

    if (!d) return STATUS_INVALID_PARAMETER;

    st = flagon_demuxer_read( d->impl, (void *)(UINT_PTR)params->sample.data,
                              (uint32_t)params->sample.size, &pkt_info );
    params->sample.size = pkt_info.size;
    if (st != FLAGON_OK) return ntstatus_from_flagon( st );

    params->stream = pkt_info.stream;
    params->sample.pts = pkt_info.pts;
    params->sample.dts = pkt_info.dts;
    params->sample.duration = pkt_info.duration;
    if (pkt_info.flags & FLAGON_DEMUX_PKT_FLAG_SYNC_POINT)
        params->sample.flags |= SAMPLE_FLAG_SYNC_POINT;
    return STATUS_SUCCESS;
}

NTSTATUS demuxer_seek( void *arg )
{
    struct demuxer_seek_params *params = arg;
    struct winedmo_unix_demuxer *d = get_demuxer( params->demuxer );

    if (!d) return STATUS_INVALID_PARAMETER;
    return ntstatus_from_flagon( flagon_demuxer_seek( d->impl, params->timestamp ) );
}

NTSTATUS demuxer_stream_lang( void *arg )
{
    struct demuxer_stream_lang_params *params = arg;
    struct winedmo_unix_demuxer *d = get_demuxer( params->demuxer );

    if (!d) return STATUS_INVALID_PARAMETER;
    return ntstatus_from_flagon( flagon_demuxer_stream_lang( d->impl, params->stream,
                                                             params->buffer, sizeof(params->buffer) ) );
}

NTSTATUS demuxer_stream_name( void *arg )
{
    struct demuxer_stream_name_params *params = arg;
    struct winedmo_unix_demuxer *d = get_demuxer( params->demuxer );

    if (!d) return STATUS_INVALID_PARAMETER;
    return ntstatus_from_flagon( flagon_demuxer_stream_name( d->impl, params->stream,
                                                             params->buffer, sizeof(params->buffer) ) );
}

NTSTATUS demuxer_stream_type( void *arg )
{
    struct demuxer_stream_type_params *params = arg;
    struct winedmo_unix_demuxer *d = get_demuxer( params->demuxer );
    struct flagon_stream_info info;
    flagon_status_t st;

    if (!d) return STATUS_INVALID_PARAMETER;
    if ((st = flagon_demuxer_stream_info( d->impl, params->stream, &info )) != FLAGON_OK)
        return ntstatus_from_flagon( st );

    return media_type_from_stream_info( &info, 0, &params->media_type );
}

/* ---------------- Unified Media Reader Pipeline ---------------- */

NTSTATUS reader_create( void *arg )
{
    struct reader_create_params *params = arg;
    struct winedmo_unix_demuxer *d = get_demuxer( params->demuxer );
    flagon_reader_t *reader = NULL;
    flagon_status_t st;

    if (!d) return STATUS_INVALID_PARAMETER;
    st = flagon_reader_create( d->impl, params->stream_count, &reader );
    if (st != FLAGON_OK) return ntstatus_from_flagon( st );

    params->reader.handle = (UINT_PTR)reader;
    return STATUS_SUCCESS;
}

NTSTATUS reader_destroy( void *arg )
{
    struct reader_destroy_params *params = arg;

    flagon_reader_destroy( (flagon_reader_t *)(UINT_PTR)params->reader.handle );
    return STATUS_SUCCESS;
}

NTSTATUS reader_configure_video( void *arg )
{
    struct reader_configure_video_params *params = arg;
    struct flagon_video_decoder_config cfg = {0};
    struct flagon_video_format raw_in = {0};

    cfg.codec = params->is_raw ? FLAGON_VIDEO_CODEC_NONE : video_codec_from_subtype( &params->dec_cfg.subtype );
    cfg.codec_tag = params->dec_cfg.subtype.Data1;
    cfg.width = params->dec_cfg.width;
    cfg.height = params->dec_cfg.height;
    fill_video_format( &cfg.output, &params->dec_cfg.output );

    if (params->is_raw)
        fill_video_format( &raw_in, &params->raw_in_fmt );

    return ntstatus_from_flagon( flagon_reader_configure_video(
        (flagon_reader_t *)(UINT_PTR)params->reader.handle,
        params->stream_idx, &cfg,
        (const void *)(UINT_PTR)params->extradata, params->extradata_size,
        params->is_raw, params->is_raw ? &raw_in : NULL,
        params->default_duration, params->reset_if_started ) );
}

NTSTATUS reader_configure_audio( void *arg )
{
    struct reader_configure_audio_params *params = arg;
    struct flagon_audio_decoder_config cfg = {0};
    struct flagon_audio_format raw_in = {0};

    cfg.codec = params->is_raw ? FLAGON_AUDIO_CODEC_NONE
                               : audio_codec_from_subtype( &params->dec_cfg.subtype, params->dec_cfg.payload_type );
    cfg.channels = params->dec_cfg.channels;
    cfg.sample_rate = params->dec_cfg.sample_rate;
    cfg.bits_per_sample = params->dec_cfg.bits_per_sample;
    cfg.block_align = params->dec_cfg.block_align;
    cfg.avg_bytes_per_sec = params->dec_cfg.avg_bytes_per_sec;
    cfg.channel_mask = params->dec_cfg.channel_mask;
    cfg.output.sample_fmt = sample_fmt_from_winedmo( &params->dec_cfg.output );
    cfg.output.channels = params->dec_cfg.output.channels;
    cfg.output.sample_rate = params->dec_cfg.output.sample_rate;
    cfg.output.channel_mask = params->dec_cfg.output.channel_mask;

    if (params->is_raw)
    {
        raw_in.sample_fmt = sample_fmt_from_winedmo( &params->raw_in_fmt );
        raw_in.channels = params->raw_in_fmt.channels;
        raw_in.sample_rate = params->raw_in_fmt.sample_rate;
        raw_in.channel_mask = params->raw_in_fmt.channel_mask;
    }

    return ntstatus_from_flagon( flagon_reader_configure_audio(
        (flagon_reader_t *)(UINT_PTR)params->reader.handle,
        params->stream_idx, &cfg,
        (const void *)(UINT_PTR)params->extradata, params->extradata_size,
        params->is_raw, params->is_raw ? &raw_in : NULL,
        params->max_chunk_bytes, params->reset_if_started ) );
}

NTSTATUS reader_set_stream_mode( void *arg )
{
    struct reader_set_stream_mode_params *params = arg;

    return ntstatus_from_flagon( flagon_reader_set_stream_mode(
        (flagon_reader_t *)(UINT_PTR)params->reader.handle,
        params->stream_idx, params->selected, params->read_compressed ) );
}

NTSTATUS reader_seek( void *arg )
{
    struct reader_seek_params *params = arg;

    return ntstatus_from_flagon( flagon_reader_seek(
        (flagon_reader_t *)(UINT_PTR)params->reader.handle,
        params->start_pts, params->has_stop, params->stop_pts ) );
}

NTSTATUS reader_read_sample( void *arg )
{
    struct reader_read_sample_params *params = arg;
    struct flagon_reader_sample_info out_info;
    flagon_status_t st;

    memset( &params->info, 0, sizeof(params->info) );
    st = flagon_reader_read_sample( (flagon_reader_t *)(UINT_PTR)params->reader.handle,
                                    params->target_stream,
                                    (void *)(UINT_PTR)params->dst,
                                    params->dst_capacity, &out_info );
    params->info.stream = out_info.stream;
    params->info.size = out_info.size;
    params->info.pts = out_info.pts;
    params->info.duration = out_info.duration;
    params->info.flags = out_info.flags;
    params->info.video_width = out_info.video_width;
    params->info.video_height = out_info.video_height;
    return ntstatus_from_flagon( st );
}

#endif /* HAVE_FFMPEG */
