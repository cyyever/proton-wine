/*
 * DirectShow parser / splitter filters (AVI, MPEG-1, WAVE) via winedmo (FFmpeg)
 *
 * Copyright 2010 Maarten Lankhorst for CodeWeavers
 * Copyright 2010 Aric Stewart for CodeWeavers
 * Copyright 2019-2020 Zebediah Figura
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

#include <limits.h>
#include <stdlib.h>

#include "quartz_private.h"
#include "amvideo.h"
#include "mmreg.h"
#include "mpegtype.h"
#include "ks.h"
#include "ksmedia.h"
#include "wine/winedmo.h"

WINE_DEFAULT_DEBUG_CHANNEL(quartz);

#define ALIGN(n, alignment) (((n) + (alignment) - 1) & ~((alignment) - 1))

static const GUID MEDIASUBTYPE_MP3 = {WAVE_FORMAT_MPEGLAYER3, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

enum parser_kind
{
    PARSER_WAVE,
    PARSER_AVI,
    PARSER_MPEG1,
};

struct async_reader_stream
{
    struct winedmo_stream stream;
    IAsyncReader *reader;
    UINT64 pos;
    UINT64 size;
};

struct demux_buffer
{
    IMediaBuffer IMediaBuffer_iface;
    BYTE *data;
    DWORD capacity;
    DWORD length;
};

struct parser_source
{
    struct strmbase_source pin;
    IQualityControl IQualityControl_iface;
    SourceSeeking seek;

    unsigned int stream_index;
    AM_MEDIA_TYPE mt;
    bool need_segment;
    bool discontinuity;
};

struct parser
{
    struct strmbase_filter filter;
    IAMStreamSelect IAMStreamSelect_iface;

    struct strmbase_sink sink;
    IAsyncReader *reader;
    struct async_reader_stream reader_stream;

    struct winedmo_demuxer demuxer;
    INT64 duration;
    UINT stream_count;

    struct parser_source **sources;
    unsigned int source_count;
    enum parser_kind kind;
    bool enum_sink_first;

    CRITICAL_SECTION streaming_cs;
    CRITICAL_SECTION demux_cs;
    CONDITION_VARIABLE flushing_cv;
    HANDLE stream_thread;
    bool streaming;
    bool flushing;
    bool eos;
    bool sink_connected;
};

static inline struct parser *impl_from_strmbase_filter(struct strmbase_filter *iface)
{
    return CONTAINING_RECORD(iface, struct parser, filter);
}

static inline struct parser *impl_from_strmbase_sink(struct strmbase_sink *iface)
{
    return CONTAINING_RECORD(iface, struct parser, sink);
}

static inline struct parser *impl_from_IAMStreamSelect(IAMStreamSelect *iface)
{
    return CONTAINING_RECORD(iface, struct parser, IAMStreamSelect_iface);
}

static inline struct parser_source *impl_source_from_IPin(IPin *iface)
{
    return CONTAINING_RECORD(iface, struct parser_source, pin.pin.IPin_iface);
}

static inline struct parser_source *impl_source_from_IMediaSeeking(IMediaSeeking *iface)
{
    return CONTAINING_RECORD(iface, struct parser_source, seek.IMediaSeeking_iface);
}

static inline struct parser_source *impl_source_from_IQualityControl(IQualityControl *iface)
{
    return CONTAINING_RECORD(iface, struct parser_source, IQualityControl_iface);
}

/* ======================== winedmo_stream over IAsyncReader ======================== */

static NTSTATUS CDECL async_stream_seek(struct winedmo_stream *iface, UINT64 *pos)
{
    struct async_reader_stream *s = CONTAINING_RECORD(iface, struct async_reader_stream, stream);

    if (*pos > s->size)
        *pos = s->size;
    s->pos = *pos;
    return STATUS_SUCCESS;
}

static NTSTATUS CDECL async_stream_read(struct winedmo_stream *iface, BYTE *buffer, ULONG *size)
{
    struct async_reader_stream *s = CONTAINING_RECORD(iface, struct async_reader_stream, stream);
    UINT64 avail;
    ULONG to_read;
    HRESULT hr;

    if (!s->reader)
    {
        *size = 0;
        return STATUS_UNSUCCESSFUL;
    }

    if (s->pos >= s->size)
    {
        *size = 0;
        return STATUS_SUCCESS;
    }

    avail = s->size - s->pos;
    to_read = (*size < avail) ? *size : (ULONG)avail;
    if (!to_read)
    {
        *size = 0;
        return STATUS_SUCCESS;
    }

    hr = IAsyncReader_SyncRead(s->reader, s->pos, to_read, buffer);
    if (FAILED(hr))
    {
        WARN("IAsyncReader::SyncRead(%I64u, %lu) failed, hr %#lx.\n", s->pos, to_read, hr);
        *size = 0;
        return STATUS_UNSUCCESSFUL;
    }

    s->pos += to_read;
    *size = to_read;
    return STATUS_SUCCESS;
}

/* ======================== IMediaBuffer for winedmo_demuxer_read ======================== */

static inline struct demux_buffer *demux_buffer_from_iface(IMediaBuffer *iface)
{
    return CONTAINING_RECORD(iface, struct demux_buffer, IMediaBuffer_iface);
}

