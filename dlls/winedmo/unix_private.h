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

#ifndef __WINE_CONFIG_H
# error You must include config.h to use this header
#endif

#include <stdint.h>

#include "unixlib.h"
#include "wine/debug.h"
#include <flagon_media.h>

/* unixlib.c */
extern int64_t unix_seek_callback( void *opaque, int64_t offset, int whence );
extern int unix_read_callback( void *opaque, uint8_t *buffer, int size );

/* unix_demuxer.c */
extern NTSTATUS demuxer_check( void * );
extern NTSTATUS demuxer_create( void * );
extern NTSTATUS demuxer_destroy( void * );
extern NTSTATUS demuxer_read( void * );
extern NTSTATUS demuxer_seek( void * );
extern NTSTATUS demuxer_stream_lang( void * );
extern NTSTATUS demuxer_stream_name( void * );
extern NTSTATUS demuxer_stream_type( void * );

/* unix_media_type.c */
extern NTSTATUS media_type_from_stream_info( const struct flagon_stream_info *info,
                                             UINT32 align, struct media_type *media_type );

/* unix_transform.c (shared Flagon ABI mappers + transform unixcalls) */
extern NTSTATUS ntstatus_from_flagon( flagon_status_t st );
extern flagon_pix_fmt_t pix_fmt_from_guid( const GUID *subtype );
extern flagon_sample_fmt_t sample_fmt_from_winedmo( const struct winedmo_audio_format *fmt );
extern void fill_video_format( struct flagon_video_format *dst, const struct winedmo_video_format *src );

extern NTSTATUS video_converter_create( void * );
extern NTSTATUS video_converter_destroy( void * );
extern NTSTATUS video_converter_convert( void * );
extern NTSTATUS audio_resampler_create( void * );
extern NTSTATUS audio_resampler_destroy( void * );
extern NTSTATUS audio_resampler_push( void * );
extern NTSTATUS audio_resampler_pull( void * );
extern NTSTATUS audio_resampler_drain( void * );
extern NTSTATUS audio_resampler_flush( void * );

/* unix_decoder.c */
extern flagon_audio_codec_t audio_codec_from_subtype( const GUID *subtype, UINT32 payload_type );
extern flagon_video_codec_t video_codec_from_subtype( const GUID *subtype );
extern NTSTATUS audio_decoder_check( void * );
extern NTSTATUS audio_decoder_create( void * );
extern NTSTATUS audio_decoder_destroy( void * );
extern NTSTATUS audio_decoder_process_input( void * );
extern NTSTATUS audio_decoder_process_output( void * );
extern NTSTATUS audio_decoder_drain( void * );
extern NTSTATUS audio_decoder_flush( void * );
extern NTSTATUS video_decoder_check( void * );
extern NTSTATUS video_decoder_create( void * );
extern NTSTATUS video_decoder_set_output_format( void * );
extern NTSTATUS video_decoder_destroy( void * );
extern NTSTATUS video_decoder_process_input( void * );
extern NTSTATUS video_decoder_process_output( void * );
extern NTSTATUS video_decoder_drain( void * );
extern NTSTATUS video_decoder_flush( void * );

/* unix_demuxer.c (unified reader pipeline) */
extern NTSTATUS reader_create( void * );
extern NTSTATUS reader_destroy( void * );
extern NTSTATUS reader_configure_video( void * );
extern NTSTATUS reader_configure_audio( void * );
extern NTSTATUS reader_set_stream_mode( void * );
extern NTSTATUS reader_seek( void * );
extern NTSTATUS reader_read_sample( void * );
