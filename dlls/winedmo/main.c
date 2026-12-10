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

#define COBJMACROS
#include "unixlib.h"
#include "winnls.h"
#include "mfidl.h"

#include "wine/debug.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);


static struct stream_context *stream_context_create( struct winedmo_stream *stream, UINT64 stream_size )
{
    static const UINT BUFFER_SIZE = 0x40000;
    struct stream_context *context;

    if (!(context = malloc( sizeof(*context) + BUFFER_SIZE ))) return NULL;
    context->stream = (UINT_PTR)stream;
    context->length = stream_size;
    context->position = 0;
    context->capacity = BUFFER_SIZE;
    context->size = 0;

    return context;
}

static void stream_context_destroy( struct stream_context *context )
{
    free( context );
}


static struct stream_context *get_stream_context( UINT64 handle )
{
    return (struct stream_context *)(UINT_PTR)handle;
}

static struct winedmo_stream *get_stream( UINT64 handle )
{
    return (struct winedmo_stream *)(UINT_PTR)handle;
}

static NTSTATUS WINAPI seek_callback( void *args, ULONG size )
{
    struct seek_callback_params *params = args;
    struct stream_context *context = get_stream_context( params->context );
    struct winedmo_stream *stream = get_stream( context->stream );
    NTSTATUS status = STATUS_NOT_IMPLEMENTED;
    UINT64 pos = params->offset;

    TRACE( "stream %p, offset %#I64x\n", stream, params->offset );

    if (!stream->p_seek || (status = stream->p_seek( stream, &pos )))
        WARN( "Failed to seek stream %p, status %#lx\n", stream, status );
    else
        TRACE( "Seeked stream %p to %#I64x\n", stream, pos );

    return NtCallbackReturn( &pos, sizeof(pos), status );
}

static NTSTATUS WINAPI read_callback( void *args, ULONG size )
{
    struct read_callback_params *params = args;
    struct stream_context *context = get_stream_context( params->context );
    struct winedmo_stream *stream = get_stream( context->stream );
    NTSTATUS status = STATUS_NOT_IMPLEMENTED;
    ULONG ret = params->size;

    TRACE( "stream %p, size %#x\n", stream, params->size );

    if (!stream->p_read || (status = stream->p_read( stream, context->buffer, &ret )))
        WARN( "Failed to read from stream %p, status %#lx\n", stream, status );
    else
        TRACE( "Read %#lx bytes from stream %p\n", ret, stream );

    return NtCallbackReturn( &ret, sizeof(ret), status );
}


BOOL WINAPI DllMain( HINSTANCE instance, DWORD reason, void *reserved )
{
    TRACE( "instance %p, reason %lu, reserved %p\n", instance, reason, reserved );

    if (reason == DLL_PROCESS_ATTACH)
    {
        struct process_attach_params params =
        {
            .seek_callback = (UINT_PTR)seek_callback,
            .read_callback = (UINT_PTR)read_callback,
        };
        NTSTATUS status;

        DisableThreadLibraryCalls( instance );

        status = __wine_init_unix_call();
        if (!status) status = UNIX_CALL( process_attach, &params );
        if (status) WARN( "Failed to init unixlib, status %#lx\n", status );
    }

    return TRUE;
}


static void buffer_lock( DMO_OUTPUT_DATA_BUFFER *buffer, struct sample *sample )
{
    BYTE *data;
    HRESULT hr;
    DWORD size;

    if (FAILED(hr = IMediaBuffer_GetBufferAndLength( buffer->pBuffer, &data, &size )))
        ERR( "Failed to get media buffer data %p, hr %#lx\n", buffer, hr );
    if (FAILED(hr = IMediaBuffer_GetMaxLength( buffer->pBuffer, &size )))
        ERR( "Failed to get media buffer max length %p, hr %#lx\n", buffer, hr );

    sample->data = (UINT_PTR)data;
    sample->size = size;
}