static HRESULT WINAPI demux_buffer_QueryInterface(IMediaBuffer *iface, REFIID iid, void **out)
{
    if (IsEqualGUID(iid, &IID_IUnknown) || IsEqualGUID(iid, &IID_IMediaBuffer))
    {
        *out = iface;
        return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}

static ULONG WINAPI demux_buffer_AddRef(IMediaBuffer *iface)
{
    return 2;
}

static ULONG WINAPI demux_buffer_Release(IMediaBuffer *iface)
{
    return 1;
}

static HRESULT WINAPI demux_buffer_SetLength(IMediaBuffer *iface, DWORD length)
{
    struct demux_buffer *buf = demux_buffer_from_iface(iface);
    if (length > buf->capacity)
        return E_INVALIDARG;
    buf->length = length;
    return S_OK;
}

static HRESULT WINAPI demux_buffer_GetMaxLength(IMediaBuffer *iface, DWORD *max_length)
{
    struct demux_buffer *buf = demux_buffer_from_iface(iface);
    *max_length = buf->capacity;
    return S_OK;
}

static HRESULT WINAPI demux_buffer_GetBufferAndLength(IMediaBuffer *iface, BYTE **data, DWORD *length)
{
    struct demux_buffer *buf = demux_buffer_from_iface(iface);
    if (data)
        *data = buf->data;
    if (length)
        *length = buf->length;
    return S_OK;
}

static const IMediaBufferVtbl demux_buffer_vtbl =
{
    demux_buffer_QueryInterface,
    demux_buffer_AddRef,
    demux_buffer_Release,
    demux_buffer_SetLength,
    demux_buffer_GetMaxLength,
    demux_buffer_GetBufferAndLength,
};

/* ======================== Format conversion: winedmo -> AM_MEDIA_TYPE ======================== */

static bool compare_media_types(const AM_MEDIA_TYPE *a, const AM_MEDIA_TYPE *b)
{
    return IsEqualGUID(&a->majortype, &b->majortype)
            && IsEqualGUID(&a->subtype, &b->subtype)
            && IsEqualGUID(&a->formattype, &b->formattype)
            && a->cbFormat == b->cbFormat
            && (!a->cbFormat || !memcmp(a->pbFormat, b->pbFormat, a->cbFormat));
}

static bool amt_from_winedmo_audio(AM_MEDIA_TYPE *mt, const WAVEFORMATEX *wfx)
{
    DWORD src_size = sizeof(WAVEFORMATEX) + wfx->cbSize;

    memset(mt, 0, sizeof(*mt));
    mt->majortype = MEDIATYPE_Audio;
    mt->formattype = FORMAT_WaveFormatEx;

    if (wfx->wFormatTag == WAVE_FORMAT_MPEGLAYER3)
    {
        DWORD dst_size = max(src_size, (DWORD)sizeof(MPEGLAYER3WAVEFORMAT));
        MPEGLAYER3WAVEFORMAT *mp3 = CoTaskMemAlloc(dst_size);
        if (!mp3)
            return false;
        memset(mp3, 0, dst_size);
        memcpy(mp3, wfx, src_size);
        if (wfx->cbSize < sizeof(MPEGLAYER3WAVEFORMAT) - sizeof(WAVEFORMATEX))
        {
            mp3->wfx.cbSize = sizeof(MPEGLAYER3WAVEFORMAT) - sizeof(WAVEFORMATEX);
            mp3->wID = MPEGLAYER3_ID_MPEG;
            mp3->fdwFlags = MPEGLAYER3_FLAG_PADDING_ON;
            mp3->nFramesPerBlock = 1;
            mp3->nCodecDelay = 1393;
        }
        mt->subtype = MEDIASUBTYPE_MP3;
        mt->cbFormat = dst_size;
        mt->pbFormat = (BYTE *)mp3;
        mt->lSampleSize = 1;
        return true;
    }

    if (wfx->wFormatTag == WAVE_FORMAT_MPEG)
    {
        DWORD dst_size = max(src_size, (DWORD)sizeof(MPEG1WAVEFORMAT));
        MPEG1WAVEFORMAT *mpeg = CoTaskMemAlloc(dst_size);
        if (!mpeg)
            return false;
        memset(mpeg, 0, dst_size);
        memcpy(mpeg, wfx, src_size);
        if (wfx->cbSize < sizeof(MPEG1WAVEFORMAT) - sizeof(WAVEFORMATEX))
        {
            mpeg->wfx.cbSize = sizeof(MPEG1WAVEFORMAT) - sizeof(WAVEFORMATEX);
            mpeg->fwHeadLayer = ACM_MPEG_LAYER2;
        }
        mt->subtype = MEDIASUBTYPE_MPEG1AudioPayload;
        mt->cbFormat = dst_size;
        mt->pbFormat = (BYTE *)mpeg;
        mt->lSampleSize = 1;
        return true;
    }

    {
        WAVEFORMATEX *dst = CoTaskMemAlloc(src_size);
        if (!dst)
            return false;
        memcpy(dst, wfx, src_size);

        if (wfx->wFormatTag == WAVE_FORMAT_PCM)
        {
            mt->subtype = MEDIASUBTYPE_PCM;
            mt->bFixedSizeSamples = TRUE;
            mt->lSampleSize = dst->nBlockAlign ? dst->nBlockAlign : 1;
        }
        else if (wfx->wFormatTag == WAVE_FORMAT_IEEE_FLOAT)
        {
            mt->subtype = MEDIASUBTYPE_IEEE_FLOAT;
            mt->bFixedSizeSamples = TRUE;
            mt->lSampleSize = dst->nBlockAlign ? dst->nBlockAlign : 1;
        }
        else if (wfx->wFormatTag == WAVE_FORMAT_EXTENSIBLE && src_size >= sizeof(WAVEFORMATEXTENSIBLE))
        {
            const WAVEFORMATEXTENSIBLE *wfxe = (const WAVEFORMATEXTENSIBLE *)dst;
            mt->subtype = wfxe->SubFormat;
            mt->bFixedSizeSamples = TRUE;
            mt->lSampleSize = dst->nBlockAlign ? dst->nBlockAlign : 1;
        }
        else
        {
            mt->subtype = MEDIASUBTYPE_PCM;
            mt->subtype.Data1 = wfx->wFormatTag;
            mt->bFixedSizeSamples = TRUE;
            mt->lSampleSize = dst->nBlockAlign ? dst->nBlockAlign : 1;
        }

        mt->cbFormat = src_size;
        mt->pbFormat = (BYTE *)dst;
        return true;
    }
}

static bool amt_from_winedmo_video(AM_MEDIA_TYPE *mt, const MFVIDEOFORMAT *mfv)
{
    UINT32 width = mfv->videoInfo.dwWidth;
    UINT32 height = mfv->videoInfo.dwHeight;
    UINT32 extra = mfv->dwSize > sizeof(*mfv) ? mfv->dwSize - sizeof(*mfv) : 0;
    REFERENCE_TIME avg_time = 0;

    if (mfv->videoInfo.FramesPerSecond.Numerator && mfv->videoInfo.FramesPerSecond.Denominator)
        avg_time = MulDiv(10000000, mfv->videoInfo.FramesPerSecond.Denominator, mfv->videoInfo.FramesPerSecond.Numerator);

    memset(mt, 0, sizeof(*mt));
    mt->majortype = MEDIATYPE_Video;

    if (IsEqualGUID(&mfv->guidFormat, &MEDIASUBTYPE_MPEG1Payload))
    {
        DWORD fmt_size = offsetof(MPEG1VIDEOINFO, bSequenceHeader[extra]);
        MPEG1VIDEOINFO *mv;
        if (fmt_size < sizeof(MPEG1VIDEOINFO))
            fmt_size = sizeof(MPEG1VIDEOINFO);
        if (!(mv = CoTaskMemAlloc(fmt_size)))
            return false;
        memset(mv, 0, fmt_size);

        mv->hdr.AvgTimePerFrame = avg_time;
        mv->hdr.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        mv->hdr.bmiHeader.biWidth = width;
        mv->hdr.bmiHeader.biHeight = height;
        mv->hdr.bmiHeader.biPlanes = 1;
        mv->hdr.bmiHeader.biBitCount = 12;
        mv->hdr.bmiHeader.biCompression = MEDIASUBTYPE_MPEG1Payload.Data1;
        mv->hdr.bmiHeader.biSizeImage = ALIGN(width, 4) * ALIGN(height, 2) * 3 / 2;
        if (extra)
        {
            mv->cbSequenceHeader = extra;
            memcpy(mv->bSequenceHeader, mfv + 1, extra);
        }

        mt->subtype = MEDIASUBTYPE_MPEG1Payload;
        mt->bTemporalCompression = TRUE;
        mt->lSampleSize = 1;
        mt->formattype = FORMAT_MPEGVideo;
        mt->cbFormat = fmt_size;
        mt->pbFormat = (BYTE *)mv;
        return true;
    }

    {
        bool is_565 = IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_RGB565)
                || IsEqualGUID(&mfv->guidFormat, &MEDIASUBTYPE_RGB565);
        DWORD base_size = is_565 ? offsetof(VIDEOINFO, dwBitMasks[3]) : sizeof(VIDEOINFOHEADER);
        DWORD fmt_size = base_size + (is_565 ? 0 : extra);
        VIDEOINFO *vi;

        if (!(vi = CoTaskMemAlloc(fmt_size)))
            return false;
        memset(vi, 0, fmt_size);

        vi->AvgTimePerFrame = avg_time;
        vi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER) + (is_565 ? 0 : extra);
        vi->bmiHeader.biWidth = width;
        vi->bmiHeader.biHeight = height;
        vi->bmiHeader.biPlanes = 1;

        if (IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_RGB32) || IsEqualGUID(&mfv->guidFormat, &MEDIASUBTYPE_RGB32))
        {
            mt->subtype = MEDIASUBTYPE_RGB32;
            vi->bmiHeader.biBitCount = 32;
            vi->bmiHeader.biCompression = BI_RGB;
            vi->bmiHeader.biSizeImage = width * height * 4;
        }
        else if (IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_ARGB32) || IsEqualGUID(&mfv->guidFormat, &MEDIASUBTYPE_ARGB32))
        {
            mt->subtype = MEDIASUBTYPE_ARGB32;
            vi->bmiHeader.biBitCount = 32;
            vi->bmiHeader.biCompression = BI_RGB;
            vi->bmiHeader.biSizeImage = width * height * 4;
        }
        else if (IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_RGB24) || IsEqualGUID(&mfv->guidFormat, &MEDIASUBTYPE_RGB24))
        {
            mt->subtype = MEDIASUBTYPE_RGB24;
            vi->bmiHeader.biBitCount = 24;
            vi->bmiHeader.biCompression = BI_RGB;
            vi->bmiHeader.biSizeImage = ALIGN(width * 3, 4) * height;
        }
        else if (is_565)
        {
            mt->subtype = MEDIASUBTYPE_RGB565;
            vi->bmiHeader.biBitCount = 16;
            vi->bmiHeader.biCompression = BI_BITFIELDS;
            vi->bmiHeader.biSizeImage = ALIGN(width * 2, 4) * height;
            vi->dwBitMasks[iRED]   = 0xf800;
            vi->dwBitMasks[iGREEN] = 0x07e0;
            vi->dwBitMasks[iBLUE]  = 0x001f;
        }
        else if (IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_RGB555) || IsEqualGUID(&mfv->guidFormat, &MEDIASUBTYPE_RGB555))
        {
            mt->subtype = MEDIASUBTYPE_RGB555;
            vi->bmiHeader.biBitCount = 16;
            vi->bmiHeader.biCompression = BI_RGB;
            vi->bmiHeader.biSizeImage = ALIGN(width * 2, 4) * height;
        }
        else if (IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_I420) || IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_YV12))
        {
            mt->subtype = mfv->guidFormat;
            vi->bmiHeader.biBitCount = 12;
            vi->bmiHeader.biCompression = mfv->guidFormat.Data1;
            vi->bmiHeader.biSizeImage = ALIGN(width, 4) * ALIGN(height, 2) * 3 / 2;
        }
        else if (IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_YUY2) || IsEqualGUID(&mfv->guidFormat, &MFVideoFormat_UYVY))
        {
            mt->subtype = mfv->guidFormat;
            vi->bmiHeader.biBitCount = 16;
            vi->bmiHeader.biCompression = mfv->guidFormat.Data1;
            vi->bmiHeader.biSizeImage = ALIGN(width * 2, 4) * height;
        }
        else
        {
            mt->subtype = mfv->guidFormat;
            vi->bmiHeader.biBitCount = 24;
            vi->bmiHeader.biCompression = mfv->guidFormat.Data1;
            vi->bmiHeader.biSizeImage = width * height * 3;
        }

        if (extra && !is_565)
            memcpy((BYTE *)vi + sizeof(VIDEOINFOHEADER), mfv + 1, extra);

        mt->bTemporalCompression = TRUE;
        mt->lSampleSize = 1;
        mt->formattype = FORMAT_VideoInfo;
        mt->cbFormat = fmt_size;
        mt->pbFormat = (BYTE *)vi;
        return true;
    }
}

