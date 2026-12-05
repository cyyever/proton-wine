/*
 * PCM byte order reverse byte stream format filter
 * Copyright (c) 2025 Conor McCarthy for CodeWeavers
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

#ifdef HAVE_FFMPEG

/*
 * This started life as an out-of-tree FFmpeg bitstream filter that plugged into
 * the AVBitStreamFilter machinery by re-implementing FFmpeg-internal plumbing
 * (AVBSFContext.internal / ff_bsf_get_packet).  As of FFmpeg 62 (LIBAVCODEC 62,
 * ~8.0) that is no longer possible from outside the FFmpeg source tree:
 *
 *   - AVBSFContext no longer has an "internal" member; the packet queue lives in
 *     the fully-opaque, internal-only FFBSFContext.
 *   - The private BSF callbacks (init/filter/close/flush + priv_data_size) moved
 *     out of the public AVBitStreamFilter into the internal FFBitStreamFilter
 *     wrapper, so av_bsf_alloc()/av_bsf_init()/av_bsf_receive_packet() read them
 *     from memory past the public struct - a hand-written AVBitStreamFilter can
 *     no longer register a working custom filter.
 *   - ff_bsf_get_packet()/ff_bsf_get_packet_ref() are internal symbols that are
 *     not exported by the shared libavcodec, so a filter callback can't even
 *     fetch its input packet.
 *
 * The byte swap this performs is a size-preserving, in-place transform, so it
 * does not need any of that machinery.  It is now exposed as two plain helpers
 * that winedmo calls directly (see below), implemented against the public
 * FFmpeg API only.
 */

/* Map a big/little-endian PCM codec id to its opposite-endian variant. */
enum AVCodecID pcm_byte_order_reverse_codec_id(enum AVCodecID codec_id)
{
    switch (codec_id)
    {
    case AV_CODEC_ID_PCM_S16BE: return AV_CODEC_ID_PCM_S16LE;
    case AV_CODEC_ID_PCM_S24BE: return AV_CODEC_ID_PCM_S24LE;
    case AV_CODEC_ID_PCM_S32BE: return AV_CODEC_ID_PCM_S32LE;
    case AV_CODEC_ID_PCM_S64BE: return AV_CODEC_ID_PCM_S64LE;
    case AV_CODEC_ID_PCM_F32BE: return AV_CODEC_ID_PCM_F32LE;
    case AV_CODEC_ID_PCM_F64BE: return AV_CODEC_ID_PCM_F64LE;
    case AV_CODEC_ID_PCM_S16LE: return AV_CODEC_ID_PCM_S16BE;
    case AV_CODEC_ID_PCM_S24LE: return AV_CODEC_ID_PCM_S24BE;
    case AV_CODEC_ID_PCM_S32LE: return AV_CODEC_ID_PCM_S32BE;
    case AV_CODEC_ID_PCM_S64LE: return AV_CODEC_ID_PCM_S64BE;
    case AV_CODEC_ID_PCM_F32LE: return AV_CODEC_ID_PCM_F32BE;
    case AV_CODEC_ID_PCM_F64LE: return AV_CODEC_ID_PCM_F64BE;
    default: return codec_id;
    }
}

/*
 * Validate the input parameters and fill in the output parameters' codec id
 * with the opposite-endian PCM codec.  Mirrors the old bitstream-filter init().
 * Returns 0 on success or a negative AVERROR on failure.
 */
int pcm_byte_order_reverse_bsf_init(const AVCodecParameters *par_in, AVCodecParameters *par_out)
{
    if (par_in->ch_layout.nb_channels <= 0 || par_in->sample_rate <= 0)
        return AVERROR(EINVAL);
    /* Must match what the filter is willing to swap, or the codec_id below is
     * flipped to the little-endian variant for samples that then pass through
     * unswapped -- the app gets big-endian bytes labelled little-endian, which
     * is noise rather than audio. 0 is the case that motivates the lower bound:
     * avformat leaves bits_per_coded_sample unset on a track it could not fully
     * probe, and 0 % 8 is 0. */
    if (par_in->bits_per_coded_sample < 16 || par_in->bits_per_coded_sample % 8u)
        return AVERROR(EINVAL);

    if (par_out)
        par_out->codec_id = pcm_byte_order_reverse_codec_id(par_in->codec_id);

    return 0;
}

/*
 * Reverse the byte order of every PCM sample in the packet, in place.  The
 * transform is symmetric and length-preserving, so the packet's data size and
 * all of its properties/timestamps are left untouched.  Mirrors the old
 * bitstream-filter byte_order_reverse_filter(), which allocated a fresh packet
 * and reversed each sample's bytes into it.
 *
 * Returns 0, or a negative AVERROR if the packet could not be made writable.
 */
int pcm_byte_order_reverse_bsf_filter(const AVCodecParameters *par_in, AVPacket *pkt)
{
    unsigned int bytes_per_sample = par_in->bits_per_coded_sample / 8u;
    uint8_t *buf, *buf_end;
    int ret;

    if (bytes_per_sample < 2)
        return 0; /* 8-bit (or invalid) samples: nothing to swap */

    /* Unlike the filter this replaces, the swap is in place, and libavformat
     * can hand out several packets sharing one AVBufferRef (parse_packet()
     * refs the input buffer when the parser output aliases it). Swapping a
     * shared buffer would corrupt the siblings, and a read-only one would
     * fault, so take a private copy first if the buffer is not exclusively
     * ours. This is a no-op for the common refcount-of-one case. */
    if ((ret = av_packet_make_writable( pkt )) < 0)
        return ret;

    buf = pkt->data;
    buf_end = pkt->data + pkt->size;

    while (buf + bytes_per_sample <= buf_end)
    {
        unsigned int i;
        for (i = 0; i < bytes_per_sample / 2u; ++i)
        {
            uint8_t tmp = buf[i];
            buf[i] = buf[bytes_per_sample - 1 - i];
            buf[bytes_per_sample - 1 - i] = tmp;
        }
        buf += bytes_per_sample;
    }

    return 0;
}

#endif /* HAVE_FFMPEG */