static void buffer_unlock( DMO_OUTPUT_DATA_BUFFER *buffer, struct sample *sample, NTSTATUS status )
{
    IMFSample *object;
    HRESULT hr;

    if (FAILED(hr = IMediaBuffer_SetLength( buffer->pBuffer, status ? 0 : sample->size )))
        ERR( "Failed to update buffer length, hr %#lx\n", hr );

    buffer->dwStatus = 0;
    if (SUCCEEDED(hr = IMediaBuffer_QueryInterface( buffer->pBuffer, &IID_IMFSample, (void **)&object )))
    {
        if (sample->dts != INT64_MIN) IMFSample_SetUINT64( object, &MFSampleExtension_DecodeTimestamp, sample->dts );
        if (sample->pts != INT64_MIN) IMFSample_SetSampleTime( object, sample->pts < 0 ? 0 : sample->pts );
        else if (sample->dts != INT64_MIN) IMFSample_SetSampleTime( object, sample->dts < 0 ? 0 : sample->dts );
        if (sample->duration != INT64_MIN) IMFSample_SetSampleDuration( object, sample->duration );
        if (sample->flags & SAMPLE_FLAG_SYNC_POINT) IMFSample_SetUINT32( object, &MFSampleExtension_CleanPoint, 1 );
        IMFSample_Release( object );
    }

    if ((buffer->rtTimestamp = sample->pts) != INT64_MIN) buffer->dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIME;
    if ((buffer->rtTimelength = sample->duration) != INT64_MIN) buffer->dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIMELENGTH;
    if (sample->flags & SAMPLE_FLAG_SYNC_POINT) buffer->dwStatus |= DMO_OUTPUT_DATA_BUFFERF_SYNCPOINT;
    if (sample->flags & SAMPLE_FLAG_INCOMPLETE) buffer->dwStatus |= DMO_OUTPUT_DATA_BUFFERF_INCOMPLETE;
}


NTSTATUS CDECL winedmo_demuxer_check( const char *mime_type )
{
    struct demuxer_check_params params = {0};
    NTSTATUS status;

    TRACE( "mime_type %s\n", debugstr_a(mime_type) );
    lstrcpynA( params.mime_type, mime_type, sizeof(params.mime_type) );

    if ((status = UNIX_CALL( demuxer_check, &params ))) WARN( "returning %#lx\n", status );
    return status;
}

NTSTATUS CDECL winedmo_demuxer_create( const WCHAR *url, struct winedmo_stream *stream, UINT64 stream_size, INT64 *duration,
                                       UINT *stream_count, WCHAR *mime_type, struct winedmo_demuxer *demuxer )
{
    struct demuxer_create_params params = {0};
    struct stream_context *ctx;
    char *tmp = NULL;
    NTSTATUS status;
    UINT len;

    TRACE( "url %s, stream %p, stream_size %#I64x, mime_type %p, demuxer %p\n", debugstr_w(url),
           stream, stream_size, mime_type, demuxer );

    if (!(ctx = stream_context_create( stream, stream_size ))) return STATUS_NO_MEMORY;
    params.context = (UINT_PTR)ctx;

    if (url && (len = WideCharToMultiByte( CP_ACP, 0, url, -1, NULL, 0, NULL, NULL )) && (tmp = malloc( len )))
    {
        WideCharToMultiByte( CP_ACP, 0, url, -1, tmp, len, NULL, NULL );
        params.url = (UINT_PTR)tmp;
    }
    status = UNIX_CALL( demuxer_create, &params );
    free( tmp );

    if (status)
    {
        WARN( "demuxer_create failed, status %#lx\n", status );
        stream_context_destroy( ctx );
        return status;
    }

    *duration = params.duration;
    *stream_count = params.stream_count;
    MultiByteToWideChar( CP_ACP, 0, params.mime_type, -1, mime_type, 256 );
    *demuxer = params.demuxer;
    TRACE( "created demuxer %#I64x, stream %p, duration %I64d, stream_count %u, mime_type %s\n",
           demuxer->handle, stream, params.duration, params.stream_count, debugstr_a(params.mime_type) );
    return STATUS_SUCCESS;
}

NTSTATUS CDECL winedmo_demuxer_destroy( struct winedmo_demuxer *demuxer )
{
    struct demuxer_destroy_params params = {.demuxer = *demuxer};
    NTSTATUS status;

    if (!demuxer->handle) return STATUS_SUCCESS;

    TRACE( "demuxer %#I64x\n", demuxer->handle );

    demuxer->handle = 0;
    status = UNIX_CALL( demuxer_destroy, &params );
    if (status) WARN( "demuxer_destroy failed, status %#lx\n", status );
    else stream_context_destroy( (struct stream_context *)(UINT_PTR)params.context );

    return status;
}