/* ======================== Source Pin: IMediaSeeking & IQualityControl ======================== */

static HRESULT WINAPI parser_seeking_QueryInterface(IMediaSeeking *iface, REFIID iid, void **out)
{
    struct parser_source *pin = impl_source_from_IMediaSeeking(iface);
    return IPin_QueryInterface(&pin->pin.pin.IPin_iface, iid, out);
}

static ULONG WINAPI parser_seeking_AddRef(IMediaSeeking *iface)
{
    struct parser_source *pin = impl_source_from_IMediaSeeking(iface);
    return IPin_AddRef(&pin->pin.pin.IPin_iface);
}

static ULONG WINAPI parser_seeking_Release(IMediaSeeking *iface)
{
    struct parser_source *pin = impl_source_from_IMediaSeeking(iface);
    return IPin_Release(&pin->pin.pin.IPin_iface);
}

static HRESULT WINAPI parser_change_current(IMediaSeeking *iface)
{
    return S_OK;
}

static HRESULT WINAPI parser_change_stop(IMediaSeeking *iface)
{
    return S_OK;
}

static HRESULT WINAPI parser_change_rate(IMediaSeeking *iface)
{
    return S_OK;
}

static HRESULT WINAPI parser_seeking_SetPositions(IMediaSeeking *iface,
        LONGLONG *current, DWORD current_flags, LONGLONG *stop, DWORD stop_flags)
{
    struct parser_source *pin = impl_source_from_IMediaSeeking(iface);
    struct parser *filter = impl_from_strmbase_filter(pin->pin.pin.filter);
    unsigned int i;

    TRACE("pin %p, current %p (%#lx), stop %p (%#lx).\n", pin, current, current_flags, stop, stop_flags);

    EnterCriticalSection(&filter->filter.filter_cs);

    if (!filter->streaming)
    {
        SourceSeekingImpl_SetPositions(iface, current, current_flags, stop, stop_flags);
        LeaveCriticalSection(&filter->filter.filter_cs);
        return S_OK;
    }

    if (!(current_flags & AM_SEEKING_NoFlush))
    {
        for (i = 0; i < filter->source_count; ++i)
        {
            if (filter->sources[i]->pin.pin.peer)
            {
                IPin_BeginFlush(filter->sources[i]->pin.pin.peer);
                if (filter->sources[i]->pin.pAllocator)
                    IMemAllocator_Decommit(filter->sources[i]->pin.pAllocator);
            }
        }
        if (filter->reader)
            IAsyncReader_BeginFlush(filter->reader);
    }

    EnterCriticalSection(&filter->streaming_cs);
    filter->flushing = true;
    WakeAllConditionVariable(&filter->flushing_cv);
    LeaveCriticalSection(&filter->streaming_cs);

    EnterCriticalSection(&filter->demux_cs);

    SourceSeekingImpl_SetPositions(iface, current, current_flags, stop, stop_flags);
    for (i = 0; i < filter->source_count; ++i)
    {
        filter->sources[i]->seek.llCurrent = pin->seek.llCurrent;
        filter->sources[i]->seek.llStop = pin->seek.llStop;
        filter->sources[i]->need_segment = true;
        filter->sources[i]->discontinuity = true;
    }

    if (filter->demuxer.handle)
        winedmo_demuxer_seek(filter->demuxer, pin->seek.llCurrent);

    if (!(current_flags & AM_SEEKING_NoFlush))
    {
        for (i = 0; i < filter->source_count; ++i)
        {
            if (filter->sources[i]->pin.pin.peer)
            {
                IPin_EndFlush(filter->sources[i]->pin.pin.peer);
                if (filter->sources[i]->pin.pAllocator)
                    IMemAllocator_Commit(filter->sources[i]->pin.pAllocator);
            }
        }
        if (filter->reader)
            IAsyncReader_EndFlush(filter->reader);
    }

    /* Clear eos/flushing under demux_cs -> streaming_cs so parser_stream_thread
     * cannot overwrite eos = true after a seek has already reset it. */
    EnterCriticalSection(&filter->streaming_cs);
    filter->eos = false;
    filter->flushing = false;
    WakeAllConditionVariable(&filter->flushing_cv);
    LeaveCriticalSection(&filter->streaming_cs);

    LeaveCriticalSection(&filter->demux_cs);
    LeaveCriticalSection(&filter->filter.filter_cs);

    return S_OK;
}

