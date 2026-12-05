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

#ifdef HAVE_FFMPEG
#include <libavutil/avutil.h>
#include <libavutil/channel_layout.h>
#include <libavutil/imgutils.h>
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
#ifdef HAVE_LIBAVCODEC_BSF_H
# include <libavcodec/bsf.h>
#endif
#include <libswscale/swscale.h>
#include <libswresample/swresample.h>
#else
typedef struct AVFormatContext AVFormatContext;
typedef struct AVCodecParameters AVCodecParameters;
typedef struct AVRational AVRational;
#endif /* HAVE_FFMPEG */

#include "unixlib.h"
#include "wine/debug.h"

/* media-converter/demuxer.c */
extern void mediaconv_demuxer_init(void);
extern void mediaconv_demuxer_exit(void);
extern int mediaconv_demuxer_open( AVFormatContext **ctx, struct stream_context *context );

/* libavcodec/pcm_byte_order_reverse_bsf.c */
#ifdef HAVE_FFMPEG
extern enum AVCodecID pcm_byte_order_reverse_codec_id( enum AVCodecID codec_id );
extern int pcm_byte_order_reverse_bsf_init( const AVCodecParameters *par_in, AVCodecParameters *par_out );
extern int pcm_byte_order_reverse_bsf_filter( const AVCodecParameters *par_in, AVPacket *pkt );
#endif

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
extern NTSTATUS media_type_from_codec_params( const AVCodecParameters *params, const AVRational *sar, const AVRational *fps,
                                              UINT32 align, struct media_type *media_type );

/* unix_transform.c */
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