NTSTATUS CDECL winedmo_demuxer_read( struct winedmo_demuxer demuxer, UINT *stream, DMO_OUTPUT_DATA_BUFFER *buffer, UINT *buffer_size )
{
    struct demuxer_read_params params = {.demuxer = demuxer};
    NTSTATUS status;

    TRACE( "demuxer %#I64x, stream %p, buffer %p, buffer_size %p\n", demuxer.handle, stream, buffer, buffer_size );

    buffer_lock( buffer, &params.sample );
    status = UNIX_CALL( demuxer_read, &params );
    buffer_unlock( buffer, &params.sample, status );
    *buffer_size = params.sample.size;
    *stream = params.stream;

    if (status)
    {
        if (status == STATUS_END_OF_FILE) WARN( "Reached end of media file.\n" );
        else if (status != STATUS_BUFFER_TOO_SMALL) ERR( "Failed to read sample, status %#lx\n", status );
        return status;
    }

    TRACE( "Got buffer %p, buffer_size %#x on stream %u\n", buffer->pBuffer, *buffer_size, *stream );
    return status;
}

NTSTATUS CDECL winedmo_demuxer_read_raw( struct winedmo_demuxer demuxer, void *dst, UINT32 capacity,
                                         struct winedmo_demux_packet *pkt )
{
    struct demuxer_read_params params = {.demuxer = demuxer};
    NTSTATUS status;

    if (!demuxer.handle || !pkt) return STATUS_INVALID_PARAMETER;
    memset( pkt, 0, sizeof(*pkt) );
    params.sample.data = (UINT_PTR)dst;
    params.sample.size = capacity;

    status = UNIX_CALL( demuxer_read, &params );
    pkt->stream = params.stream;
    pkt->size = (UINT32)params.sample.size;
    if (status) return status;

    if (params.sample.pts != INT64_MIN)
    {
        pkt->flags |= WINEDMO_DEMUX_FLAG_HAS_PTS;
        pkt->pts = params.sample.pts;
    }
    if (params.sample.dts != INT64_MIN)
    {
        pkt->flags |= WINEDMO_DEMUX_FLAG_HAS_DTS;
        pkt->dts = params.sample.dts;
    }
    if (params.sample.duration != INT64_MIN)
    {
        pkt->flags |= WINEDMO_DEMUX_FLAG_HAS_DURATION;
        pkt->duration = params.sample.duration;
    }
    if (params.sample.flags & SAMPLE_FLAG_SYNC_POINT)
        pkt->flags |= WINEDMO_DEMUX_FLAG_SYNC_POINT;
    return STATUS_SUCCESS;
}

NTSTATUS CDECL winedmo_demuxer_seek( struct winedmo_demuxer demuxer, INT64 timestamp )
{
    struct demuxer_seek_params params = {.demuxer = demuxer, .timestamp = timestamp};
    NTSTATUS status;

    TRACE( "demuxer %#I64x, timestamp %I64d\n", demuxer.handle, timestamp );

    if ((status = UNIX_CALL( demuxer_seek, &params )))
    {
        WARN( "Failed to set position, status %#lx\n", status );
        return status;
    }

    return STATUS_SUCCESS;
}

NTSTATUS CDECL winedmo_demuxer_stream_lang( struct winedmo_demuxer demuxer, UINT stream, WCHAR *buffer, UINT len )
{
    struct demuxer_stream_lang_params params = {.demuxer = demuxer, .stream = stream};
    NTSTATUS status;

    TRACE( "demuxer %#I64x, stream %u\n", demuxer.handle, stream );

    if ((status = UNIX_CALL( demuxer_stream_lang, &params )))
    {
        WARN( "Failed to get stream lang, status %#lx\n", status );
        return status;
    }

    if (len)
    {
        int written = MultiByteToWideChar( CP_UTF8, 0, params.buffer, -1, buffer, len );
        buffer[written > 0 ? written - 1 : 0] = 0;
    }
    return STATUS_SUCCESS;
}

NTSTATUS CDECL winedmo_demuxer_stream_name( struct winedmo_demuxer demuxer, UINT stream, WCHAR *buffer, UINT len )
{
    struct demuxer_stream_name_params params = {.demuxer = demuxer, .stream = stream};
    NTSTATUS status;

    TRACE( "demuxer %#I64x, stream %u\n", demuxer.handle, stream );

    if ((status = UNIX_CALL( demuxer_stream_name, &params )))
    {
        WARN( "Failed to get stream name, status %#lx\n", status );
        return status;
    }

    if (len)
    {
        int written = MultiByteToWideChar( CP_UTF8, 0, params.buffer, -1, buffer, len );
        buffer[written > 0 ? written - 1 : 0] = 0;
    }
    return STATUS_SUCCESS;
}