static const IMediaSeekingVtbl parser_seeking_vtbl =
{
    parser_seeking_QueryInterface,
    parser_seeking_AddRef,
    parser_seeking_Release,
    SourceSeekingImpl_GetCapabilities,
    SourceSeekingImpl_CheckCapabilities,
    SourceSeekingImpl_IsFormatSupported,
    SourceSeekingImpl_QueryPreferredFormat,
    SourceSeekingImpl_GetTimeFormat,
    SourceSeekingImpl_IsUsingTimeFormat,
    SourceSeekingImpl_SetTimeFormat,
    SourceSeekingImpl_GetDuration,
    SourceSeekingImpl_GetStopPosition,
    SourceSeekingImpl_GetCurrentPosition,
    SourceSeekingImpl_ConvertTimeFormat,
    parser_seeking_SetPositions,
    SourceSeekingImpl_GetPositions,
    SourceSeekingImpl_GetAvailable,
    SourceSeekingImpl_SetRate,
    SourceSeekingImpl_GetRate,
    SourceSeekingImpl_GetPreroll,
};

static HRESULT WINAPI parser_qc_QueryInterface(IQualityControl *iface, REFIID iid, void **out)
{
    struct parser_source *pin = impl_source_from_IQualityControl(iface);
    return IPin_QueryInterface(&pin->pin.pin.IPin_iface, iid, out);
}

static ULONG WINAPI parser_qc_AddRef(IQualityControl *iface)
{
    struct parser_source *pin = impl_source_from_IQualityControl(iface);
    return IPin_AddRef(&pin->pin.pin.IPin_iface);
}

static ULONG WINAPI parser_qc_Release(IQualityControl *iface)
{
    struct parser_source *pin = impl_source_from_IQualityControl(iface);
    return IPin_Release(&pin->pin.pin.IPin_iface);
}

static HRESULT WINAPI parser_qc_Notify(IQualityControl *iface, IBaseFilter *sender, Quality q)
{
    return S_OK;
}

static HRESULT WINAPI parser_qc_SetSink(IQualityControl *iface, IQualityControl *sink)
{
    return S_OK;
}

static const IQualityControlVtbl parser_qc_vtbl =
{
    parser_qc_QueryInterface,
    parser_qc_AddRef,
    parser_qc_Release,
    parser_qc_Notify,
    parser_qc_SetSink,
};

/* ======================== Source Pin Ops ======================== */

