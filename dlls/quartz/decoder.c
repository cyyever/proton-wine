/*
 * DirectShow MPEG-1 audio & video decoder filters (FFmpeg via winedmo)
 *
 * Copyright 2022 Anton Baskanov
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

#include "ntstatus.h"
#define WIN32_NO_STATUS

#include "quartz_private.h"
#include "mmreg.h"
#include "mpegtype.h"
#include "wine/winedmo.h"

WINE_DEFAULT_DEBUG_CHANNEL(quartz);

#define ALIGN(n, alignment) (((n) + (alignment) - 1) & ~((alignment) - 1))

struct decoder_filter
{
    struct strmbase_filter filter;
    IMpegAudioDecoder IMpegAudioDecoder_iface;

    struct strmbase_sink sink;
    struct strmbase_source source;
    struct strmbase_passthrough passthrough;

    AM_MEDIA_TYPE source_mt;

    IQualityControl sink_IQualityControl_iface;
    IQualityControl source_IQualityControl_iface;
    IQualityControl *qc_sink;

    struct winedmo_decoder decoder;
    bool is_video;
    bool discontinuity;
    REFERENCE_TIME avg_frame_time;
    REFERENCE_TIME last_pts;
    bool has_last_pts;

    const struct decoder_ops *ops;
};

struct decoder_ops
{
    HRESULT (*sink_query_accept)(struct decoder_filter *filter, const AM_MEDIA_TYPE *mt);
    HRESULT (*source_query_accept)(struct decoder_filter *filter, const AM_MEDIA_TYPE *mt);
    HRESULT (*source_get_media_type)(struct decoder_filter *filter, unsigned int index, AM_MEDIA_TYPE *mt);
    HRESULT (*source_decide_buffer_size)(struct decoder_filter *filter, IMemAllocator *allocator, ALLOCATOR_PROPERTIES *props);
    HRESULT (*init_decoder)(struct decoder_filter *filter);
    void (*destroy_decoder)(struct decoder_filter *filter);
    HRESULT (*process_input)(struct decoder_filter *filter, const struct winedmo_decoder_packet *pkt);
    HRESULT (*deliver_output)(struct decoder_filter *filter);
    void (*drain_decoder)(struct decoder_filter *filter);
    void (*flush_decoder)(struct decoder_filter *filter);
};

static inline struct decoder_filter *impl_from_strmbase_filter(struct strmbase_filter *iface)
{
    return CONTAINING_RECORD(iface, struct decoder_filter, filter);
}

static bool compare_media_types(const AM_MEDIA_TYPE *a, const AM_MEDIA_TYPE *b)
{
    return IsEqualGUID(&a->majortype, &b->majortype)
            && IsEqualGUID(&a->subtype, &b->subtype)
            && IsEqualGUID(&a->formattype, &b->formattype)
            && a->cbFormat == b->cbFormat
            && (!a->cbFormat || !memcmp(a->pbFormat, b->pbFormat, a->cbFormat));
}

static bool subtype_is_rgb(const GUID *subtype)
{
    return IsEqualGUID(subtype, &MEDIASUBTYPE_RGB32)
            || IsEqualGUID(subtype, &MEDIASUBTYPE_ARGB32)
            || IsEqualGUID(subtype, &MEDIASUBTYPE_RGB24)
            || IsEqualGUID(subtype, &MEDIASUBTYPE_RGB565)
            || IsEqualGUID(subtype, &MEDIASUBTYPE_RGB555)
            || IsEqualGUID(subtype, &MEDIASUBTYPE_RGB8);
}

static INT32 video_stride_from_mt(const AM_MEDIA_TYPE *mt)
{
    const VIDEOINFOHEADER *vih = (const VIDEOINFOHEADER *)mt->pbFormat;
    UINT32 width = vih->bmiHeader.biWidth;
    INT32 stride;

    if (IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_RGB32) || IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_ARGB32))
        stride = (INT32)(width * 4);
    else if (IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_RGB24))
        stride = (INT32)ALIGN(width * 3, 4);
    else if (IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_RGB565) || IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_RGB555))
        stride = (INT32)ALIGN(width * 2, 4);
    else if (IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_YUY2) || IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_UYVY))
        stride = (INT32)ALIGN(width * 2, 4);
    else if (IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_YV12))
        stride = (INT32)ALIGN(width, 4);
    else
        stride = (INT32)width;

    if (subtype_is_rgb(&mt->subtype) && vih->bmiHeader.biHeight >= 0)
        stride = -stride;

    return stride;
}

static void video_format_from_mt(const AM_MEDIA_TYPE *mt, struct winedmo_video_format *out)
{
    const VIDEOINFOHEADER *vih = (const VIDEOINFOHEADER *)mt->pbFormat;

    memset(out, 0, sizeof(*out));
    out->subtype = mt->subtype;
    out->width = vih->bmiHeader.biWidth;
    out->height = abs(vih->bmiHeader.biHeight);
    out->stride = video_stride_from_mt(mt);
}

static struct strmbase_pin *decoder_get_pin(struct strmbase_filter *iface, unsigned int index)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(iface);
    if (index == 0)
        return &filter->sink.pin;
    if (index == 1)
        return &filter->source.pin;
    return NULL;
}

static void decoder_destroy(struct strmbase_filter *iface)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(iface);

    filter->ops->destroy_decoder(filter);
    FreeMediaType(&filter->source_mt);
    strmbase_passthrough_cleanup(&filter->passthrough);
    strmbase_source_cleanup(&filter->source);
    strmbase_sink_cleanup(&filter->sink);
    strmbase_filter_cleanup(&filter->filter);
    free(filter);
}

static HRESULT decoder_query_interface(struct strmbase_filter *iface, REFIID iid, void **out)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(iface);

    if (IsEqualGUID(iid, &IID_IMpegAudioDecoder) && filter->IMpegAudioDecoder_iface.lpVtbl)
        *out = &filter->IMpegAudioDecoder_iface;
    else
        return E_NOINTERFACE;

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static HRESULT decoder_init_stream(struct strmbase_filter *iface)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(iface);
    HRESULT hr;

    if (!filter->source.pin.peer)
        return S_OK;

    FreeMediaType(&filter->source_mt);
    if (FAILED(hr = CopyMediaType(&filter->source_mt, &filter->source.pin.mt)))
        return hr;

    if (FAILED(hr = filter->ops->init_decoder(filter)))
    {
        FreeMediaType(&filter->source_mt);
        return hr;
    }

    filter->discontinuity = true;
    filter->has_last_pts = false;

    if (FAILED(hr = IMemAllocator_Commit(filter->source.pAllocator)))
        ERR("Failed to commit allocator, hr %#lx.\n", hr);

    return S_OK;
}

static HRESULT decoder_cleanup_stream(struct strmbase_filter *iface)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(iface);

    if (filter->source.pin.peer)
    {
        IMemAllocator_Decommit(filter->source.pAllocator);

        EnterCriticalSection(&filter->filter.stream_cs);
        filter->ops->destroy_decoder(filter);
        LeaveCriticalSection(&filter->filter.stream_cs);
        FreeMediaType(&filter->source_mt);
    }

    return S_OK;
}

static const struct strmbase_filter_ops filter_ops =
{
    .filter_get_pin = decoder_get_pin,
    .filter_destroy = decoder_destroy,
    .filter_query_interface = decoder_query_interface,
    .filter_init_stream = decoder_init_stream,
    .filter_cleanup_stream = decoder_cleanup_stream,
};

/* IMpegAudioDecoder stub interface (preserved for compatibility) */
static struct decoder_filter *impl_from_IMpegAudioDecoder(IMpegAudioDecoder *iface)
{
    return CONTAINING_RECORD(iface, struct decoder_filter, IMpegAudioDecoder_iface);
}