static HRESULT get_media_type( UINT code, void *params, struct media_type *media_type,
                               GUID *major, union winedmo_format **format )
{
    NTSTATUS status;

    media_type->format = NULL;
    if ((status = WINE_UNIX_CALL( code, params )) && status == STATUS_BUFFER_TOO_SMALL)
    {
        if (!(media_type->format = malloc( media_type->format_size ))) return STATUS_NO_MEMORY;
        status = WINE_UNIX_CALL( code, params );
    }

    if (!status)
    {
        *major = media_type->major;
        *format = media_type->format;
        return STATUS_SUCCESS;
    }

    WARN( "Failed to get media type, code %#x, status %#lx\n", code, status );
    free( media_type->format );
    return status;
}

NTSTATUS CDECL winedmo_demuxer_stream_type( struct winedmo_demuxer demuxer, UINT stream,
                                            GUID *major, union winedmo_format **format )
{
    struct demuxer_stream_type_params params = {.demuxer = demuxer, .stream = stream};
    TRACE( "demuxer %#I64x, stream %u, major %p, format %p\n", demuxer.handle, stream, major, format );
    return get_media_type( unix_demuxer_stream_type, &params, &params.media_type, major, format );
}

NTSTATUS CDECL winedmo_video_converter_create( const struct winedmo_video_format *input,
                                               const struct winedmo_video_format *output,
                                               struct winedmo_video_converter *converter )
{
    struct video_converter_create_params params = {0};
    NTSTATUS status;

    if (!input || !output || !converter) return STATUS_INVALID_PARAMETER;
    params.input = *input;
    params.output = *output;

    if (!(status = UNIX_CALL( video_converter_create, &params )))
        *converter = params.converter;
    else
        converter->handle = 0;

    return status;
}

NTSTATUS CDECL winedmo_video_converter_destroy( struct winedmo_video_converter *converter )
{
    struct video_converter_destroy_params params;
    NTSTATUS status;

    if (!converter || !converter->handle) return STATUS_SUCCESS;
    params.converter = *converter;
    converter->handle = 0;

    status = UNIX_CALL( video_converter_destroy, &params );
    return status;
}

NTSTATUS CDECL winedmo_video_converter_convert( struct winedmo_video_converter converter,
                                                const void *src, UINT32 src_size,
                                                void *dst, UINT32 dst_size )
{
    struct video_converter_convert_params params =
    {
        .converter = converter,
        .src = (UINT_PTR)src,
        .dst = (UINT_PTR)dst,
        .src_size = src_size,
        .dst_size = dst_size,
    };

    if (!converter.handle || !src || !dst) return STATUS_INVALID_PARAMETER;
    return UNIX_CALL( video_converter_convert, &params );
}

NTSTATUS CDECL winedmo_audio_resampler_create( const struct winedmo_audio_format *input,
                                               const struct winedmo_audio_format *output,
                                               struct winedmo_audio_resampler *resampler )
{
    struct audio_resampler_create_params params = {0};
    NTSTATUS status;

    if (!input || !output || !resampler) return STATUS_INVALID_PARAMETER;
    params.input = *input;
    params.output = *output;

    if (!(status = UNIX_CALL( audio_resampler_create, &params )))
        *resampler = params.resampler;
    else
        resampler->handle = 0;

    return status;
}

NTSTATUS CDECL winedmo_audio_resampler_destroy( struct winedmo_audio_resampler *resampler )
{
    struct audio_resampler_destroy_params params;

    if (!resampler || !resampler->handle) return STATUS_SUCCESS;
    params.resampler = *resampler;
    resampler->handle = 0;

    return UNIX_CALL( audio_resampler_destroy, &params );
}

NTSTATUS CDECL winedmo_audio_resampler_push( struct winedmo_audio_resampler resampler,
                                             const struct winedmo_decoder_packet *pkt )
{
    struct audio_resampler_push_params params;

    if (!resampler.handle || !pkt || (!pkt->data && pkt->size)) return STATUS_INVALID_PARAMETER;
    params.resampler = resampler;
    params.src = (UINT_PTR)pkt->data;
    params.src_size = pkt->size;
    params.flags = pkt->flags;
    params.pts = pkt->pts;
    params.duration = pkt->duration;
    return UNIX_CALL( audio_resampler_push, &params );
}