static HRESULT parser_source_query_interface(struct strmbase_pin *iface, REFIID iid, void **out)
{
    struct parser_source *pin = impl_source_from_IPin(&iface->IPin_iface);

    if (IsEqualGUID(iid, &IID_IMediaSeeking))
        *out = &pin->seek.IMediaSeeking_iface;
    else if (IsEqualGUID(iid, &IID_IQualityControl))
        *out = &pin->IQualityControl_iface;
    else
        return E_NOINTERFACE;

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static HRESULT parser_source_query_accept(struct strmbase_pin *iface, const AM_MEDIA_TYPE *mt)
{
    struct parser_source *pin = impl_source_from_IPin(&iface->IPin_iface);
    return compare_media_types(mt, &pin->mt) ? S_OK : S_FALSE;
}

static HRESULT parser_source_get_media_type(struct strmbase_pin *iface, unsigned int index, AM_MEDIA_TYPE *mt)
{
    struct parser_source *pin = impl_source_from_IPin(&iface->IPin_iface);
    if (index > 0)
        return VFW_S_NO_MORE_ITEMS;
    return CopyMediaType(mt, &pin->mt);
}

static HRESULT WINAPI parser_source_decide_buffer_size(struct strmbase_source *iface,
        IMemAllocator *allocator, ALLOCATOR_PROPERTIES *props)
{
    struct parser_source *pin = impl_source_from_IPin(&iface->pin.IPin_iface);
    unsigned int buffer_count = 4;
    unsigned int buffer_size = 65536;
    ALLOCATOR_PROPERTIES ret_props;

    if (IsEqualGUID(&pin->pin.pin.mt.formattype, &FORMAT_VideoInfo) && pin->pin.pin.mt.cbFormat >= sizeof(VIDEOINFOHEADER))
    {
        const VIDEOINFOHEADER *format = (const VIDEOINFOHEADER *)pin->pin.pin.mt.pbFormat;
        if (format->bmiHeader.biSizeImage > buffer_size)
            buffer_size = format->bmiHeader.biSizeImage;
    }
    else if (IsEqualGUID(&pin->pin.pin.mt.formattype, &FORMAT_MPEGVideo) && pin->pin.pin.mt.cbFormat >= sizeof(MPEG1VIDEOINFO))
    {
        const MPEG1VIDEOINFO *format = (const MPEG1VIDEOINFO *)pin->pin.pin.mt.pbFormat;
        if (format->hdr.bmiHeader.biSizeImage > buffer_size)
            buffer_size = format->hdr.bmiHeader.biSizeImage;
        buffer_count = 8;
    }
    else if (IsEqualGUID(&pin->pin.pin.mt.formattype, &FORMAT_WaveFormatEx) && pin->pin.pin.mt.cbFormat >= sizeof(WAVEFORMATEX)
            && (IsEqualGUID(&pin->pin.pin.mt.subtype, &MEDIASUBTYPE_PCM)
            || IsEqualGUID(&pin->pin.pin.mt.subtype, &MEDIASUBTYPE_IEEE_FLOAT)))
    {
        const WAVEFORMATEX *format = (const WAVEFORMATEX *)pin->pin.pin.mt.pbFormat;
        if (format->nAvgBytesPerSec > buffer_size)
            buffer_size = format->nAvgBytesPerSec;
    }

    props->cBuffers = max(props->cBuffers, (LONG)buffer_count);
    props->cbBuffer = max(props->cbBuffer, (LONG)buffer_size);
    props->cbAlign = max(props->cbAlign, 1);
    return IMemAllocator_SetProperties(allocator, props, &ret_props);
}

static const struct strmbase_source_ops source_ops =
{
    .base.pin_query_interface = parser_source_query_interface,
    .base.pin_query_accept = parser_source_query_accept,
    .base.pin_get_media_type = parser_source_get_media_type,
    .pfnAttemptConnection = BaseOutputPinImpl_AttemptConnection,
    .pfnDecideAllocator = BaseOutputPinImpl_DecideAllocator,
    .pfnDecideBufferSize = parser_source_decide_buffer_size,
};

static struct parser_source *parser_create_pin(struct parser *filter, unsigned int stream_index,
        const AM_MEDIA_TYPE *mt, const WCHAR *name)
{
    struct parser_source *pin, **new_array;

    if (!(new_array = realloc(filter->sources, (filter->source_count + 1) * sizeof(*filter->sources))))
        return NULL;
    filter->sources = new_array;

    if (!(pin = calloc(1, sizeof(*pin))))
        return NULL;

    if (FAILED(CopyMediaType(&pin->mt, mt)))
    {
        free(pin);
        return NULL;
    }

    pin->stream_index = stream_index;
    strmbase_source_init(&pin->pin, &filter->filter, name, &source_ops);
    pin->IQualityControl_iface.lpVtbl = &parser_qc_vtbl;
    strmbase_seeking_init(&pin->seek, &parser_seeking_vtbl, parser_change_stop,
            parser_change_current, parser_change_rate);
    if (filter->duration > 0)
    {
        pin->seek.llDuration = filter->duration;
        pin->seek.llStop = filter->duration;
    }
    BaseFilterImpl_IncrementPinVersion(&filter->filter);

    filter->sources[filter->source_count++] = pin;
    return pin;
}

static void parser_remove_output_pins(struct parser *filter)
{
    unsigned int i;

    for (i = 0; i < filter->source_count; ++i)
    {
        struct parser_source *pin = filter->sources[i];
        if (!pin)
            continue;
        if (pin->pin.pin.peer)
        {
            if (pin->pin.pAllocator)
                IMemAllocator_Decommit(pin->pin.pAllocator);
            IPin_Disconnect(pin->pin.pin.peer);
            IPin_Disconnect(&pin->pin.pin.IPin_iface);
        }
        FreeMediaType(&pin->mt);
        strmbase_seeking_cleanup(&pin->seek);
        strmbase_source_cleanup(&pin->pin);
        free(pin);
    }

    free(filter->sources);
    filter->sources = NULL;
    filter->source_count = 0;
    BaseFilterImpl_IncrementPinVersion(&filter->filter);
}

/* ======================== Streaming Thread ======================== */

static HRESULT parser_deliver_packet(struct parser_source *pin, const BYTE *data, DWORD len,
        const DMO_OUTPUT_DATA_BUFFER *dmo_buf)
{
    DWORD offset = 0;
    HRESULT hr = S_OK;

    if (pin->need_segment)
    {
        IPin_NewSegment(pin->pin.pin.peer, pin->seek.llCurrent, pin->seek.llStop, pin->seek.dRate);
        pin->need_segment = false;
        pin->discontinuity = true;
    }

    while (offset < len)
    {
        IMediaSample *sample;
        BYTE *dst;
        LONG cap, chunk;

        if (FAILED(hr = IMemAllocator_GetBuffer(pin->pin.pAllocator, &sample, NULL, NULL, 0)))
            return hr;

        if (FAILED(hr = IMediaSample_GetPointer(sample, &dst)))
        {
            IMediaSample_Release(sample);
            return hr;
        }
        cap = IMediaSample_GetSize(sample);
        chunk = (LONG)min((DWORD)cap, len - offset);
        memcpy(dst, data + offset, chunk);

        IMediaSample_SetActualDataLength(sample, chunk);
        IMediaSample_SetSyncPoint(sample, (!offset && (dmo_buf->dwStatus & DMO_OUTPUT_DATA_BUFFERF_SYNCPOINT)) ? TRUE : FALSE);
        IMediaSample_SetPreroll(sample, FALSE);
        IMediaSample_SetDiscontinuity(sample, pin->discontinuity ? TRUE : FALSE);
        pin->discontinuity = false;

        if (!offset && (dmo_buf->dwStatus & DMO_OUTPUT_DATA_BUFFERF_TIME))
        {
            REFERENCE_TIME start = dmo_buf->rtTimestamp >= 0 ? dmo_buf->rtTimestamp : 0;
            REFERENCE_TIME end = start;
            if (dmo_buf->dwStatus & DMO_OUTPUT_DATA_BUFFERF_TIMELENGTH && dmo_buf->rtTimelength > 0)
                end = start + dmo_buf->rtTimelength;
            IMediaSample_SetTime(sample, &start, &end);
        }
        else
        {
            IMediaSample_SetTime(sample, NULL, NULL);
        }

        hr = IMemInputPin_Receive(pin->pin.pMemInputPin, sample);
        IMediaSample_Release(sample);
        if (FAILED(hr) || hr == S_FALSE)
            return hr;

        offset += (DWORD)chunk;
    }

    return S_OK;
}

static DWORD WINAPI parser_stream_thread(void *arg)
{
    struct parser *filter = arg;
    struct demux_buffer buf = {0};
    DMO_OUTPUT_DATA_BUFFER dmo_buf;
    unsigned int i;

    buf.IMediaBuffer_iface.lpVtbl = &demux_buffer_vtbl;
    buf.capacity = 65536;
    buf.data = malloc(buf.capacity);
    if (!buf.data)
        return 0;

    for (;;)
    {
        UINT stream_idx = 0, needed = 0;
        NTSTATUS status;
        struct parser_source *target = NULL;

        EnterCriticalSection(&filter->streaming_cs);
        while (filter->streaming && (filter->flushing || filter->eos))
            SleepConditionVariableCS(&filter->flushing_cv, &filter->streaming_cs, INFINITE);
        if (!filter->streaming)
        {
            LeaveCriticalSection(&filter->streaming_cs);
            break;
        }
        LeaveCriticalSection(&filter->streaming_cs);

        EnterCriticalSection(&filter->demux_cs);
        if (!filter->demuxer.handle)
        {
            LeaveCriticalSection(&filter->demux_cs);
            break;
        }

        memset(&dmo_buf, 0, sizeof(dmo_buf));
        dmo_buf.pBuffer = &buf.IMediaBuffer_iface;
        buf.length = 0;

        status = winedmo_demuxer_read(filter->demuxer, &stream_idx, &dmo_buf, &needed);
        if (status == STATUS_BUFFER_TOO_SMALL && needed > buf.capacity)
        {
            BYTE *new_data = realloc(buf.data, needed);
            if (!new_data)
            {
                LeaveCriticalSection(&filter->demux_cs);
                break;
            }
            buf.data = new_data;
            buf.capacity = needed;
            memset(&dmo_buf, 0, sizeof(dmo_buf));
            dmo_buf.pBuffer = &buf.IMediaBuffer_iface;
            buf.length = 0;
            status = winedmo_demuxer_read(filter->demuxer, &stream_idx, &dmo_buf, &needed);
        }

        if (status == STATUS_END_OF_FILE)
        {
            bool send_eos;

            /* Consistent lock order: demux_cs -> streaming_cs. Skip EOS if a
             * concurrent seek/stop already set flushing or cleared streaming. */
            EnterCriticalSection(&filter->streaming_cs);
            send_eos = filter->streaming && !filter->flushing;
            if (send_eos)
                filter->eos = true;
            LeaveCriticalSection(&filter->streaming_cs);

            if (send_eos)
            {
                for (i = 0; i < filter->source_count; ++i)
                {
                    if (filter->sources[i]->pin.pin.peer)
                        IPin_EndOfStream(filter->sources[i]->pin.pin.peer);
                }
            }
            LeaveCriticalSection(&filter->demux_cs);
            continue;
        }

        if (status != STATUS_SUCCESS)
        {
            WARN("winedmo_demuxer_read failed, status %#lx.\n", status);
            LeaveCriticalSection(&filter->demux_cs);
            break;
        }

        for (i = 0; i < filter->source_count; ++i)
        {
            if (filter->sources[i]->stream_index == stream_idx)
            {
                target = filter->sources[i];
                break;
            }
        }

        if (target && target->pin.pin.peer && target->pin.pMemInputPin && buf.length > 0)
            parser_deliver_packet(target, buf.data, buf.length, &dmo_buf);

        LeaveCriticalSection(&filter->demux_cs);
    }

    free(buf.data);
    return 0;
}

/* ======================== Sink Pin Connection & Demuxer Init ======================== */

static HRESULT parser_sink_connect(struct strmbase_sink *iface, IPin *peer, const AM_MEDIA_TYPE *pmt)
{
    struct parser *filter = impl_from_strmbase_sink(iface);
    LONGLONG total = 0, avail = 0;
    WCHAR mime_type[256] = {0};
    NTSTATUS status;
    UINT i;
    HRESULT hr;

    TRACE("filter %p, peer %p, pmt %p.\n", filter, peer, pmt);

    if (FAILED(hr = IPin_QueryInterface(peer, &IID_IAsyncReader, (void **)&filter->reader)))
    {
        WARN("Peer does not support IAsyncReader, hr %#lx.\n", hr);
        return hr;
    }

    if (FAILED(hr = IAsyncReader_Length(filter->reader, &total, &avail)))
    {
        IAsyncReader_Release(filter->reader);
        filter->reader = NULL;
        return hr;
    }

    filter->reader_stream.stream.p_seek = async_stream_seek;
    filter->reader_stream.stream.p_read = async_stream_read;
    filter->reader_stream.reader = filter->reader;
    filter->reader_stream.pos = 0;
    filter->reader_stream.size = (UINT64)total;

    status = winedmo_demuxer_create(NULL, &filter->reader_stream.stream, (UINT64)total,
            &filter->duration, &filter->stream_count, mime_type, &filter->demuxer);
    if (status != STATUS_SUCCESS)
    {
        WARN("winedmo_demuxer_create failed, status %#lx.\n", status);
        IAsyncReader_Release(filter->reader);
        filter->reader = NULL;
        return VFW_E_CANNOT_CONNECT;
    }

    for (i = 0; i < filter->stream_count; ++i)
    {
        GUID major = {0};
        union winedmo_format *fmt = NULL;
        AM_MEDIA_TYPE mt;
        WCHAR pin_name[32];
        bool ok = false;

        status = winedmo_demuxer_stream_type(filter->demuxer, i, &major, &fmt);
        if (status != STATUS_SUCCESS || !fmt)
            continue;

        if (IsEqualGUID(&major, &MFMediaType_Audio))
            ok = amt_from_winedmo_audio(&mt, &fmt->audio);
        else if (IsEqualGUID(&major, &MFMediaType_Video))
            ok = amt_from_winedmo_video(&mt, &fmt->video);

        free(fmt);
        if (!ok)
            continue;

        if (filter->kind == PARSER_WAVE)
        {
            wcscpy(pin_name, L"output");
        }
        else if (filter->kind == PARSER_MPEG1)
        {
            wcscpy(pin_name, IsEqualGUID(&major, &MFMediaType_Video) ? L"Video" : L"Audio");
        }
        else
        {
            swprintf(pin_name, ARRAY_SIZE(pin_name), L"Stream %02u", i);
        }

        if (!parser_create_pin(filter, i, &mt, pin_name))
        {
            FreeMediaType(&mt);
            goto failed;
        }
        FreeMediaType(&mt);

        if (filter->kind == PARSER_WAVE)
            break;
    }

    if (!filter->source_count)
        goto failed;

    filter->sink_connected = true;
    return S_OK;

failed:
    parser_remove_output_pins(filter);
    winedmo_demuxer_destroy(&filter->demuxer);
    IAsyncReader_Release(filter->reader);
    filter->reader = NULL;
    return VFW_E_CANNOT_CONNECT;
}

static void parser_sink_disconnect(struct strmbase_sink *iface)
{
    struct parser *filter = impl_from_strmbase_sink(iface);

    parser_remove_output_pins(filter);
    EnterCriticalSection(&filter->demux_cs);
    winedmo_demuxer_destroy(&filter->demuxer);
    LeaveCriticalSection(&filter->demux_cs);
    if (filter->reader)
    {
        IAsyncReader_Release(filter->reader);
        filter->reader = NULL;
    }
    filter->reader_stream.reader = NULL;
    filter->sink_connected = false;
}

/* ======================== Filter Ops ======================== */

static struct strmbase_pin *parser_get_pin(struct strmbase_filter *iface, unsigned int index)
{
    struct parser *filter = impl_from_strmbase_filter(iface);

    if (filter->enum_sink_first)
    {
        if (index == 0)
            return &filter->sink.pin;
        if (index <= filter->source_count)
            return &filter->sources[index - 1]->pin.pin;
    }
    else
    {
        if (index < filter->source_count)
            return &filter->sources[index]->pin.pin;
        if (index == filter->source_count)
            return &filter->sink.pin;
    }
    return NULL;
}

static void parser_destroy(struct strmbase_filter *iface)
{
    struct parser *filter = impl_from_strmbase_filter(iface);

    if (filter->sink.pin.peer)
    {
        IPin_Disconnect(filter->sink.pin.peer);
        IPin_Disconnect(&filter->sink.pin.IPin_iface);
    }

    parser_remove_output_pins(filter);
    winedmo_demuxer_destroy(&filter->demuxer);
    if (filter->reader)
    {
        IAsyncReader_Release(filter->reader);
        filter->reader = NULL;
    }

    filter->streaming_cs.DebugInfo->Spare[0] = 0;
    DeleteCriticalSection(&filter->streaming_cs);
    filter->demux_cs.DebugInfo->Spare[0] = 0;
    DeleteCriticalSection(&filter->demux_cs);

    strmbase_sink_cleanup(&filter->sink);
    strmbase_filter_cleanup(&filter->filter);
    free(filter);
}

static HRESULT parser_init_stream(struct strmbase_filter *iface)
{
    struct parser *filter = impl_from_strmbase_filter(iface);
    unsigned int i;
    HRESULT hr;

    if (!filter->sink_connected || !filter->demuxer.handle)
        return S_OK;

    for (i = 0; i < filter->source_count; ++i)
    {
        struct parser_source *pin = filter->sources[i];
        pin->need_segment = true;
        pin->discontinuity = true;
        if (pin->pin.pin.peer && pin->pin.pAllocator)
        {
            if (FAILED(hr = IMemAllocator_Commit(pin->pin.pAllocator)))
                ERR("Failed to commit allocator for pin %u, hr %#lx.\n", i, hr);
        }
    }

    EnterCriticalSection(&filter->demux_cs);
    if (filter->source_count)
        winedmo_demuxer_seek(filter->demuxer, filter->sources[0]->seek.llCurrent);
    LeaveCriticalSection(&filter->demux_cs);

    EnterCriticalSection(&filter->streaming_cs);
    filter->streaming = true;
    filter->flushing = false;
    filter->eos = false;
    LeaveCriticalSection(&filter->streaming_cs);

    filter->stream_thread = CreateThread(NULL, 0, parser_stream_thread, filter, 0, NULL);
    if (!filter->stream_thread)
    {
        filter->streaming = false;
        return E_FAIL;
    }

    return S_OK;
}

static HRESULT parser_cleanup_stream(struct strmbase_filter *iface)
{
    struct parser *filter = impl_from_strmbase_filter(iface);
    unsigned int i;

    if (!filter->streaming)
        return S_OK;

    for (i = 0; i < filter->source_count; ++i)
    {
        if (filter->sources[i]->pin.pin.peer)
        {
            IPin_BeginFlush(filter->sources[i]->pin.pin.peer);
            /* Decommit BEFORE joining stream_thread so a blocked GetBuffer() wakes up. */
            if (filter->sources[i]->pin.pAllocator)
                IMemAllocator_Decommit(filter->sources[i]->pin.pAllocator);
        }
    }
    if (filter->reader)
        IAsyncReader_BeginFlush(filter->reader);

    EnterCriticalSection(&filter->streaming_cs);
    filter->streaming = false;
    filter->flushing = false;
    WakeAllConditionVariable(&filter->flushing_cv);
    LeaveCriticalSection(&filter->streaming_cs);

    if (filter->stream_thread)
    {
        WaitForSingleObject(filter->stream_thread, INFINITE);
        CloseHandle(filter->stream_thread);
        filter->stream_thread = NULL;
    }

    for (i = 0; i < filter->source_count; ++i)
    {
        if (filter->sources[i]->pin.pin.peer)
            IPin_EndFlush(filter->sources[i]->pin.pin.peer);
    }
    if (filter->reader)
        IAsyncReader_EndFlush(filter->reader);

    return S_OK;
}

static const struct strmbase_filter_ops parser_filter_ops =
{
    .filter_get_pin = parser_get_pin,
    .filter_destroy = parser_destroy,
    .filter_init_stream = parser_init_stream,
    .filter_cleanup_stream = parser_cleanup_stream,
};

/* ======================== IAMStreamSelect (MPEG-1 Splitter) ======================== */

static HRESULT WINAPI stream_select_QueryInterface(IAMStreamSelect *iface, REFIID iid, void **out)
{
    struct parser *filter = impl_from_IAMStreamSelect(iface);
    return IUnknown_QueryInterface(filter->filter.outer_unk, iid, out);
}

static ULONG WINAPI stream_select_AddRef(IAMStreamSelect *iface)
{
    struct parser *filter = impl_from_IAMStreamSelect(iface);
    return IUnknown_AddRef(filter->filter.outer_unk);
}

static ULONG WINAPI stream_select_Release(IAMStreamSelect *iface)
{
    struct parser *filter = impl_from_IAMStreamSelect(iface);
    return IUnknown_Release(filter->filter.outer_unk);
}

static HRESULT WINAPI stream_select_Count(IAMStreamSelect *iface, DWORD *count)
{
    struct parser *filter = impl_from_IAMStreamSelect(iface);
    if (!count)
        return E_POINTER;
    EnterCriticalSection(&filter->filter.filter_cs);
    *count = filter->source_count;
    LeaveCriticalSection(&filter->filter.filter_cs);
    return S_OK;
}

static HRESULT WINAPI stream_select_Info(IAMStreamSelect *iface, LONG index, AM_MEDIA_TYPE **mt,
        DWORD *flags, LCID *lcid, DWORD *group, WCHAR **name, IUnknown **object, IUnknown **unk)
{
    struct parser *filter = impl_from_IAMStreamSelect(iface);
    struct parser_source *pin;

    EnterCriticalSection(&filter->filter.filter_cs);
    if (index < 0 || (unsigned int)index >= filter->source_count)
    {
        LeaveCriticalSection(&filter->filter.filter_cs);
        return S_FALSE;
    }

    pin = filter->sources[index];

    if (mt)
        *mt = CreateMediaType(&pin->mt);
    if (flags)
        *flags = AMSTREAMSELECTINFO_ENABLED;
    if (lcid)
        *lcid = 0;
    if (group)
        *group = IsEqualGUID(&pin->mt.majortype, &MEDIATYPE_Video) ? 0 : 1;
    if (name)
    {
        size_t len = (wcslen(pin->pin.pin.name) + 1) * sizeof(WCHAR);
        if ((*name = CoTaskMemAlloc(len)))
            memcpy(*name, pin->pin.pin.name, len);
    }
    if (object)
    {
        *object = (IUnknown *)&pin->pin.pin.IPin_iface;
        IUnknown_AddRef(*object);
    }
    if (unk)
        *unk = NULL;

    LeaveCriticalSection(&filter->filter.filter_cs);
    return S_OK;
}

static HRESULT WINAPI stream_select_Enable(IAMStreamSelect *iface, LONG index, DWORD flags)
{
    struct parser *filter = impl_from_IAMStreamSelect(iface);
    HRESULT hr;

    EnterCriticalSection(&filter->filter.filter_cs);
    hr = (index < 0 || (unsigned int)index >= filter->source_count) ? E_INVALIDARG : S_OK;
    LeaveCriticalSection(&filter->filter.filter_cs);
    return hr;
}

static const IAMStreamSelectVtbl stream_select_vtbl =
{
    stream_select_QueryInterface,
    stream_select_AddRef,
    stream_select_Release,
    stream_select_Count,
    stream_select_Info,
    stream_select_Enable,
};

/* ======================== Parser Allocator ======================== */

static HRESULT parser_alloc(enum parser_kind kind, struct parser **out)
{
    struct parser *object;

    if (!(object = calloc(1, sizeof(*object))))
        return E_OUTOFMEMORY;

    object->kind = kind;
    InitializeCriticalSectionEx(&object->streaming_cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    object->streaming_cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": parser.streaming_cs");
    InitializeCriticalSectionEx(&object->demux_cs, 0, RTL_CRITICAL_SECTION_FLAG_FORCE_DEBUG_INFO);
    object->demux_cs.DebugInfo->Spare[0] = (DWORD_PTR)(__FILE__ ": parser.demux_cs");
    InitializeConditionVariable(&object->flushing_cv);

    *out = object;
    return S_OK;
}

/* ======================== WAVE Parser ======================== */

static HRESULT wave_parser_sink_query_accept(struct strmbase_pin *iface, const AM_MEDIA_TYPE *mt)
{
    if (!IsEqualGUID(&mt->majortype, &MEDIATYPE_Stream))
        return S_FALSE;
    if (IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_WAVE))
        return S_OK;
    if (IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_AU) || IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_AIFF))
        FIXME("AU and AIFF files are not yet supported.\n");
    return S_FALSE;
}