static HRESULT WINAPI mpeg_audio_decoder_QueryInterface(IMpegAudioDecoder *iface, REFIID iid, void **out)
{
    struct decoder_filter *filter = impl_from_IMpegAudioDecoder(iface);
    return IUnknown_QueryInterface(filter->filter.outer_unk, iid, out);
}

static ULONG WINAPI mpeg_audio_decoder_AddRef(IMpegAudioDecoder *iface)
{
    struct decoder_filter *filter = impl_from_IMpegAudioDecoder(iface);
    return IUnknown_AddRef(filter->filter.outer_unk);
}

static ULONG WINAPI mpeg_audio_decoder_Release(IMpegAudioDecoder *iface)
{
    struct decoder_filter *filter = impl_from_IMpegAudioDecoder(iface);
    return IUnknown_Release(filter->filter.outer_unk);
}

static HRESULT WINAPI mpeg_audio_decoder_get_FrequencyDivider(IMpegAudioDecoder *iface, ULONG *divider)
{
    FIXME("iface %p, divider %p, stub!\n", iface, divider);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_put_FrequencyDivider(IMpegAudioDecoder *iface, ULONG divider)
{
    FIXME("iface %p, divider %lu, stub!\n", iface, divider);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_get_DecoderAccuracy(IMpegAudioDecoder *iface, ULONG *accuracy)
{
    FIXME("iface %p, accuracy %p, stub!\n", iface, accuracy);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_put_DecoderAccuracy(IMpegAudioDecoder *iface, ULONG accuracy)
{
    FIXME("iface %p, accuracy %lu, stub!\n", iface, accuracy);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_get_Stereo(IMpegAudioDecoder *iface, ULONG *stereo)
{
    FIXME("iface %p, stereo %p, stub!\n", iface, stereo);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_put_Stereo(IMpegAudioDecoder *iface, ULONG stereo)
{
    FIXME("iface %p, stereo %lu, stub!\n", iface, stereo);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_get_DecoderWordSize(IMpegAudioDecoder *iface, ULONG *word_size)
{
    FIXME("iface %p, word_size %p, stub!\n", iface, word_size);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_put_DecoderWordSize(IMpegAudioDecoder *iface, ULONG word_size)
{
    FIXME("iface %p, word_size %lu, stub!\n", iface, word_size);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_get_IntegerDecode(IMpegAudioDecoder *iface, ULONG *integer_decode)
{
    FIXME("iface %p, integer_decode %p, stub!\n", iface, integer_decode);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_put_IntegerDecode(IMpegAudioDecoder *iface, ULONG integer_decode)
{
    FIXME("iface %p, integer_decode %lu, stub!\n", iface, integer_decode);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_get_DualMode(IMpegAudioDecoder *iface, ULONG *dual_mode)
{
    FIXME("iface %p, dual_mode %p, stub!\n", iface, dual_mode);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_put_DualMode(IMpegAudioDecoder *iface, ULONG dual_mode)
{
    FIXME("iface %p, dual_mode %lu, stub!\n", iface, dual_mode);
    return E_NOTIMPL;
}

static HRESULT WINAPI mpeg_audio_decoder_get_AudioFormat(IMpegAudioDecoder *iface, MPEG1WAVEFORMAT *format)
{
    FIXME("iface %p, format %p, stub!\n", iface, format);
    return E_NOTIMPL;
}

static const IMpegAudioDecoderVtbl mpeg_audio_decoder_vtbl =
{
    mpeg_audio_decoder_QueryInterface,
    mpeg_audio_decoder_AddRef,
    mpeg_audio_decoder_Release,
    mpeg_audio_decoder_get_FrequencyDivider,
    mpeg_audio_decoder_put_FrequencyDivider,
    mpeg_audio_decoder_get_DecoderAccuracy,
    mpeg_audio_decoder_put_DecoderAccuracy,
    mpeg_audio_decoder_get_Stereo,
    mpeg_audio_decoder_put_Stereo,
    mpeg_audio_decoder_get_DecoderWordSize,
    mpeg_audio_decoder_put_DecoderWordSize,
    mpeg_audio_decoder_get_IntegerDecode,
    mpeg_audio_decoder_put_IntegerDecode,
    mpeg_audio_decoder_get_DualMode,
    mpeg_audio_decoder_put_DualMode,
    mpeg_audio_decoder_get_AudioFormat,
};

/* Sink pin */
static HRESULT decoder_sink_query_accept(struct strmbase_pin *pin, const AM_MEDIA_TYPE *mt)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->filter);
    return filter->ops->sink_query_accept(filter, mt);
}

static HRESULT decoder_sink_query_interface(struct strmbase_pin *pin, REFIID iid, void **out)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->filter);

    if (IsEqualGUID(iid, &IID_IMemInputPin))
        *out = &filter->sink.IMemInputPin_iface;
    else if (IsEqualGUID(iid, &IID_IQualityControl))
        *out = &filter->sink_IQualityControl_iface;
    else
        return E_NOINTERFACE;

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static HRESULT WINAPI decoder_sink_receive(struct strmbase_sink *pin, IMediaSample *sample)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->pin.filter);
    struct winedmo_decoder_packet pkt = {0};
    REFERENCE_TIME start = 0, end = 0;
    BYTE *src_ptr;
    LONG src_len;
    HRESULT hr;

    if (!filter->source.pMemInputPin)
    {
        WARN("Source is not connected, returning VFW_E_NOT_CONNECTED.\n");
        return VFW_E_NOT_CONNECTED;
    }

    if (filter->filter.state == State_Stopped)
        return VFW_E_WRONG_STATE;

    if (filter->sink.flushing)
        return S_FALSE;

    if (!filter->decoder.handle)
        return VFW_E_WRONG_STATE;

    if (FAILED(hr = IMediaSample_GetPointer(sample, &src_ptr)))
        return hr;
    src_len = IMediaSample_GetActualDataLength(sample);
    if (src_len <= 0)
        return S_OK;

    pkt.data = src_ptr;
    pkt.size = (UINT32)src_len;
    if (IMediaSample_GetTime(sample, &start, &end) == S_OK)
    {
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_HAS_PTS;
        pkt.pts = start;
        pkt.duration = end > start ? (end - start) : 0;
    }
    if (IMediaSample_IsDiscontinuity(sample) == S_OK)
    {
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_DISCONTINUITY;
        filter->discontinuity = true;
    }

    if (FAILED(hr = filter->ops->process_input(filter, &pkt)))
        return hr;

    return filter->ops->deliver_output(filter);
}

static HRESULT decoder_sink_eos(struct strmbase_sink *pin)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->pin.filter);

    if (filter->decoder.handle && filter->source.pMemInputPin)
    {
        filter->ops->drain_decoder(filter);
        filter->ops->deliver_output(filter);
    }

    if (filter->source.pin.peer)
        return IPin_EndOfStream(filter->source.pin.peer);
    return S_OK;
}

static HRESULT decoder_sink_begin_flush(struct strmbase_sink *pin)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->pin.filter);

    if (filter->source.pin.peer)
        return IPin_BeginFlush(filter->source.pin.peer);
    return S_OK;
}

static HRESULT decoder_sink_end_flush(struct strmbase_sink *pin)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->pin.filter);

    EnterCriticalSection(&filter->filter.stream_cs);
    if (filter->decoder.handle)
        filter->ops->flush_decoder(filter);
    filter->discontinuity = true;
    filter->has_last_pts = false;
    LeaveCriticalSection(&filter->filter.stream_cs);

    if (filter->source.pin.peer)
        return IPin_EndFlush(filter->source.pin.peer);
    return S_OK;
}