NTSTATUS CDECL winedmo_audio_resampler_pull( struct winedmo_audio_resampler resampler,
                                             void *dst, UINT32 dst_capacity,
                                             struct winedmo_decoder_output_info *info )
{
    struct audio_resampler_pull_params params = {0};
    NTSTATUS status;

    if (!resampler.handle || !info) return STATUS_INVALID_PARAMETER;
    params.resampler = resampler;
    params.dst = (UINT_PTR)dst;
    params.dst_capacity = dst_capacity;
    status = UNIX_CALL( audio_resampler_pull, &params );
    *info = params.info;
    return status;
}

NTSTATUS CDECL winedmo_audio_resampler_drain( struct winedmo_audio_resampler resampler )
{
    struct audio_resampler_op_params params = {.resampler = resampler};
    if (!resampler.handle) return STATUS_INVALID_PARAMETER;
    return UNIX_CALL( audio_resampler_drain, &params );
}

NTSTATUS CDECL winedmo_audio_resampler_flush( struct winedmo_audio_resampler resampler )
{
    struct audio_resampler_op_params params = {.resampler = resampler};
    if (!resampler.handle) return STATUS_INVALID_PARAMETER;
    return UNIX_CALL( audio_resampler_flush, &params );
}

NTSTATUS CDECL winedmo_audio_decoder_check( const GUID *subtype )
{
    struct audio_decoder_check_params params = {0};

    if (!subtype) return STATUS_INVALID_PARAMETER;
    params.subtype = *subtype;
    return UNIX_CALL( audio_decoder_check, &params );
}

NTSTATUS CDECL winedmo_audio_decoder_create( const struct winedmo_audio_decoder_config *cfg,
                                             const void *extradata, UINT32 extradata_size,
                                             struct winedmo_decoder *out )
{
    struct audio_decoder_create_params params = {0};
    NTSTATUS status;

    if (!cfg || !out || (!extradata && extradata_size)) return STATUS_INVALID_PARAMETER;
    params.cfg = *cfg;
    params.extradata = (UINT_PTR)extradata;
    params.extradata_size = extradata_size;

    if (!(status = UNIX_CALL( audio_decoder_create, &params )))
        *out = params.decoder;
    else
        out->handle = 0;

    return status;
}

NTSTATUS CDECL winedmo_audio_decoder_destroy( struct winedmo_decoder *dec )
{
    struct audio_decoder_destroy_params params;

    if (!dec || !dec->handle) return STATUS_SUCCESS;
    params.decoder = *dec;
    dec->handle = 0;

    return UNIX_CALL( audio_decoder_destroy, &params );
}

NTSTATUS CDECL winedmo_audio_decoder_process_input( struct winedmo_decoder dec,
                                                    const struct winedmo_decoder_packet *pkt )
{
    struct audio_decoder_input_params params;

    if (!dec.handle || !pkt || (!pkt->data && pkt->size)) return STATUS_INVALID_PARAMETER;
    params.decoder = dec;
    params.data = (UINT_PTR)pkt->data;
    params.size = pkt->size;
    params.flags = pkt->flags;
    params.pts = pkt->pts;
    params.duration = pkt->duration;

    return UNIX_CALL( audio_decoder_process_input, &params );
}

NTSTATUS CDECL winedmo_audio_decoder_process_output( struct winedmo_decoder dec,
                                                     void *dst, UINT32 dst_capacity,
                                                     struct winedmo_decoder_output_info *info )
{
    struct audio_decoder_output_params params = {0};
    NTSTATUS status;

    if (!dec.handle || (!dst && dst_capacity) || !info) return STATUS_INVALID_PARAMETER;
    params.decoder = dec;
    params.dst = (UINT_PTR)dst;
    params.dst_capacity = dst_capacity;

    status = UNIX_CALL( audio_decoder_process_output, &params );
    *info = params.info;
    return status;
}

NTSTATUS CDECL winedmo_audio_decoder_drain( struct winedmo_decoder dec )
{
    struct audio_decoder_op_params params = {.decoder = dec};
    if (!dec.handle) return STATUS_INVALID_PARAMETER;
    return UNIX_CALL( audio_decoder_drain, &params );
}