static const struct strmbase_sink_ops wave_parser_sink_ops =
{
    .base.pin_query_accept = wave_parser_sink_query_accept,
    .sink_connect = parser_sink_connect,
    .sink_disconnect = parser_sink_disconnect,
};

HRESULT wave_parser_create(IUnknown *outer, IUnknown **out)
{
    struct parser *object;
    HRESULT hr;

    if (FAILED(hr = parser_alloc(PARSER_WAVE, &object)))
        return hr;

    strmbase_filter_init(&object->filter, outer, &CLSID_WAVEParser, &parser_filter_ops);
    strmbase_sink_init(&object->sink, &object->filter, L"input pin", &wave_parser_sink_ops, NULL);

    TRACE("Created WAVE parser %p.\n", object);
    *out = &object->filter.IUnknown_inner;
    return S_OK;
}

/* ======================== AVI Splitter ======================== */

static HRESULT avi_splitter_sink_query_accept(struct strmbase_pin *iface, const AM_MEDIA_TYPE *mt)
{
    if (IsEqualGUID(&mt->majortype, &MEDIATYPE_Stream)
            && IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_Avi))
        return S_OK;
    return S_FALSE;
}

static const struct strmbase_sink_ops avi_splitter_sink_ops =
{
    .base.pin_query_accept = avi_splitter_sink_query_accept,
    .sink_connect = parser_sink_connect,
    .sink_disconnect = parser_sink_disconnect,
};