static HRESULT decoder_sink_new_segment(struct strmbase_sink *pin,
        REFERENCE_TIME start, REFERENCE_TIME stop, double rate)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->pin.filter);

    if (filter->source.pin.peer)
        return IPin_NewSegment(filter->source.pin.peer, start, stop, rate);
    return S_OK;
}

static const struct strmbase_sink_ops sink_ops =
{
    .base.pin_query_accept = decoder_sink_query_accept,
    .base.pin_query_interface = decoder_sink_query_interface,
    .pfnReceive = decoder_sink_receive,
    .sink_eos = decoder_sink_eos,
    .sink_begin_flush = decoder_sink_begin_flush,
    .sink_end_flush = decoder_sink_end_flush,
    .sink_new_segment = decoder_sink_new_segment,
};

/* Source pin */
static HRESULT decoder_source_query_accept(struct strmbase_pin *pin, const AM_MEDIA_TYPE *mt)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->filter);
    return filter->ops->source_query_accept(filter, mt);
}

static HRESULT decoder_source_get_media_type(struct strmbase_pin *pin, unsigned int index, AM_MEDIA_TYPE *mt)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->filter);
    return filter->ops->source_get_media_type(filter, index, mt);
}

static HRESULT decoder_source_query_interface(struct strmbase_pin *pin, REFIID iid, void **out)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->filter);

    if (IsEqualGUID(iid, &IID_IMediaPosition))
        *out = &filter->passthrough.IMediaPosition_iface;
    else if (IsEqualGUID(iid, &IID_IMediaSeeking))
        *out = &filter->passthrough.IMediaSeeking_iface;
    else if (IsEqualGUID(iid, &IID_IQualityControl))
        *out = &filter->source_IQualityControl_iface;
    else
        return E_NOINTERFACE;

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static HRESULT WINAPI decoder_source_decide_buffer_size(struct strmbase_source *pin,
        IMemAllocator *allocator, ALLOCATOR_PROPERTIES *props)
{
    struct decoder_filter *filter = impl_from_strmbase_filter(pin->pin.filter);
    return filter->ops->source_decide_buffer_size(filter, allocator, props);
}

static const struct strmbase_source_ops source_ops =
{
    .base.pin_query_accept = decoder_source_query_accept,
    .base.pin_get_media_type = decoder_source_get_media_type,
    .base.pin_query_interface = decoder_source_query_interface,
    .pfnAttemptConnection = BaseOutputPinImpl_AttemptConnection,
    .pfnDecideAllocator = BaseOutputPinImpl_DecideAllocator,
    .pfnDecideBufferSize = decoder_source_decide_buffer_size,
};