NTSTATUS CDECL winedmo_audio_decoder_flush( struct winedmo_decoder dec )
{
    struct audio_decoder_op_params params = {.decoder = dec};
    if (!dec.handle) return STATUS_INVALID_PARAMETER;
    return UNIX_CALL( audio_decoder_flush, &params );
}

NTSTATUS CDECL winedmo_video_decoder_check( const GUID *subtype )
{
    struct video_decoder_check_params params = {0};

    if (!subtype) return STATUS_INVALID_PARAMETER;
    params.subtype = *subtype;
    return UNIX_CALL( video_decoder_check, &params );
}

NTSTATUS CDECL winedmo_video_decoder_create( const struct winedmo_video_decoder_config *cfg,
                                             const void *extradata, UINT32 extradata_size,
                                             struct winedmo_decoder *out )
{
    struct video_decoder_create_params params = {0};
    NTSTATUS status;

    if (!cfg || !out || (!extradata && extradata_size)) return STATUS_INVALID_PARAMETER;
    params.cfg = *cfg;
    params.extradata = (UINT_PTR)extradata;
    params.extradata_size = extradata_size;

    if (!(status = UNIX_CALL( video_decoder_create, &params )))
        *out = params.decoder;
    else
        out->handle = 0;

    return status;
}

NTSTATUS CDECL winedmo_video_decoder_set_output_format( struct winedmo_decoder dec,
                                                        const struct winedmo_video_format *out )
{
    struct video_decoder_set_output_format_params params = {0};

    if (!dec.handle || !out) return STATUS_INVALID_PARAMETER;
    params.decoder = dec;
    params.output = *out;
    return UNIX_CALL( video_decoder_set_output_format, &params );
}

NTSTATUS CDECL winedmo_video_decoder_destroy( struct winedmo_decoder *dec )
{
    struct video_decoder_destroy_params params;

    if (!dec || !dec->handle) return STATUS_SUCCESS;
    params.decoder = *dec;
    dec->handle = 0;

    return UNIX_CALL( video_decoder_destroy, &params );
}

NTSTATUS CDECL winedmo_video_decoder_process_input( struct winedmo_decoder dec,
                                                    const struct winedmo_decoder_packet *pkt )
{
    struct video_decoder_input_params params;

    if (!dec.handle || !pkt || (!pkt->data && pkt->size)) return STATUS_INVALID_PARAMETER;
    params.decoder = dec;
    params.data = (UINT_PTR)pkt->data;
    params.size = pkt->size;
    params.flags = pkt->flags;
    params.pts = pkt->pts;
    params.duration = pkt->duration;

    return UNIX_CALL( video_decoder_process_input, &params );
}

NTSTATUS CDECL winedmo_video_decoder_process_output( struct winedmo_decoder dec,
                                                     void *dst, UINT32 dst_capacity,
                                                     INT32 dst_stride,
                                                     struct winedmo_decoder_output_info *info )
{
    struct video_decoder_output_params params = {0};
    NTSTATUS status;

    if (!dec.handle || (!dst && dst_capacity) || !info) return STATUS_INVALID_PARAMETER;
    params.decoder = dec;
    params.dst = (UINT_PTR)dst;
    params.dst_capacity = dst_capacity;
    params.dst_stride = dst_stride;

    status = UNIX_CALL( video_decoder_process_output, &params );
    *info = params.info;
    return status;
}

NTSTATUS CDECL winedmo_video_decoder_drain( struct winedmo_decoder dec )
{
    struct video_decoder_op_params params = {.decoder = dec};
    if (!dec.handle) return STATUS_INVALID_PARAMETER;
    return UNIX_CALL( video_decoder_drain, &params );
}

NTSTATUS CDECL winedmo_video_decoder_flush( struct winedmo_decoder dec )
{
    struct video_decoder_op_params params = {.decoder = dec};
    if (!dec.handle) return STATUS_INVALID_PARAMETER;
    return UNIX_CALL( video_decoder_flush, &params );
}

NTSTATUS CDECL winedmo_reader_create( struct winedmo_demuxer demuxer, UINT32 stream_count,
                                      struct winedmo_reader *out )
{
    struct reader_create_params params = {0};
    NTSTATUS status;

    if (!demuxer.handle || !stream_count || !out) return STATUS_INVALID_PARAMETER;
    params.demuxer = demuxer;
    params.stream_count = stream_count;
    if (!(status = UNIX_CALL( reader_create, &params )))
        *out = params.reader;
    else
        out->handle = 0;
    return status;
}