HRESULT avi_splitter_create(IUnknown *outer, IUnknown **out)
{
    struct parser *object;
    HRESULT hr;

    if (FAILED(hr = parser_alloc(PARSER_AVI, &object)))
        return hr;

    strmbase_filter_init(&object->filter, outer, &CLSID_AviSplitter, &parser_filter_ops);
    strmbase_sink_init(&object->sink, &object->filter, L"input pin", &avi_splitter_sink_ops, NULL);

    TRACE("Created AVI splitter %p.\n", object);
    *out = &object->filter.IUnknown_inner;
    return S_OK;
}

/* ======================== MPEG-1 Splitter ======================== */

static HRESULT mpeg_splitter_sink_query_accept(struct strmbase_pin *iface, const AM_MEDIA_TYPE *mt)
{
    if (!IsEqualGUID(&mt->majortype, &MEDIATYPE_Stream))
        return S_FALSE;
    if (IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_MPEG1Audio)
            || IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_MPEG1System)
            || IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_MPEG1Video)
            || IsEqualGUID(&mt->subtype, &MEDIASUBTYPE_MPEG1VideoCD))
        return S_OK;
    return S_FALSE;
}

static HRESULT mpeg_splitter_sink_get_media_type(struct strmbase_pin *pin,
        unsigned int index, AM_MEDIA_TYPE *mt)
{
    static const GUID *const subtypes[] =
    {
        &MEDIASUBTYPE_MPEG1System,
        &MEDIASUBTYPE_MPEG1VideoCD,
        &MEDIASUBTYPE_MPEG1Video,
        &MEDIASUBTYPE_MPEG1Audio,
    };

    if (index >= ARRAY_SIZE(subtypes))
        return S_FALSE;

    memset(mt, 0, sizeof(*mt));
    mt->majortype = MEDIATYPE_Stream;
    mt->subtype = *subtypes[index];
    mt->bFixedSizeSamples = TRUE;
    mt->bTemporalCompression = TRUE;
    mt->lSampleSize = 1;
    return S_OK;
}