/* IQualityControl */
static struct decoder_filter *impl_from_sink_IQualityControl(IQualityControl *iface)
{
    return CONTAINING_RECORD(iface, struct decoder_filter, sink_IQualityControl_iface);
}

static HRESULT WINAPI sink_quality_control_QueryInterface(IQualityControl *iface, REFIID iid, void **out)
{
    struct decoder_filter *filter = impl_from_sink_IQualityControl(iface);
    return IPin_QueryInterface(&filter->source.pin.IPin_iface, iid, out);
}

static ULONG WINAPI sink_quality_control_AddRef(IQualityControl *iface)
{
    struct decoder_filter *filter = impl_from_sink_IQualityControl(iface);
    return IPin_AddRef(&filter->source.pin.IPin_iface);
}

static ULONG WINAPI sink_quality_control_Release(IQualityControl *iface)
{
    struct decoder_filter *filter = impl_from_sink_IQualityControl(iface);
    return IPin_Release(&filter->source.pin.IPin_iface);
}

static HRESULT WINAPI sink_quality_control_Notify(IQualityControl *iface, IBaseFilter *sender, Quality q)
{
    return S_OK;
}

static HRESULT WINAPI sink_quality_control_SetSink(IQualityControl *iface, IQualityControl *sink)
{
    struct decoder_filter *filter = impl_from_sink_IQualityControl(iface);
    filter->qc_sink = sink;
    return S_OK;
}

static const IQualityControlVtbl sink_quality_control_vtbl =
{
    sink_quality_control_QueryInterface,
    sink_quality_control_AddRef,
    sink_quality_control_Release,
    sink_quality_control_Notify,
    sink_quality_control_SetSink,
};

static struct decoder_filter *impl_from_source_IQualityControl(IQualityControl *iface)
{
    return CONTAINING_RECORD(iface, struct decoder_filter, source_IQualityControl_iface);
}

static HRESULT WINAPI source_quality_control_QueryInterface(IQualityControl *iface, REFIID iid, void **out)
{
    struct decoder_filter *filter = impl_from_source_IQualityControl(iface);
    return IPin_QueryInterface(&filter->source.pin.IPin_iface, iid, out);
}

static ULONG WINAPI source_quality_control_AddRef(IQualityControl *iface)
{
    struct decoder_filter *filter = impl_from_source_IQualityControl(iface);
    return IPin_AddRef(&filter->source.pin.IPin_iface);
}

static ULONG WINAPI source_quality_control_Release(IQualityControl *iface)
{
    struct decoder_filter *filter = impl_from_source_IQualityControl(iface);
    return IPin_Release(&filter->source.pin.IPin_iface);
}

static HRESULT WINAPI source_quality_control_Notify(IQualityControl *iface, IBaseFilter *sender, Quality q)
{
    struct decoder_filter *filter = impl_from_source_IQualityControl(iface);
    IQualityControl *peer;
    HRESULT hr = VFW_E_NOT_FOUND;

    if (filter->qc_sink)
        return IQualityControl_Notify(filter->qc_sink, &filter->filter.IBaseFilter_iface, q);

    if (filter->sink.pin.peer
            && SUCCEEDED(IPin_QueryInterface(filter->sink.pin.peer, &IID_IQualityControl, (void **)&peer)))
    {
        hr = IQualityControl_Notify(peer, &filter->filter.IBaseFilter_iface, q);
        IQualityControl_Release(peer);
    }

    return hr;
}

static HRESULT WINAPI source_quality_control_SetSink(IQualityControl *iface, IQualityControl *sink)
{
    return S_OK;
}

static const IQualityControlVtbl source_quality_control_vtbl =
{
    source_quality_control_QueryInterface,
    source_quality_control_AddRef,
    source_quality_control_Release,
    source_quality_control_Notify,
    source_quality_control_SetSink,
};

static HRESULT decoder_filter_create(IUnknown *outer, const CLSID *clsid,
        const struct decoder_ops *ops, struct decoder_filter **out)
{
    struct decoder_filter *object;

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    strmbase_filter_init(&object->filter, outer, clsid, &filter_ops);
    strmbase_sink_init(&object->sink, &object->filter, L"In", &sink_ops, NULL);
    strmbase_source_init(&object->source, &object->filter, L"Out", &source_ops);

    strmbase_passthrough_init(&object->passthrough, (IUnknown *)&object->source.pin.IPin_iface);
    ISeekingPassThru_Init(&object->passthrough.ISeekingPassThru_iface, FALSE, &object->sink.pin.IPin_iface);

    object->sink_IQualityControl_iface.lpVtbl = &sink_quality_control_vtbl;
    object->source_IQualityControl_iface.lpVtbl = &source_quality_control_vtbl;
    object->ops = ops;

    *out = object;
    return S_OK;
}

/* ======================== MPEG-1 Audio Decoder ======================== */

static HRESULT mpeg_audio_sink_query_accept(struct decoder_filter *filter, const AM_MEDIA_TYPE *mt)
{
    const MPEG1WAVEFORMAT *format;

    if (!IsEqualGUID(&mt->majortype, &MEDIATYPE_Audio))
        return S_FALSE;

    if (!IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_MPEG1Packet)
            && !IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_MPEG1Payload)
            && !IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_MPEG1AudioPayload)
            && !IsEqualGUID(&mt->subtype, &GUID_NULL))
        return S_FALSE;

    if (!IsEqualGUID(&mt->formattype, &FORMAT_WaveFormatEx)
            || mt->cbFormat < sizeof(MPEG1WAVEFORMAT))
        return S_FALSE;

    format = (const MPEG1WAVEFORMAT *)mt->pbFormat;
    if (format->wfx.wFormatTag != WAVE_FORMAT_MPEG
            || format->fwHeadLayer == ACM_MPEG_LAYER3)
        return S_FALSE;

    return S_OK;
}