NTSTATUS CDECL winedmo_reader_destroy( struct winedmo_reader *reader )
{
    struct reader_destroy_params params;

    if (!reader || !reader->handle) return STATUS_SUCCESS;
    params.reader = *reader;
    reader->handle = 0;
    return UNIX_CALL( reader_destroy, &params );
}

NTSTATUS CDECL winedmo_reader_configure_video( struct winedmo_reader reader, UINT32 stream_idx,
                                               const struct winedmo_video_decoder_config *dec_cfg,
                                               const void *extradata, UINT32 extradata_size,
                                               UINT32 is_raw,
                                               const struct winedmo_video_format *raw_in_fmt,
                                               UINT64 default_duration, UINT32 reset_if_started )
{
    struct reader_configure_video_params params = {0};

    if (!reader.handle || !dec_cfg || (!extradata && extradata_size) || (is_raw && !raw_in_fmt))
        return STATUS_INVALID_PARAMETER;
    params.reader = reader;
    params.dec_cfg = *dec_cfg;
    if (raw_in_fmt) params.raw_in_fmt = *raw_in_fmt;
    params.extradata = (UINT_PTR)extradata;
    params.default_duration = default_duration;
    params.stream_idx = stream_idx;
    params.extradata_size = extradata_size;
    params.is_raw = is_raw;
    params.reset_if_started = reset_if_started;
    return UNIX_CALL( reader_configure_video, &params );
}

NTSTATUS CDECL winedmo_reader_configure_audio( struct winedmo_reader reader, UINT32 stream_idx,
                                               const struct winedmo_audio_decoder_config *dec_cfg,
                                               const void *extradata, UINT32 extradata_size,
                                               UINT32 is_raw,
                                               const struct winedmo_audio_format *raw_in_fmt,
                                               UINT32 max_chunk_bytes, UINT32 reset_if_started )
{
    struct reader_configure_audio_params params = {0};

    if (!reader.handle || !dec_cfg || (!extradata && extradata_size) || (is_raw && !raw_in_fmt))
        return STATUS_INVALID_PARAMETER;
    params.reader = reader;
    params.dec_cfg = *dec_cfg;
    if (raw_in_fmt) params.raw_in_fmt = *raw_in_fmt;
    params.extradata = (UINT_PTR)extradata;
    params.stream_idx = stream_idx;
    params.extradata_size = extradata_size;
    params.is_raw = is_raw;
    params.max_chunk_bytes = max_chunk_bytes;
    params.reset_if_started = reset_if_started;
    return UNIX_CALL( reader_configure_audio, &params );
}

NTSTATUS CDECL winedmo_reader_set_stream_mode( struct winedmo_reader reader, UINT32 stream_idx,
                                               INT32 selected, INT32 read_compressed )
{
    struct reader_set_stream_mode_params params = {0};

    if (!reader.handle) return STATUS_INVALID_PARAMETER;
    params.reader = reader;
    params.stream_idx = stream_idx;
    params.selected = selected;
    params.read_compressed = read_compressed;
    return UNIX_CALL( reader_set_stream_mode, &params );
}

NTSTATUS CDECL winedmo_reader_seek( struct winedmo_reader reader, INT64 start_pts,
                                    UINT32 has_stop, INT64 stop_pts )
{
    struct reader_seek_params params = {0};

    if (!reader.handle) return STATUS_INVALID_PARAMETER;
    params.reader = reader;
    params.start_pts = start_pts;
    params.has_stop = has_stop;
    params.stop_pts = stop_pts;
    return UNIX_CALL( reader_seek, &params );
}

NTSTATUS CDECL winedmo_reader_read_sample( struct winedmo_reader reader, INT32 target_stream,
                                           void *dst, UINT32 dst_capacity,
                                           struct winedmo_reader_sample_info *info )
{
    struct reader_read_sample_params params = {0};
    NTSTATUS status;

    if (!reader.handle || (!dst && dst_capacity) || !info) return STATUS_INVALID_PARAMETER;
    params.reader = reader;
    params.dst = (UINT_PTR)dst;
    params.target_stream = target_stream;
    params.dst_capacity = dst_capacity;
    status = UNIX_CALL( reader_read_sample, &params );
    *info = params.info;
    return status;
}
