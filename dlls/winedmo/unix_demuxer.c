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

#endif /* HAVE_FFMPEG */