static HRESULT mpeg_audio_source_query_accept(struct decoder_filter *filter, const AM_MEDIA_TYPE *mt)
{
    const MPEG1WAVEFORMAT *input_format;
    const WAVEFORMATEX *output_format;
    DWORD expected_avg_bytes_per_sec;
    WORD expected_block_align;

    if (!filter->sink.pin.peer)
        return S_FALSE;

    if (!IsEqualGUID(&mt->majortype, &MEDIATYPE_Audio)
            || !IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_PCM)
            || !IsEqualGUID(&mt->formattype, &FORMAT_WaveFormatEx)
            || mt->cbFormat < sizeof(WAVEFORMATEX))
        return S_FALSE;

    input_format = (const MPEG1WAVEFORMAT *)filter->sink.pin.mt.pbFormat;
    output_format = (const WAVEFORMATEX *)mt->pbFormat;

    if (output_format->wFormatTag != WAVE_FORMAT_PCM
            || input_format->wfx.nSamplesPerSec != output_format->nSamplesPerSec
            || input_format->wfx.nChannels != output_format->nChannels
            || (output_format->wBitsPerSample != 8 && output_format->wBitsPerSample != 16))
        return S_FALSE;

    expected_block_align = output_format->nChannels * output_format->wBitsPerSample / 8;
    expected_avg_bytes_per_sec = expected_block_align * output_format->nSamplesPerSec;

    if (output_format->nBlockAlign != expected_block_align
            || output_format->nAvgBytesPerSec != expected_avg_bytes_per_sec)
        return S_FALSE;

    return S_OK;
}

static HRESULT mpeg_audio_source_get_media_type(struct decoder_filter *filter, unsigned int index, AM_MEDIA_TYPE *mt)
{
    const MPEG1WAVEFORMAT *input_format;
    WAVEFORMATEX *output_format;

    if (!filter->sink.pin.peer || index > 1)
        return VFW_S_NO_MORE_ITEMS;

    input_format = (const MPEG1WAVEFORMAT *)filter->sink.pin.mt.pbFormat;

    if (!(output_format = CoTaskMemAlloc(sizeof(*output_format))))
        return E_OUTOFMEMORY;

    memset(output_format, 0, sizeof(*output_format));
    output_format->wFormatTag = WAVE_FORMAT_PCM;
    output_format->nSamplesPerSec = input_format->wfx.nSamplesPerSec;
    output_format->nChannels = input_format->wfx.nChannels;
    output_format->wBitsPerSample = index ? 8 : 16;
    output_format->nBlockAlign = output_format->nChannels * output_format->wBitsPerSample / 8;
    output_format->nAvgBytesPerSec = output_format->nBlockAlign * output_format->nSamplesPerSec;

    memset(mt, 0, sizeof(*mt));
    mt->majortype = MEDIATYPE_Audio;
    mt->subtype = MEDIASUBTYPE_PCM;
    mt->bFixedSizeSamples = TRUE;
    mt->lSampleSize = output_format->nBlockAlign;
    mt->formattype = FORMAT_WaveFormatEx;
    mt->cbFormat = sizeof(*output_format);
    mt->pbFormat = (BYTE *)output_format;

    return S_OK;
}

static HRESULT mpeg_audio_source_decide_buffer_size(struct decoder_filter *filter,
        IMemAllocator *allocator, ALLOCATOR_PROPERTIES *props)
{
    const MPEG1WAVEFORMAT *input_format = (const MPEG1WAVEFORMAT *)filter->sink.pin.mt.pbFormat;
    const WAVEFORMATEX *output_format = (const WAVEFORMATEX *)filter->source.pin.mt.pbFormat;
    LONG frame_samples = (input_format->fwHeadLayer & ACM_MPEG_LAYER2) ? 1152 : 384;
    LONG frame_size = frame_samples * output_format->nBlockAlign;
    ALLOCATOR_PROPERTIES ret_props;

    props->cBuffers = max(props->cBuffers, 8);
    props->cbBuffer = max(props->cbBuffer, frame_size * 4);
    props->cbAlign = max(props->cbAlign, 1);

    return IMemAllocator_SetProperties(allocator, props, &ret_props);
}

static HRESULT mpeg_audio_init_decoder(struct decoder_filter *filter)
{
    const WAVEFORMATEX *in_fmt = (const WAVEFORMATEX *)filter->sink.pin.mt.pbFormat;
    const WAVEFORMATEX *out_fmt = (const WAVEFORMATEX *)filter->source_mt.pbFormat;
    struct winedmo_audio_decoder_config cfg = {0};
    NTSTATUS status;

    cfg.subtype = MFAudioFormat_MPEG;
    cfg.channels = in_fmt->nChannels;
    cfg.sample_rate = in_fmt->nSamplesPerSec;
    cfg.bits_per_sample = in_fmt->wBitsPerSample;
    cfg.block_align = in_fmt->nBlockAlign;
    cfg.avg_bytes_per_sec = in_fmt->nAvgBytesPerSec;

    cfg.output.format_tag = WAVE_FORMAT_PCM;
    cfg.output.channels = out_fmt->nChannels;
    cfg.output.sample_rate = out_fmt->nSamplesPerSec;
    cfg.output.bits_per_sample = out_fmt->wBitsPerSample ? out_fmt->wBitsPerSample : 16;

    if ((status = winedmo_audio_decoder_create(&cfg, NULL, 0, &filter->decoder)))
    {
        ERR("winedmo_audio_decoder_create failed, status %#lx.\n", status);
        return E_FAIL;
    }

    return S_OK;
}

static void mpeg_audio_destroy_decoder(struct decoder_filter *filter)
{
    winedmo_audio_decoder_destroy(&filter->decoder);
}