static HRESULT mpeg_splitter_sink_connect(struct strmbase_sink *iface, IPin *peer, const AM_MEDIA_TYPE *pmt)
{
    struct parser *filter = impl_from_strmbase_sink(iface);
    HRESULT hr = parser_sink_connect(iface, peer, pmt);

    /* Seek the reader to the end. RE:D Cherish! depends on this. */
    if (SUCCEEDED(hr)
            && IsEqualGUID(&pmt->subtype, &MEDIASUBTYPE_MPEG1System)
            && IsEqualGUID(&pmt->majortype, &MEDIATYPE_Stream))
    {
        LONGLONG file_size = 0, unused = 0;
        IAsyncReader_Length(filter->reader, &file_size, &unused);
        IAsyncReader_SyncRead(filter->reader, file_size, 0, NULL);
    }

    return hr;
}

static const struct strmbase_sink_ops mpeg_splitter_sink_ops =
{
    .base.pin_query_accept = mpeg_splitter_sink_query_accept,
    .base.pin_get_media_type = mpeg_splitter_sink_get_media_type,
    .sink_connect = mpeg_splitter_sink_connect,
    .sink_disconnect = parser_sink_disconnect,
};

static HRESULT mpeg_splitter_query_interface(struct strmbase_filter *iface, REFIID iid, void **out)
{
    struct parser *filter = impl_from_strmbase_filter(iface);

    if (IsEqualGUID(iid, &IID_IAMStreamSelect))
    {
        *out = &filter->IAMStreamSelect_iface;
        IUnknown_AddRef((IUnknown *)*out);
        return S_OK;
    }

    return E_NOINTERFACE;
}

static const struct strmbase_filter_ops mpeg_splitter_filter_ops =
{
    .filter_query_interface = mpeg_splitter_query_interface,
    .filter_get_pin = parser_get_pin,
    .filter_destroy = parser_destroy,
    .filter_init_stream = parser_init_stream,
    .filter_cleanup_stream = parser_cleanup_stream,
};

HRESULT mpeg1_splitter_create(IUnknown *outer, IUnknown **out)
{
    struct parser *object;
    HRESULT hr;

    if (FAILED(hr = parser_alloc(PARSER_MPEG1, &object)))
        return hr;

    strmbase_filter_init(&object->filter, outer, &CLSID_MPEG1Splitter, &mpeg_splitter_filter_ops);
    strmbase_sink_init(&object->sink, &object->filter, L"Input", &mpeg_splitter_sink_ops, NULL);
    object->IAMStreamSelect_iface.lpVtbl = &stream_select_vtbl;
    object->enum_sink_first = true;

    TRACE("Created MPEG-1 splitter %p.\n", object);
    *out = &object->filter.IUnknown_inner;
    return S_OK;
}