static HRESULT mpeg_audio_deliver_output(struct decoder_filter *filter)
{
    const WAVEFORMATEX *out_fmt = (const WAVEFORMATEX *)filter->source_mt.pbFormat;
    struct winedmo_decoder_output_info info;
    IMediaSample *output_sample;
    BYTE *dst_ptr;
    LONG dst_cap;
    NTSTATUS status;
    HRESULT hr;

    for (;;)
    {
        if (FAILED(hr = IMemAllocator_GetBuffer(filter->source.pAllocator, &output_sample, NULL, NULL, 0)))
            return hr;

        if (FAILED(hr = IMediaSample_GetPointer(output_sample, &dst_ptr)))
        {
            IMediaSample_Release(output_sample);
            return hr;
        }
        dst_cap = IMediaSample_GetSize(output_sample);

        memset(&info, 0, sizeof(info));
        status = winedmo_audio_decoder_process_output(filter->decoder, dst_ptr, dst_cap, &info);
        if (status == STATUS_NO_MORE_ENTRIES)
        {
            IMediaSample_Release(output_sample);
            return S_OK;
        }
        if (status != STATUS_SUCCESS)
        {
            ERR("winedmo_audio_decoder_process_output failed, status %#lx.\n", status);
            IMediaSample_Release(output_sample);
            return E_FAIL;
        }

        IMediaSample_SetActualDataLength(output_sample, info.size);
        IMediaSample_SetSyncPoint(output_sample, TRUE);
        IMediaSample_SetPreroll(output_sample, FALSE);
        IMediaSample_SetDiscontinuity(output_sample, filter->discontinuity);
        filter->discontinuity = false;

        if (info.flags & WINEDMO_DECODER_OUT_FLAG_HAS_PTS)
        {
            REFERENCE_TIME start = info.pts;
            REFERENCE_TIME dur = info.duration;
            REFERENCE_TIME end;
            if (!dur && out_fmt->nAvgBytesPerSec)
                dur = MulDiv(info.size, 10000000, out_fmt->nAvgBytesPerSec);
            end = start + dur;
            IMediaSample_SetTime(output_sample, &start, &end);
        }
        else
        {
            IMediaSample_SetTime(output_sample, NULL, NULL);
        }

        hr = IMemInputPin_Receive(filter->source.pMemInputPin, output_sample);
        IMediaSample_Release(output_sample);
        if (FAILED(hr) || hr == S_FALSE)
            return hr;
    }
}

static HRESULT mpeg_audio_process_input(struct decoder_filter *filter, const struct winedmo_decoder_packet *pkt)
{
    NTSTATUS status = winedmo_audio_decoder_process_input(filter->decoder, pkt);
    if (status == STATUS_DEVICE_BUSY)
    {
        HRESULT hr = mpeg_audio_deliver_output(filter);
        if (FAILED(hr))
            return hr;
        status = winedmo_audio_decoder_process_input(filter->decoder, pkt);
    }
    return status ? E_FAIL : S_OK;
}

static void mpeg_audio_drain_decoder(struct decoder_filter *filter)
{
    winedmo_audio_decoder_drain(filter->decoder);
}

static void mpeg_audio_flush_decoder(struct decoder_filter *filter)
{
    winedmo_audio_decoder_flush(filter->decoder);
}

static const struct decoder_ops mpeg_audio_ops =
{
    .sink_query_accept = mpeg_audio_sink_query_accept,
    .source_query_accept = mpeg_audio_source_query_accept,
    .source_get_media_type = mpeg_audio_source_get_media_type,
    .source_decide_buffer_size = mpeg_audio_source_decide_buffer_size,
    .init_decoder = mpeg_audio_init_decoder,
    .destroy_decoder = mpeg_audio_destroy_decoder,
    .process_input = mpeg_audio_process_input,
    .deliver_output = mpeg_audio_deliver_output,
    .drain_decoder = mpeg_audio_drain_decoder,
    .flush_decoder = mpeg_audio_flush_decoder,
};

HRESULT mpeg_audio_codec_create(IUnknown *outer, IUnknown **out)
{
    struct decoder_filter *object;
    HRESULT hr;

    if (winedmo_audio_decoder_check(&MFAudioFormat_MPEG))
    {
        ERR("FFmpeg MPEG audio decoder is not available.\n");
        return E_FAIL;
    }

    if (FAILED(hr = decoder_filter_create(outer, &CLSID_CMpegAudioCodec, &mpeg_audio_ops, &object)))
        return hr;

    wcscpy(object->sink.pin.name, L"XForm In");
    wcscpy(object->source.pin.name, L"XForm Out");
    object->IMpegAudioDecoder_iface.lpVtbl = &mpeg_audio_decoder_vtbl;

    TRACE("Created MPEG audio decoder %p.\n", object);
    *out = &object->filter.IUnknown_inner;
    return S_OK;
}

/* ======================== MPEG-1 Video Decoder ======================== */

struct video_subtype_info
{
    const GUID *subtype;
    WORD bit_count;
    DWORD compression;
    bool bitfields_565;
};

static const struct video_subtype_info mpeg_video_outputs[] =
{
    { &MEDIASUBTYPE_YV12,   12, mmioFOURCC('Y','V','1','2'), false },
    { &MEDIASUBTYPE_YUY2,   16, mmioFOURCC('Y','U','Y','2'), false },
    { &MEDIASUBTYPE_UYVY,   16, mmioFOURCC('U','Y','V','Y'), false },
    { &MEDIASUBTYPE_RGB24,  24, BI_RGB,                      false },
    { &MEDIASUBTYPE_RGB32,  32, BI_RGB,                      false },
    { &MEDIASUBTYPE_RGB565, 16, BI_BITFIELDS,                true  },
    { &MEDIASUBTYPE_RGB555, 16, BI_RGB,                      false },
};

static DWORD video_image_size(const GUID *subtype, UINT32 width, UINT32 height)
{
    if (IsEqualGUID(subtype, &MEDIASUBTYPE_YV12))
        return ALIGN(width, 4) * ALIGN(height, 2) + 2 * ALIGN((width + 1) / 2, 4) * ((height + 1) / 2);
    if (IsEqualGUID(subtype, &MEDIASUBTYPE_YUY2) || IsEqualGUID(subtype, &MEDIASUBTYPE_UYVY)
            || IsEqualGUID(subtype, &MEDIASUBTYPE_RGB565) || IsEqualGUID(subtype, &MEDIASUBTYPE_RGB555))
        return ALIGN(width * 2, 4) * height;
    if (IsEqualGUID(subtype, &MEDIASUBTYPE_RGB24))
        return ALIGN(width * 3, 4) * height;
    if (IsEqualGUID(subtype, &MEDIASUBTYPE_RGB32) || IsEqualGUID(subtype, &MEDIASUBTYPE_ARGB32))
        return width * height * 4;
    return width * height * 4;
}

static HRESULT mpeg_video_sink_query_accept(struct decoder_filter *filter, const AM_MEDIA_TYPE *mt)
{
    if (!IsEqualGUID(&mt->majortype, &MEDIATYPE_Video)
            || !IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_MPEG1Payload)
            || !IsEqualGUID(&mt->formattype, &FORMAT_MPEGVideo)
            || mt->cbFormat < sizeof(MPEG1VIDEOINFO))
        return S_FALSE;

    return S_OK;
}

static HRESULT mpeg_video_source_query_accept(struct decoder_filter *filter, const AM_MEDIA_TYPE *mt)
{
    unsigned int i;

    if (!filter->sink.pin.peer)
        return S_FALSE;

    if (!IsEqualGUID(&mt->majortype, &MEDIATYPE_Video)
            || !IsEqualGUID(&mt->formattype, &FORMAT_VideoInfo)
            || mt->cbFormat < sizeof(VIDEOINFOHEADER))
        return S_FALSE;

    for (i = 0; i < ARRAY_SIZE(mpeg_video_outputs); ++i)
    {
        if (IsEqualGUID(&mt->subtype, mpeg_video_outputs[i].subtype))
            return S_OK;
    }

    return S_FALSE;
}

static HRESULT mpeg_video_source_get_media_type(struct decoder_filter *filter, unsigned int index, AM_MEDIA_TYPE *mt)
{
    const MPEG1VIDEOINFO *input_format;
    const struct video_subtype_info *info;
    VIDEOINFO *video_format;
    UINT32 width, height;

    if (!filter->sink.pin.peer || index >= ARRAY_SIZE(mpeg_video_outputs))
        return VFW_S_NO_MORE_ITEMS;

    input_format = (const MPEG1VIDEOINFO *)filter->sink.pin.mt.pbFormat;
    info = &mpeg_video_outputs[index];
    width = input_format->hdr.bmiHeader.biWidth;
    height = abs(input_format->hdr.bmiHeader.biHeight);

    if (!(video_format = CoTaskMemAlloc(sizeof(*video_format))))
        return E_OUTOFMEMORY;

    memset(video_format, 0, sizeof(*video_format));
    SetRect(&video_format->rcSource, 0, 0, width, height);
    video_format->AvgTimePerFrame = input_format->hdr.AvgTimePerFrame;
    video_format->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    video_format->bmiHeader.biWidth = width;
    video_format->bmiHeader.biHeight = height;
    video_format->bmiHeader.biPlanes = 1;
    video_format->bmiHeader.biBitCount = info->bit_count;
    video_format->bmiHeader.biCompression = info->compression;
    video_format->bmiHeader.biSizeImage = video_image_size(info->subtype, width, height);
    video_format->bmiHeader.biXPelsPerMeter = 2000;
    video_format->bmiHeader.biYPelsPerMeter = 2000;
    if (video_format->AvgTimePerFrame)
        video_format->dwBitRate = MulDiv(video_format->bmiHeader.biSizeImage * 8, 10000000, video_format->AvgTimePerFrame);

    memset(mt, 0, sizeof(*mt));
    mt->majortype = MEDIATYPE_Video;
    mt->subtype = *info->subtype;
    mt->bFixedSizeSamples = TRUE;
    mt->bTemporalCompression = FALSE;
    mt->lSampleSize = video_format->bmiHeader.biSizeImage;
    mt->formattype = FORMAT_VideoInfo;
    mt->cbFormat = sizeof(VIDEOINFOHEADER);
    mt->pbFormat = (BYTE *)video_format;

    if (info->bitfields_565)
    {
        mt->cbFormat = offsetof(VIDEOINFO, dwBitMasks[3]);
        video_format->dwBitMasks[iRED]   = 0xf800;
        video_format->dwBitMasks[iGREEN] = 0x07e0;
        video_format->dwBitMasks[iBLUE]  = 0x001f;
    }

    return S_OK;
}

static HRESULT mpeg_video_source_decide_buffer_size(struct decoder_filter *filter,
        IMemAllocator *allocator, ALLOCATOR_PROPERTIES *props)
{
    const VIDEOINFOHEADER *output_format = (const VIDEOINFOHEADER *)filter->source.pin.mt.pbFormat;
    ALLOCATOR_PROPERTIES ret_props;

    props->cBuffers = max(props->cBuffers, 1);
    props->cbBuffer = max(props->cbBuffer, output_format->bmiHeader.biSizeImage);
    props->cbAlign = max(props->cbAlign, 1);

    return IMemAllocator_SetProperties(allocator, props, &ret_props);
}

static HRESULT mpeg_video_init_decoder(struct decoder_filter *filter)
{
    const MPEG1VIDEOINFO *in_fmt = (const MPEG1VIDEOINFO *)filter->sink.pin.mt.pbFormat;
    struct winedmo_video_decoder_config cfg = {0};
    const void *extradata = NULL;
    UINT32 extradata_size = 0;
    NTSTATUS status;

    cfg.subtype = MEDIASUBTYPE_MPEG1Payload;
    cfg.width = in_fmt->hdr.bmiHeader.biWidth;
    cfg.height = abs(in_fmt->hdr.bmiHeader.biHeight);
    video_format_from_mt(&filter->source_mt, &cfg.output);

    filter->avg_frame_time = in_fmt->hdr.AvgTimePerFrame;

    if (in_fmt->cbSequenceHeader
            && filter->sink.pin.mt.cbFormat >= offsetof(MPEG1VIDEOINFO, bSequenceHeader[in_fmt->cbSequenceHeader]))
    {
        extradata = in_fmt->bSequenceHeader;
        extradata_size = in_fmt->cbSequenceHeader;
    }

    if ((status = winedmo_video_decoder_create(&cfg, extradata, extradata_size, &filter->decoder)))
    {
        ERR("winedmo_video_decoder_create failed, status %#lx.\n", status);
        return E_FAIL;
    }

    return S_OK;
}

static void mpeg_video_destroy_decoder(struct decoder_filter *filter)
{
    winedmo_video_decoder_destroy(&filter->decoder);
}

static HRESULT mpeg_video_deliver_output(struct decoder_filter *filter)
{
    struct winedmo_decoder_output_info info;
    IMediaSample *output_sample;
    AM_MEDIA_TYPE *mt;
    BYTE *dst_ptr;
    LONG dst_cap;
    NTSTATUS status;
    HRESULT hr;

    for (;;)
    {
        if (FAILED(hr = IMemAllocator_GetBuffer(filter->source.pAllocator, &output_sample, NULL, NULL, 0)))
            return hr;

        if ((hr = IMediaSample_GetMediaType(output_sample, &mt)) == S_OK)
        {
            if (compare_media_types(mt, &filter->source_mt))
            {
                DeleteMediaType(mt);
            }
            else
            {
                struct winedmo_video_format out_fmt;
                FreeMediaType(&filter->source_mt);
                filter->source_mt = *mt;
                CoTaskMemFree(mt);

                video_format_from_mt(&filter->source_mt, &out_fmt);
                winedmo_video_decoder_set_output_format(filter->decoder, &out_fmt);
            }
        }

        if (FAILED(hr = IMediaSample_GetPointer(output_sample, &dst_ptr)))
        {
            IMediaSample_Release(output_sample);
            return hr;
        }
        dst_cap = IMediaSample_GetSize(output_sample);

        memset(&info, 0, sizeof(info));
        status = winedmo_video_decoder_process_output(filter->decoder, dst_ptr, dst_cap, 0, &info);
        if (status == STATUS_MEDIA_CHANGED)
            status = winedmo_video_decoder_process_output(filter->decoder, dst_ptr, dst_cap, 0, &info);

        if (status == STATUS_NO_MORE_ENTRIES)
        {
            IMediaSample_Release(output_sample);
            return S_OK;
        }
        if (status != STATUS_SUCCESS)
        {
            ERR("winedmo_video_decoder_process_output failed, status %#lx.\n", status);
            IMediaSample_Release(output_sample);
            return E_FAIL;
        }

        IMediaSample_SetActualDataLength(output_sample, info.size);
        IMediaSample_SetSyncPoint(output_sample, (info.flags & WINEDMO_DECODER_OUT_FLAG_KEYFRAME) ? TRUE : FALSE);
        IMediaSample_SetPreroll(output_sample, FALSE);
        IMediaSample_SetDiscontinuity(output_sample, filter->discontinuity);
        filter->discontinuity = false;

        if (info.flags & WINEDMO_DECODER_OUT_FLAG_HAS_PTS)
        {
            REFERENCE_TIME start = info.pts;
            REFERENCE_TIME dur = info.duration ? info.duration : filter->avg_frame_time;
            REFERENCE_TIME end = start + dur;
            filter->last_pts = end;
            filter->has_last_pts = true;
            IMediaSample_SetTime(output_sample, &start, &end);
        }
        else if (filter->has_last_pts && filter->avg_frame_time)
        {
            REFERENCE_TIME start = filter->last_pts;
            REFERENCE_TIME end = start + filter->avg_frame_time;
            filter->last_pts = end;
            IMediaSample_SetTime(output_sample, &start, &end);
        }
        else
        {
            IMediaSample_SetTime(output_sample, NULL, NULL);
        }

        hr = IMemInputPin_Receive(filter->source.pMemInputPin, output_sample);
        IMediaSample_Release(output_sample);
        if (FAILED(hr) || hr == S_FALSE)
            return hr;
    }
}

static HRESULT mpeg_video_process_input(struct decoder_filter *filter, const struct winedmo_decoder_packet *pkt)
{
    NTSTATUS status = winedmo_video_decoder_process_input(filter->decoder, pkt);
    if (status == STATUS_DEVICE_BUSY)
    {
        HRESULT hr = mpeg_video_deliver_output(filter);
        if (FAILED(hr))
            return hr;
        status = winedmo_video_decoder_process_input(filter->decoder, pkt);
    }
    return status ? E_FAIL : S_OK;
}

static void mpeg_video_drain_decoder(struct decoder_filter *filter)
{
    winedmo_video_decoder_drain(filter->decoder);
}

static void mpeg_video_flush_decoder(struct decoder_filter *filter)
{
    winedmo_video_decoder_flush(filter->decoder);
}

static const struct decoder_ops mpeg_video_ops =
{
    .sink_query_accept = mpeg_video_sink_query_accept,
    .source_query_accept = mpeg_video_source_query_accept,
    .source_get_media_type = mpeg_video_source_get_media_type,
    .source_decide_buffer_size = mpeg_video_source_decide_buffer_size,
    .init_decoder = mpeg_video_init_decoder,
    .destroy_decoder = mpeg_video_destroy_decoder,
    .process_input = mpeg_video_process_input,
    .deliver_output = mpeg_video_deliver_output,
    .drain_decoder = mpeg_video_drain_decoder,
    .flush_decoder = mpeg_video_flush_decoder,
};

HRESULT mpeg_video_codec_create(IUnknown *outer, IUnknown **out)
{
    struct decoder_filter *object;
    HRESULT hr;

    if (winedmo_video_decoder_check(&MEDIASUBTYPE_MPEG1Payload))
    {
        ERR("FFmpeg MPEG-1 video decoder is not available.\n");
        return E_FAIL;
    }

    if (FAILED(hr = decoder_filter_create(outer, &CLSID_CMpegVideoCodec, &mpeg_video_ops, &object)))
        return hr;

    object->is_video = true;
    wcscpy(object->sink.pin.name, L"Input");
    wcscpy(object->source.pin.name, L"Output");

    TRACE("Created MPEG video decoder %p.\n", object);
    *out = &object->filter.IUnknown_inner;
    return S_OK;
}
