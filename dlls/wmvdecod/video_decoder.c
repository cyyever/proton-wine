/*
 * FFmpeg-backed Video Decoder MFT/DMO (H.264 for msmpeg2vdec, WMV/VC-1/VP9/AV1/Theora for wmvdecod).
 *
 * Copyright 2022 Rémi Bernon for CodeWeavers
 * Copyright 2023 Shaun Ren for CodeWeavers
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

#include <stdlib.h>
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "video_decoder.h"

#include "dmo.h"
#include "dvdmedia.h"
#include "mediaerr.h"
#include "mferror.h"
#include "mfobjects.h"
#include "mftransform.h"
#include "propsys.h"

#include "wine/debug.h"
#include "wine/winedmo.h"

#include "initguid.h"

#include "codecapi.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);
WINE_DECLARE_DEBUG_CHANNEL(winediag);

DEFINE_MEDIATYPE_GUID(MEDIASUBTYPE_VC1S, MAKEFOURCC('V','C','1','S'));
DEFINE_GUID(MEDIASUBTYPE_WMV_Unknown, 0x7ce12ca9,0xbfbf,0x43d9,0x9d,0x00,0x82,0xb8,0xed,0x54,0x31,0x6b);
DEFINE_MEDIATYPE_GUID(MFVideoFormat_theora, MAKEFOURCC('t','h','e','o'));

struct subtype_info
{
    const GUID *subtype;
    WORD bpp;
    DWORD compression;
};

static const struct subtype_info subtype_info_list[] =
{
    { &MFVideoFormat_NV12,   12, MAKEFOURCC('N', 'V', '1', '2') },
    { &MFVideoFormat_YV12,   12, MAKEFOURCC('Y', 'V', '1', '2') },
    { &MFVideoFormat_IYUV,   12, MAKEFOURCC('I', 'Y', 'U', 'V') },
    { &MFVideoFormat_I420,   12, MAKEFOURCC('I', '4', '2', '0') },
    { &MFVideoFormat_YUY2,   16, MAKEFOURCC('Y', 'U', 'Y', '2') },
    { &MFVideoFormat_UYVY,   16, MAKEFOURCC('U', 'Y', 'V', 'Y') },
    { &MFVideoFormat_YVYU,   16, MAKEFOURCC('Y', 'V', 'Y', 'U') },
    { &MFVideoFormat_NV11,   12, MAKEFOURCC('N', 'V', '1', '1') },
    { &MFVideoFormat_P010,   24, MAKEFOURCC('P', '0', '1', '0') },
    { &MFVideoFormat_RGB8,   8,  BI_RGB },
    { &MFVideoFormat_RGB555, 16, BI_RGB },
    { &MFVideoFormat_RGB565, 16, BI_BITFIELDS },
    { &MFVideoFormat_RGB24,  24, BI_RGB },
    { &MFVideoFormat_RGB32,  32, BI_RGB },
    { &MEDIASUBTYPE_RGB8,    8,  BI_RGB },
    { &MEDIASUBTYPE_RGB555,  16, BI_RGB },
    { &MEDIASUBTYPE_RGB565,  16, BI_BITFIELDS },
    { &MEDIASUBTYPE_RGB24,   24, BI_RGB },
    { &MEDIASUBTYPE_RGB32,   32, BI_RGB },
};

static const GUID *const h264_decoder_input_types[] =
{
    &MFVideoFormat_H264,
    &MFVideoFormat_H264_ES,
};

static const GUID *const h264_decoder_output_types[] =
{
    &MFVideoFormat_NV12,
    &MFVideoFormat_YV12,
    &MFVideoFormat_IYUV,
    &MFVideoFormat_I420,
    &MFVideoFormat_YUY2,
};

static const GUID *const wmv_decoder_input_types[] =
{
    &MEDIASUBTYPE_WMV1,
    &MEDIASUBTYPE_WMV2,
    &MEDIASUBTYPE_WMVA,
    &MEDIASUBTYPE_WMVP,
    &MEDIASUBTYPE_WVP2,
    &MEDIASUBTYPE_WMV_Unknown,
    &MEDIASUBTYPE_WVC1,
    &MEDIASUBTYPE_WMV3,
    &MEDIASUBTYPE_VC1S,
    &MFVideoFormat_theora,
    &MFVideoFormat_AV1,
    &MFVideoFormat_VP90,
};

static const GUID *const wmv_decoder_output_types[] =
{
    &MFVideoFormat_NV12,
    &MFVideoFormat_YV12,
    &MFVideoFormat_IYUV,
    &MFVideoFormat_I420,
    &MFVideoFormat_YUY2,
    &MFVideoFormat_UYVY,
    &MFVideoFormat_YVYU,
    &MFVideoFormat_NV11,
    &MFVideoFormat_RGB32,
    &MFVideoFormat_RGB24,
    &MFVideoFormat_RGB565,
    &MFVideoFormat_RGB555,
    &MFVideoFormat_RGB8,
};

struct video_decoder
{
    IUnknown IUnknown_inner;
    IMFTransform IMFTransform_iface;
    IMediaObject IMediaObject_iface;
    IPropertyBag IPropertyBag_iface;
    IPropertyStore IPropertyStore_iface;
    IUnknown *outer;
    LONG refcount;
    CRITICAL_SECTION cs;

    IMFAttributes *attributes;
    IMFAttributes *output_attributes;

    UINT input_type_count;
    const GUID *const *input_types;
    UINT output_type_count;
    const GUID *const *output_types;

    INT64 sample_time;
    IMFMediaType *input_type;
    MFT_INPUT_STREAM_INFO input_info;
    IMFMediaType *output_type;
    MFT_OUTPUT_STREAM_INFO output_info;
    IMFMediaType *stream_type;

    struct winedmo_decoder winedmo;
    BOOL align_16;
    BOOL edge_replicate;
    INT32 output_stride;

    IMFVideoSampleAllocatorEx *allocator;
    BOOL allocator_initialized;
    IMFTransform *copier;
    IMFMediaBuffer *temp_buffer;

    DMO_MEDIA_TYPE dmo_input_type;
    DMO_MEDIA_TYPE dmo_output_type;

    INT32 previous_stride;
};

static void free_dmo_media_type(DMO_MEDIA_TYPE *mt)
{
    if (!mt) return;
    if (mt->pbFormat)
    {
        CoTaskMemFree(mt->pbFormat);
        mt->pbFormat = NULL;
    }
    mt->cbFormat = 0;
    if (mt->pUnk)
    {
        IUnknown_Release(mt->pUnk);
        mt->pUnk = NULL;
    }
}

static HRESULT copy_dmo_media_type(DMO_MEDIA_TYPE *dst, const DMO_MEDIA_TYPE *src)
{
    *dst = *src;
    dst->pbFormat = NULL;
    if (src->cbFormat && src->pbFormat)
    {
        if (!(dst->pbFormat = CoTaskMemAlloc(src->cbFormat)))
        {
            dst->cbFormat = 0;
            dst->pUnk = NULL;
            return E_OUTOFMEMORY;
        }
        memcpy(dst->pbFormat, src->pbFormat, src->cbFormat);
    }
    if (dst->pUnk)
        IUnknown_AddRef(dst->pUnk);
    return S_OK;
}

static WORD get_subtype_bpp(const GUID *subtype)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(subtype_info_list); ++i)
    {
        if (IsEqualGUID(subtype, subtype_info_list[i].subtype))
            return subtype_info_list[i].bpp;
    }
    return 0;
}

static DWORD get_subtype_compression(const GUID *subtype)
{
    unsigned int i;

    for (i = 0; i < ARRAY_SIZE(subtype_info_list); ++i)
    {
        if (IsEqualGUID(subtype, subtype_info_list[i].subtype))
            return subtype_info_list[i].compression;
    }
    return 0;
}

static const GUID *get_dmo_subtype(const GUID *subtype)
{
    if (IsEqualGUID(subtype, &MFVideoFormat_RGB8))
        return &MEDIASUBTYPE_RGB8;
    if (IsEqualGUID(subtype, &MFVideoFormat_RGB555))
        return &MEDIASUBTYPE_RGB555;
    if (IsEqualGUID(subtype, &MFVideoFormat_RGB565))
        return &MEDIASUBTYPE_RGB565;
    if (IsEqualGUID(subtype, &MFVideoFormat_RGB24))
        return &MEDIASUBTYPE_RGB24;
    if (IsEqualGUID(subtype, &MFVideoFormat_RGB32))
        return &MEDIASUBTYPE_RGB32;
    return subtype;
}

static inline struct video_decoder *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct video_decoder, IUnknown_inner);
}

static HRESULT WINAPI unknown_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    struct video_decoder *decoder = impl_from_IUnknown(iface);

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown))
        *out = &decoder->IUnknown_inner;
    else if (IsEqualGUID(iid, &IID_IMFTransform))
        *out = &decoder->IMFTransform_iface;
    else if (IsEqualGUID(iid, &IID_IMediaObject) && decoder->IMediaObject_iface.lpVtbl)
        *out = &decoder->IMediaObject_iface;
    else if (IsEqualGUID(iid, &IID_IPropertyBag) && decoder->IPropertyBag_iface.lpVtbl)
        *out = &decoder->IPropertyBag_iface;
    else if (IsEqualGUID(iid, &IID_IPropertyStore) && decoder->IPropertyStore_iface.lpVtbl)
        *out = &decoder->IPropertyStore_iface;
    else
    {
        *out = NULL;
        WARN("%s not implemented, returning E_NOINTERFACE.\n", debugstr_guid(iid));
        return E_NOINTERFACE;
    }

    IUnknown_AddRef((IUnknown *)*out);
    return S_OK;
}

static ULONG WINAPI unknown_AddRef(IUnknown *iface)
{
    struct video_decoder *decoder = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedIncrement(&decoder->refcount);

    TRACE("iface %p increasing refcount to %lu.\n", decoder, refcount);
    return refcount;
}

static ULONG WINAPI unknown_Release(IUnknown *iface)
{
    struct video_decoder *decoder = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedDecrement(&decoder->refcount);

    TRACE("iface %p decreasing refcount to %lu.\n", decoder, refcount);

    if (!refcount)
    {
        if (decoder->copier)
            IMFTransform_Release(decoder->copier);
        if (decoder->allocator)
            IMFVideoSampleAllocatorEx_Release(decoder->allocator);
        if (decoder->temp_buffer)
            IMFMediaBuffer_Release(decoder->temp_buffer);
        winedmo_video_decoder_destroy(&decoder->winedmo);
        if (decoder->input_type)
            IMFMediaType_Release(decoder->input_type);
        if (decoder->output_type)
            IMFMediaType_Release(decoder->output_type);
        if (decoder->stream_type)
            IMFMediaType_Release(decoder->stream_type);
        if (decoder->output_attributes)
            IMFAttributes_Release(decoder->output_attributes);
        if (decoder->attributes)
            IMFAttributes_Release(decoder->attributes);
        free_dmo_media_type(&decoder->dmo_input_type);
        free_dmo_media_type(&decoder->dmo_output_type);
        DeleteCriticalSection(&decoder->cs);
        free(decoder);
    }

    return refcount;
}

static const IUnknownVtbl unknown_vtbl =
{
    unknown_QueryInterface,
    unknown_AddRef,
    unknown_Release,
};

static struct video_decoder *impl_from_IMFTransform(IMFTransform *iface)
{
    return CONTAINING_RECORD(iface, struct video_decoder, IMFTransform_iface);
}

static HRESULT set_previous_stride(struct video_decoder *decoder)
{
    INT32 requested_stride;
    LONG default_stride;
    UINT64 ratio;
    UINT32 width;
    GUID subtype;
    HRESULT hr;

    if (FAILED(hr = IMFMediaType_GetGUID(decoder->output_type, &MF_MT_SUBTYPE, &subtype)))
        return hr;

    if (FAILED(IMFMediaType_GetUINT64(decoder->output_type, &MF_MT_FRAME_SIZE, &ratio)))
        ratio = (UINT64)1920 << 32 | 1080;

    width = ratio >> 32;

    if (FAILED(hr = MFGetStrideForBitmapInfoHeader(subtype.Data1, width, &default_stride)))
        return hr;

    if (FAILED(IMFMediaType_GetUINT32(decoder->output_type, &MF_MT_DEFAULT_STRIDE, (UINT32 *)&requested_stride)))
        requested_stride = 0;

    if (default_stride > 0 || requested_stride < 0)
        decoder->previous_stride = -abs(default_stride);
    else
        decoder->previous_stride = abs(default_stride);

    return S_OK;
}

static HRESULT normalize_stride(struct video_decoder *decoder, IMFMediaType **ret)
{
    IMFMediaType *media_type = decoder->output_type;
    INT32 default_stride, requested_stride;
    DMO_MEDIA_TYPE amt;
    HRESULT hr;

    if (SUCCEEDED(hr = MFInitAMMediaTypeFromMFMediaType(media_type, FORMAT_VideoInfo, &amt)))
    {
        VIDEOINFOHEADER *vih = (VIDEOINFOHEADER *)amt.pbFormat;
        vih->bmiHeader.biHeight = abs(vih->bmiHeader.biHeight);
        hr = MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION, &amt, ret);
        free_dmo_media_type(&amt);

        if (SUCCEEDED(hr) && SUCCEEDED(hr = IMFMediaType_GetUINT32(*ret, &MF_MT_DEFAULT_STRIDE, (UINT32 *)&default_stride)))
        {
            if (FAILED(IMFMediaType_GetUINT32(media_type, &MF_MT_DEFAULT_STRIDE, (UINT32 *)&requested_stride)))
                requested_stride = 0;

            if (default_stride < 0 && (decoder->previous_stride > 0
                    || (!decoder->previous_stride && requested_stride >= 0)))
                hr = IMFMediaType_SetUINT32(*ret, &MF_MT_DEFAULT_STRIDE, abs(default_stride));
        }
    }

    return hr;
}

static HRESULT fill_video_format_from_mf(IMFMediaType *type, struct winedmo_video_format *fmt)
{
    UINT64 frame_size;
    UINT32 nominal_range = 0, yuv_matrix = 0;
    INT32 stride = 0;
    LONG default_stride = 0;
    HRESULT hr;

    memset(fmt, 0, sizeof(*fmt));

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &fmt->subtype)))
        return hr;
    if (FAILED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)))
        frame_size = ((UINT64)1920 << 32) | 1080;

    fmt->width = (UINT32)(frame_size >> 32);
    fmt->height = (UINT32)frame_size;

    if (SUCCEEDED(IMFMediaType_GetUINT32(type, &MF_MT_DEFAULT_STRIDE, (UINT32 *)&stride)) && stride)
        fmt->stride = stride;
    else if (SUCCEEDED(MFGetStrideForBitmapInfoHeader(fmt->subtype.Data1, fmt->width, &default_stride)))
        fmt->stride = default_stride;

    if (SUCCEEDED(IMFMediaType_GetUINT32(type, &MF_MT_VIDEO_NOMINAL_RANGE, &nominal_range))
            && nominal_range == MFNominalRange_Normal)
        fmt->color_range = 1;

    if (SUCCEEDED(IMFMediaType_GetUINT32(type, &MF_MT_YUV_MATRIX, &yuv_matrix)))
    {
        if (yuv_matrix == MFVideoTransferMatrix_BT601)
            fmt->color_space = 1;
        else if (yuv_matrix == MFVideoTransferMatrix_BT709)
            fmt->color_space = 2;
    }

    return S_OK;
}

static HRESULT try_create_winedmo_mf(struct video_decoder *decoder, IMFMediaType *output_type)
{
    struct winedmo_video_decoder_config cfg = {0};
    UINT64 in_frame_size;
    UINT32 low_latency = 0, extradata_size = 0;
    BYTE *extradata = NULL;
    NTSTATUS status;
    HRESULT hr;

    winedmo_video_decoder_destroy(&decoder->winedmo);

    if (FAILED(hr = IMFMediaType_GetGUID(decoder->input_type, &MF_MT_SUBTYPE, &cfg.subtype)))
        return hr;
    if (SUCCEEDED(IMFMediaType_GetUINT64(decoder->input_type, &MF_MT_FRAME_SIZE, &in_frame_size)))
    {
        cfg.width = (UINT32)(in_frame_size >> 32);
        cfg.height = (UINT32)in_frame_size;
    }
    if (FAILED(hr = fill_video_format_from_mf(output_type, &cfg.output)))
        return hr;

    if (!cfg.width || !cfg.height)
    {
        cfg.width = cfg.output.width;
        cfg.height = cfg.output.height;
    }

    if (SUCCEEDED(IMFAttributes_GetUINT32(decoder->attributes, &MF_LOW_LATENCY, &low_latency)) && low_latency)
        cfg.flags |= WINEDMO_VIDEO_DECODER_FLAG_LOW_LATENCY;

    {
        const char *sgi;
        if ((sgi = getenv("SteamGameId")) && (!strcmp(sgi, "2009100") || !strcmp(sgi, "2555360") || !strcmp(sgi, "1630110")))
            cfg.flags &= ~WINEDMO_VIDEO_DECODER_FLAG_LOW_LATENCY;
    }

    if (decoder->align_16)
        cfg.flags |= WINEDMO_VIDEO_DECODER_FLAG_ALIGN_16;
    if (decoder->edge_replicate)
        cfg.flags |= WINEDMO_VIDEO_DECODER_FLAG_EDGE_REPLICATE;

    if (SUCCEEDED(IMFMediaType_GetBlobSize(decoder->input_type, &MF_MT_USER_DATA, &extradata_size)) && extradata_size)
    {
        if (!(extradata = malloc(extradata_size)))
            return E_OUTOFMEMORY;
        if (FAILED(IMFMediaType_GetBlob(decoder->input_type, &MF_MT_USER_DATA, extradata, extradata_size, &extradata_size)))
        {
            free(extradata);
            extradata = NULL;
            extradata_size = 0;
        }
    }

    status = winedmo_video_decoder_create(&cfg, extradata, extradata_size, &decoder->winedmo);
    free(extradata);

    if (status)
    {
        WARN("winedmo_video_decoder_create failed, status %#lx.\n", status);
        return MF_E_INVALIDMEDIATYPE;
    }

    decoder->output_stride = cfg.output.stride;
    return S_OK;
}

static HRESULT create_output_media_type(struct video_decoder *decoder, const GUID *subtype,
        IMFMediaType *output_type, IMFMediaType **media_type)
{
    IMFMediaType *default_type = decoder->output_type, *stream_type = output_type ? output_type : decoder->stream_type;
    MFVideoArea default_aperture = {{0}}, aperture;
    IMFVideoMediaType *video_type;
    LONG default_stride, stride;
    UINT32 value, width, height;
    UINT64 ratio;
    HRESULT hr;

    if (FAILED(hr = MFCreateVideoMediaTypeFromSubtype(subtype, &video_type)))
        return hr;

    if (FAILED(IMFMediaType_GetUINT64(stream_type, &MF_MT_FRAME_SIZE, &ratio)))
        ratio = (UINT64)1920 << 32 | 1080;
    if (FAILED(hr = IMFVideoMediaType_SetUINT64(video_type, &MF_MT_FRAME_SIZE, ratio)))
        goto done;
    width = ratio >> 32;
    height = ratio;

    default_aperture.Area.cx = width;
    default_aperture.Area.cy = height;

    if (FAILED(IMFMediaType_GetUINT64(stream_type, &MF_MT_FRAME_RATE, &ratio)))
        ratio = (UINT64)30000 << 32 | 1001;
    if (FAILED(hr = IMFVideoMediaType_SetUINT64(video_type, &MF_MT_FRAME_RATE, ratio)))
        goto done;

    if (FAILED(IMFMediaType_GetUINT64(stream_type, &MF_MT_PIXEL_ASPECT_RATIO, &ratio)))
        ratio = (UINT64)1 << 32 | 1;
    if (FAILED(hr = IMFVideoMediaType_SetUINT64(video_type, &MF_MT_PIXEL_ASPECT_RATIO, ratio)))
        goto done;

    if (!output_type || FAILED(IMFMediaType_GetUINT32(output_type, &MF_MT_SAMPLE_SIZE, &value)))
        hr = MFCalculateImageSize(subtype, width, height, &value);
    if (FAILED(hr) || FAILED(hr = IMFVideoMediaType_SetUINT32(video_type, &MF_MT_SAMPLE_SIZE, value)))
        goto done;

    if (FAILED(hr = MFGetStrideForBitmapInfoHeader(subtype->Data1, width, &default_stride)))
        goto done;
    if (!output_type || FAILED(IMFMediaType_GetUINT32(output_type, &MF_MT_DEFAULT_STRIDE, (UINT32 *)&stride)))
        stride = abs(default_stride);
    else if (default_stride > 0)
        stride = abs(stride);
    if (FAILED(hr = IMFVideoMediaType_SetUINT32(video_type, &MF_MT_DEFAULT_STRIDE, stride)))
        goto done;

    if (!output_type || FAILED(IMFMediaType_GetUINT32(output_type, &MF_MT_VIDEO_NOMINAL_RANGE, (UINT32 *)&value)))
        value = MFNominalRange_Wide;
    if (FAILED(hr = IMFVideoMediaType_SetUINT32(video_type, &MF_MT_VIDEO_NOMINAL_RANGE, value)))
        goto done;

    if (!default_type || FAILED(IMFMediaType_GetUINT32(default_type, &MF_MT_INTERLACE_MODE, &value)))
        value = MFVideoInterlace_MixedInterlaceOrProgressive;
    if (FAILED(hr = IMFVideoMediaType_SetUINT32(video_type, &MF_MT_INTERLACE_MODE, value)))
        goto done;

    if (!default_type || FAILED(IMFMediaType_GetUINT32(default_type, &MF_MT_ALL_SAMPLES_INDEPENDENT, &value)))
        value = 1;
    if (FAILED(hr = IMFVideoMediaType_SetUINT32(video_type, &MF_MT_ALL_SAMPLES_INDEPENDENT, value)))
        goto done;

    if (!default_type || FAILED(IMFMediaType_GetUINT32(default_type, &MF_MT_VIDEO_ROTATION, &value)))
        value = 0;
    if (FAILED(hr = IMFVideoMediaType_SetUINT32(video_type, &MF_MT_VIDEO_ROTATION, value)))
        goto done;

    if (!default_type || FAILED(IMFMediaType_GetUINT32(default_type, &MF_MT_FIXED_SIZE_SAMPLES, &value)))
        value = 1;
    if (FAILED(hr = IMFVideoMediaType_SetUINT32(video_type, &MF_MT_FIXED_SIZE_SAMPLES, value)))
        goto done;

    if (FAILED(IMFMediaType_GetBlob(stream_type, &MF_MT_MINIMUM_DISPLAY_APERTURE, (BYTE *)&aperture, sizeof(aperture), &value)))
        aperture = default_aperture;
    if (FAILED(hr = IMFVideoMediaType_SetBlob(video_type, &MF_MT_MINIMUM_DISPLAY_APERTURE, (BYTE *)&aperture, sizeof(aperture))))
        goto done;

    if (FAILED(IMFMediaType_GetBlob(stream_type, &MF_MT_GEOMETRIC_APERTURE, (BYTE *)&aperture, sizeof(aperture), &value)))
        aperture = default_aperture;
    if (FAILED(hr = IMFVideoMediaType_SetBlob(video_type, &MF_MT_GEOMETRIC_APERTURE, (BYTE *)&aperture, sizeof(aperture))))
        goto done;

    if (FAILED(IMFMediaType_GetBlob(stream_type, &MF_MT_PAN_SCAN_APERTURE, (BYTE *)&aperture, sizeof(aperture), &value)))
        aperture = default_aperture;
    if (FAILED(hr = IMFVideoMediaType_SetBlob(video_type, &MF_MT_PAN_SCAN_APERTURE, (BYTE *)&aperture, sizeof(aperture))))
        goto done;

done:
    if (SUCCEEDED(hr))
        *media_type = (IMFMediaType *)video_type;
    else
    {
        IMFVideoMediaType_Release(video_type);
        *media_type = NULL;
    }

    return hr;
}

static HRESULT init_allocator(struct video_decoder *decoder)
{
    HRESULT hr;

    if (decoder->allocator_initialized)
        return S_OK;

    if (FAILED(hr = IMFTransform_SetInputType(decoder->copier, 0, decoder->output_type, 0)))
        return hr;
    if (FAILED(hr = IMFTransform_SetOutputType(decoder->copier, 0, decoder->output_type, 0)))
        return hr;

    if (FAILED(hr = IMFVideoSampleAllocatorEx_InitializeSampleAllocatorEx(decoder->allocator, 10, 10,
            decoder->attributes, decoder->output_type)))
        return hr;
    decoder->allocator_initialized = TRUE;
    return S_OK;
}

static void uninit_allocator(struct video_decoder *decoder)
{
    if (decoder->allocator)
        IMFVideoSampleAllocatorEx_UninitializeSampleAllocator(decoder->allocator);
    decoder->allocator_initialized = FALSE;
}

static HRESULT WINAPI transform_QueryInterface(IMFTransform *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(impl_from_IMFTransform(iface)->outer, iid, out);
}

static ULONG WINAPI transform_AddRef(IMFTransform *iface)
{
    return IUnknown_AddRef(impl_from_IMFTransform(iface)->outer);
}

static ULONG WINAPI transform_Release(IMFTransform *iface)
{
    return IUnknown_Release(impl_from_IMFTransform(iface)->outer);
}

static HRESULT WINAPI transform_GetStreamLimits(IMFTransform *iface, DWORD *input_minimum,
        DWORD *input_maximum, DWORD *output_minimum, DWORD *output_maximum)
{
    TRACE("iface %p, input_minimum %p, input_maximum %p, output_minimum %p, output_maximum %p.\n",
            iface, input_minimum, input_maximum, output_minimum, output_maximum);
    *input_minimum = *input_maximum = *output_minimum = *output_maximum = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetStreamCount(IMFTransform *iface, DWORD *inputs, DWORD *outputs)
{
    TRACE("iface %p, inputs %p, outputs %p.\n", iface, inputs, outputs);
    *inputs = *outputs = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetStreamIDs(IMFTransform *iface, DWORD input_size, DWORD *inputs,
        DWORD output_size, DWORD *outputs)
{
    TRACE("iface %p, input_size %lu, inputs %p, output_size %lu, outputs %p.\n", iface,
            input_size, inputs, output_size, outputs);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetInputStreamInfo(IMFTransform *iface, DWORD id, MFT_INPUT_STREAM_INFO *info)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);

    TRACE("iface %p, id %#lx, info %p.\n", iface, id, info);

    EnterCriticalSection(&decoder->cs);
    *info = decoder->input_info;
    LeaveCriticalSection(&decoder->cs);
    return S_OK;
}

static HRESULT WINAPI transform_GetOutputStreamInfo(IMFTransform *iface, DWORD id, MFT_OUTPUT_STREAM_INFO *info)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);

    TRACE("iface %p, id %#lx, info %p.\n", iface, id, info);

    EnterCriticalSection(&decoder->cs);
    *info = decoder->output_info;
    LeaveCriticalSection(&decoder->cs);
    return S_OK;
}

static HRESULT WINAPI transform_GetAttributes(IMFTransform *iface, IMFAttributes **attributes)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);

    TRACE("iface %p, attributes %p.\n", iface, attributes);

    if (!attributes)
        return E_POINTER;

    IMFAttributes_AddRef((*attributes = decoder->attributes));
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    TRACE("iface %p, id %#lx, attributes %p.\n", iface, id, attributes);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetOutputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);

    TRACE("iface %p, id %#lx, attributes %p.\n", iface, id, attributes);

    if (!attributes)
        return E_POINTER;
    if (id)
        return MF_E_INVALIDSTREAMNUMBER;

    IMFAttributes_AddRef((*attributes = decoder->output_attributes));
    return S_OK;
}

static HRESULT WINAPI transform_DeleteInputStream(IMFTransform *iface, DWORD id)
{
    TRACE("iface %p, id %#lx.\n", iface, id);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_AddInputStreams(IMFTransform *iface, DWORD streams, DWORD *ids)
{
    TRACE("iface %p, streams %lu, ids %p.\n", iface, streams, ids);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetInputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);

    TRACE("iface %p, id %#lx, index %#lx, type %p.\n", iface, id, index, type);

    *type = NULL;
    if (index >= decoder->input_type_count)
        return MF_E_NO_MORE_TYPES;
    return MFCreateVideoMediaTypeFromSubtype(decoder->input_types[index], (IMFVideoMediaType **)type);
}

static HRESULT transform_GetOutputAvailableType_locked(struct video_decoder *decoder, DWORD id,
        DWORD index, IMFMediaType **type)
{
    *type = NULL;
    if (!decoder->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (index >= decoder->output_type_count)
        return MF_E_NO_MORE_TYPES;
    return create_output_media_type(decoder, decoder->output_types[index], NULL, type);
}

static HRESULT WINAPI transform_GetOutputAvailableType(IMFTransform *iface, DWORD id,
        DWORD index, IMFMediaType **type)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, index %#lx, type %p.\n", iface, id, index, type);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetOutputAvailableType_locked(decoder, id, index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT update_output_info_size(struct video_decoder *decoder, UINT32 width, UINT32 height)
{
    HRESULT hr = E_FAIL;
    UINT32 i, size;

    decoder->output_info.cbSize = 0;

    for (i = 0; i < decoder->output_type_count; ++i)
    {
        if (FAILED(hr = MFCalculateImageSize(decoder->output_types[i], width, height, &size)))
            return hr;
        decoder->output_info.cbSize = max(size, decoder->output_info.cbSize);
    }

    return hr;
}

static HRESULT transform_SetInputType_locked(struct video_decoder *decoder, DWORD id, IMFMediaType *type, DWORD flags)
{
    GUID major, subtype;
    UINT64 frame_size;
    HRESULT hr;
    ULONG i;

    if (!type)
    {
        if (decoder->input_type)
        {
            IMFMediaType_Release(decoder->input_type);
            decoder->input_type = NULL;
        }
        if (decoder->output_type)
        {
            IMFMediaType_Release(decoder->output_type);
            decoder->output_type = NULL;
        }
        winedmo_video_decoder_destroy(&decoder->winedmo);
        return S_OK;
    }

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
            FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
        return E_INVALIDARG;

    if (!IsEqualGUID(&major, &MFMediaType_Video))
        return MF_E_INVALIDMEDIATYPE;

    for (i = 0; i < decoder->input_type_count; ++i)
        if (IsEqualGUID(&subtype, decoder->input_types[i]))
            break;
    if (i == decoder->input_type_count)
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    if (decoder->output_type)
    {
        IMFMediaType_Release(decoder->output_type);
        decoder->output_type = NULL;
    }

    if (decoder->input_type)
        IMFMediaType_Release(decoder->input_type);
    IMFMediaType_AddRef((decoder->input_type = type));

    if (SUCCEEDED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)))
    {
        if (FAILED(hr = IMFMediaType_SetUINT64(decoder->stream_type, &MF_MT_FRAME_SIZE, frame_size)))
            WARN("Failed to update stream type frame size, hr %#lx\n", hr);
        if (FAILED(hr = update_output_info_size(decoder, frame_size >> 32, frame_size)))
            return hr;
    }

    winedmo_video_decoder_destroy(&decoder->winedmo);
    return S_OK;
}

static HRESULT WINAPI transform_SetInputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_SetInputType_locked(decoder, id, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_SetOutputType_locked(struct video_decoder *decoder, DWORD id, IMFMediaType *type, DWORD flags)
{
    UINT64 frame_size, stream_frame_size;
    IMFMediaType *output_type;
    GUID major, subtype;
    HRESULT hr;
    ULONG i;

    if (!type)
    {
        if (decoder->output_type)
        {
            IMFMediaType_Release(decoder->output_type);
            decoder->output_type = NULL;
        }
        winedmo_video_decoder_destroy(&decoder->winedmo);
        return S_OK;
    }

    if (!decoder->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
            FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
        return hr;

    if (!IsEqualGUID(&major, &MFMediaType_Video))
        return MF_E_INVALIDMEDIATYPE;

    for (i = 0; i < decoder->output_type_count; ++i)
        if (IsEqualGUID(&subtype, decoder->output_types[i]))
            break;
    if (i == decoder->output_type_count)
        return MF_E_INVALIDMEDIATYPE;

    if (FAILED(hr = IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)))
        return MF_E_INVALIDMEDIATYPE;
    if (SUCCEEDED(IMFMediaType_GetUINT64(decoder->stream_type, &MF_MT_FRAME_SIZE, &stream_frame_size))
            && frame_size != stream_frame_size)
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    if (decoder->output_type)
        IMFMediaType_Release(decoder->output_type);
    IMFMediaType_AddRef((decoder->output_type = type));

    if (!decoder->IMediaObject_iface.lpVtbl)
    {
        output_type = decoder->output_type;
        IMFMediaType_AddRef(output_type);
    }
    else if (FAILED(hr = normalize_stride(decoder, &output_type)))
    {
        IMFMediaType_Release(decoder->output_type);
        decoder->output_type = NULL;
        return hr;
    }

    if (decoder->winedmo.handle)
    {
        struct winedmo_video_format out_fmt;
        if (SUCCEEDED(hr = fill_video_format_from_mf(output_type, &out_fmt)))
        {
            NTSTATUS status = winedmo_video_decoder_set_output_format(decoder->winedmo, &out_fmt);
            if (status)
                hr = MF_E_INVALIDMEDIATYPE;
            else
                decoder->output_stride = out_fmt.stride;
        }
    }
    else
    {
        hr = try_create_winedmo_mf(decoder, output_type);
    }

    IMFMediaType_Release(output_type);

    if (FAILED(hr))
    {
        IMFMediaType_Release(decoder->output_type);
        decoder->output_type = NULL;
    }
    return hr;
}

static HRESULT WINAPI transform_SetOutputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_SetOutputType_locked(decoder, id, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetInputCurrentType_locked(struct video_decoder *decoder, DWORD id, IMFMediaType **type)
{
    HRESULT hr;

    if (!decoder->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    if (FAILED(hr = MFCreateMediaType(type)))
        return hr;

    if (FAILED(hr = IMFMediaType_CopyAllItems(decoder->input_type, (IMFAttributes *)*type)))
    {
        IMFMediaType_Release(*type);
        *type = NULL;
    }
    return hr;
}

static HRESULT WINAPI transform_GetInputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p\n", iface, id, type);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetInputCurrentType_locked(decoder, id, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetOutputCurrentType_locked(struct video_decoder *decoder, DWORD id, IMFMediaType **type)
{
    GUID subtype;
    HRESULT hr;

    if (!decoder->output_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (FAILED(hr = IMFMediaType_GetGUID(decoder->output_type, &MF_MT_SUBTYPE, &subtype)))
        return hr;
    return create_output_media_type(decoder, &subtype, decoder->output_type, type);
}

static HRESULT WINAPI transform_GetOutputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p\n", iface, id, type);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetOutputCurrentType_locked(decoder, id, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_GetInputStatus_locked(struct video_decoder *decoder, DWORD id, DWORD *flags)
{
    if (!decoder->winedmo.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    *flags = MFT_INPUT_STATUS_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStatus(IMFTransform *iface, DWORD id, DWORD *flags)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, flags %p.\n", iface, id, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_GetInputStatus_locked(decoder, id, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI transform_GetOutputStatus(IMFTransform *iface, DWORD *flags)
{
    FIXME("iface %p, flags %p stub!\n", iface, flags);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_SetOutputBounds(IMFTransform *iface, LONGLONG lower, LONGLONG upper)
{
    TRACE("iface %p, lower %I64d, upper %I64d.\n", iface, lower, upper);
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_ProcessEvent(IMFTransform *iface, DWORD id, IMFMediaEvent *event)
{
    FIXME("iface %p, id %#lx, event %p stub!\n", iface, id, event);
    return E_NOTIMPL;
}

static HRESULT transform_ProcessMessage_locked(struct video_decoder *decoder, MFT_MESSAGE_TYPE message,
        ULONG_PTR param)
{
    HRESULT hr;

    switch (message)
    {
    case MFT_MESSAGE_SET_D3D_MANAGER:
        if (FAILED(hr = IMFVideoSampleAllocatorEx_SetDirectXManager(decoder->allocator, (IUnknown *)param)))
            return hr;

        uninit_allocator(decoder);
        if (param)
        {
            decoder->output_info.dwFlags |= MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
            decoder->edge_replicate = TRUE;
        }
        else
        {
            decoder->output_info.dwFlags &= ~MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        }
        return S_OK;

    case MFT_MESSAGE_COMMAND_DRAIN:
        if (!decoder->winedmo.handle)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        return winedmo_video_decoder_drain(decoder->winedmo) ? E_FAIL : S_OK;

    case MFT_MESSAGE_COMMAND_FLUSH:
        if (!decoder->winedmo.handle)
            return MF_E_TRANSFORM_TYPE_NOT_SET;
        return winedmo_video_decoder_flush(decoder->winedmo) ? E_FAIL : S_OK;

    case MFT_MESSAGE_NOTIFY_START_OF_STREAM:
        decoder->sample_time = -1;
        return S_OK;

    case MFT_MESSAGE_NOTIFY_BEGIN_STREAMING:
    case MFT_MESSAGE_NOTIFY_END_STREAMING:
    case MFT_MESSAGE_NOTIFY_END_OF_STREAM:
        return S_OK;

    default:
        FIXME("Ignoring message %#x.\n", message);
        return S_OK;
    }
}

static HRESULT WINAPI transform_ProcessMessage(IMFTransform *iface, MFT_MESSAGE_TYPE message, ULONG_PTR param)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, message %#x, param %Ix.\n", iface, message, param);

    EnterCriticalSection(&decoder->cs);
    hr = transform_ProcessMessage_locked(decoder, message, param);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT transform_ProcessInput_locked(struct video_decoder *decoder, DWORD id, IMFSample *sample, DWORD flags)
{
    struct winedmo_decoder_packet pkt = {0};
    IMFMediaBuffer *buffer = NULL;
    BYTE *data = NULL;
    DWORD len = 0;
    LONGLONG pts = 0, duration = 0;
    NTSTATUS status;
    HRESULT hr;

    if (!decoder->winedmo.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (!sample)
        return E_POINTER;

    if (decoder->sample_time == -1 && FAILED(IMFSample_GetSampleTime(sample, &decoder->sample_time)))
        decoder->sample_time = 0;

    if (!decoder->previous_stride)
        set_previous_stride(decoder);

    if (FAILED(hr = IMFSample_ConvertToContiguousBuffer(sample, &buffer)))
        return hr;
    if (FAILED(hr = IMFMediaBuffer_Lock(buffer, &data, NULL, &len)))
    {
        IMFMediaBuffer_Release(buffer);
        return hr;
    }

    pkt.data = data;
    pkt.size = len;
    if (SUCCEEDED(IMFSample_GetSampleTime(sample, &pts)))
    {
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_HAS_PTS;
        pkt.pts = pts;
    }
    if (SUCCEEDED(IMFSample_GetSampleDuration(sample, &duration)))
        pkt.duration = duration;

    status = winedmo_video_decoder_process_input(decoder->winedmo, &pkt);

    IMFMediaBuffer_Unlock(buffer);
    IMFMediaBuffer_Release(buffer);

    if (status == STATUS_DEVICE_BUSY)
        return MF_E_NOTACCEPTING;
    return status ? E_FAIL : S_OK;
}

static HRESULT WINAPI transform_ProcessInput(IMFTransform *iface, DWORD id, IMFSample *sample, DWORD flags)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, sample %p, flags %#lx.\n", iface, id, sample, flags);

    EnterCriticalSection(&decoder->cs);
    hr = transform_ProcessInput_locked(decoder, id, sample, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT output_sample(struct video_decoder *decoder, IMFSample **out, IMFSample *src_sample)
{
    MFT_OUTPUT_DATA_BUFFER output[1];
    IMFSample *sample;
    DWORD status;
    HRESULT hr;

    if (FAILED(hr = init_allocator(decoder)))
    {
        ERR("Failed to initialize allocator, hr %#lx.\n", hr);
        return hr;
    }
    if (FAILED(hr = IMFVideoSampleAllocatorEx_AllocateSample(decoder->allocator, &sample)))
        return hr;

    if (FAILED(hr = IMFTransform_ProcessInput(decoder->copier, 0, src_sample, 0)))
    {
        IMFSample_Release(sample);
        return hr;
    }
    output[0].pSample = sample;
    if (FAILED(hr = IMFTransform_ProcessOutput(decoder->copier, 0, 1, output, &status)))
    {
        IMFSample_Release(sample);
        return hr;
    }
    *out = sample;
    return S_OK;
}

static HRESULT handle_stream_type_change(struct video_decoder *decoder, UINT32 raw_width, UINT32 raw_height)
{
    UINT32 aligned_w = decoder->align_16 ? ((raw_width + 15u) & ~15u) : raw_width;
    UINT32 aligned_h = decoder->align_16 ? ((raw_height + 15u) & ~15u) : raw_height;
    MFVideoArea aperture = {{0}};
    UINT64 frame_rate;
    HRESULT hr;

    if (FAILED(hr = IMFMediaType_SetUINT64(decoder->stream_type, &MF_MT_FRAME_SIZE,
            ((UINT64)aligned_w << 32) | aligned_h)))
        return hr;

    aperture.Area.cx = raw_width;
    aperture.Area.cy = raw_height;
    IMFMediaType_SetBlob(decoder->stream_type, &MF_MT_MINIMUM_DISPLAY_APERTURE, (BYTE *)&aperture, sizeof(aperture));
    IMFMediaType_SetBlob(decoder->stream_type, &MF_MT_GEOMETRIC_APERTURE, (BYTE *)&aperture, sizeof(aperture));
    IMFMediaType_SetBlob(decoder->stream_type, &MF_MT_PAN_SCAN_APERTURE, (BYTE *)&aperture, sizeof(aperture));

    if (SUCCEEDED(IMFMediaType_GetUINT64(decoder->output_type, &MF_MT_FRAME_RATE, &frame_rate)))
        IMFMediaType_SetUINT64(decoder->stream_type, &MF_MT_FRAME_RATE, frame_rate);

    if (FAILED(hr = update_output_info_size(decoder, aligned_w, aligned_h)))
        return hr;
    uninit_allocator(decoder);

    return MF_E_TRANSFORM_STREAM_CHANGE;
}

static HRESULT transform_ProcessOutput_locked(struct video_decoder *decoder, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    struct winedmo_decoder_output_info info = {0};
    IMFMediaBuffer *buffer = NULL;
    IMF2DBuffer *buffer_2d = NULL;
    IMFSample *sample;
    UINT32 sample_size, out_height;
    UINT64 frame_size, frame_rate;
    LONGLONG duration;
    GUID subtype, in_subtype;
    BYTE *dst_ptr = NULL;
    DWORD max_len = 0, size;
    LONG pitch = 0;
    INT32 dst_stride;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (count != 1)
        return E_INVALIDARG;

    if (!decoder->winedmo.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    *status = samples->dwStatus = 0;
    if (!(sample = samples->pSample) && !(decoder->output_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES))
        return E_INVALIDARG;

    if (FAILED(hr = IMFMediaType_GetGUID(decoder->output_type, &MF_MT_SUBTYPE, &subtype)))
        return hr;
    if (FAILED(hr = IMFMediaType_GetUINT64(decoder->output_type, &MF_MT_FRAME_SIZE, &frame_size)))
        return hr;
    out_height = (UINT32)frame_size;
    if (FAILED(hr = MFCalculateImageSize(&subtype, frame_size >> 32, out_height, &sample_size)))
        return hr;

    if (decoder->output_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)
    {
        if (decoder->temp_buffer)
        {
            if (FAILED(IMFMediaBuffer_GetMaxLength(decoder->temp_buffer, &size)) || size < sample_size)
            {
                IMFMediaBuffer_Release(decoder->temp_buffer);
                decoder->temp_buffer = NULL;
            }
        }
        if (!decoder->temp_buffer && FAILED(hr = MFCreateMemoryBuffer(sample_size, &decoder->temp_buffer)))
            return hr;
        if (FAILED(hr = MFCreateSample(&sample)))
            return hr;
        if (FAILED(hr = IMFSample_AddBuffer(sample, decoder->temp_buffer)))
        {
            IMFSample_Release(sample);
            return hr;
        }
    }

    if (FAILED(hr = IMFSample_GetBufferByIndex(sample, 0, &buffer)))
        goto done;

    if (SUCCEEDED(IMFMediaBuffer_QueryInterface(buffer, &IID_IMF2DBuffer, (void **)&buffer_2d)))
    {
        BYTE *scanline0 = NULL;
        DWORD contig_len = 0;

        if (FAILED(hr = IMF2DBuffer_Lock2D(buffer_2d, &scanline0, &pitch)))
        {
            IMF2DBuffer_Release(buffer_2d);
            IMFMediaBuffer_Release(buffer);
            goto done;
        }
        if (FAILED(IMF2DBuffer_GetContiguousLength(buffer_2d, &contig_len)))
            contig_len = sample_size;

        if (pitch < 0 && out_height > 0)
        {
            dst_ptr = scanline0 - (size_t)(-pitch) * (out_height - 1);
            max_len = (DWORD)((size_t)(-pitch) * out_height);
            if (contig_len > max_len) max_len = contig_len;
        }
        else
        {
            dst_ptr = scanline0;
            max_len = contig_len;
        }
        dst_stride = pitch;
    }
    else
    {
        if (FAILED(hr = IMFMediaBuffer_Lock(buffer, &dst_ptr, &max_len, NULL)))
        {
            IMFMediaBuffer_Release(buffer);
            goto done;
        }
        dst_stride = decoder->output_stride;
    }

    ntstatus = winedmo_video_decoder_process_output(decoder->winedmo, dst_ptr, max_len, dst_stride, &info);

    if (buffer_2d)
    {
        IMF2DBuffer_Unlock2D(buffer_2d);
        IMF2DBuffer_Release(buffer_2d);
    }
    else
    {
        IMFMediaBuffer_Unlock(buffer);
    }

    if (ntstatus == STATUS_SUCCESS)
    {
        IMFMediaBuffer_SetCurrentLength(buffer, info.size);
        IMFMediaBuffer_Release(buffer);

        if (info.flags & WINEDMO_DECODER_OUT_FLAG_KEYFRAME)
            IMFSample_SetUINT32(sample, &MFSampleExtension_CleanPoint, 1);

        if (decoder->IMediaObject_iface.lpVtbl)
            duration = 0;
        else
        {
            if (FAILED(IMFMediaType_GetUINT64(decoder->input_type, &MF_MT_FRAME_RATE, &frame_rate)))
                frame_rate = (UINT64)30000 << 32 | 1001;
            duration = MulDiv(10000000, (UINT32)frame_rate, frame_rate >> 32);
        }

        if (FAILED(hr = IMFMediaType_GetGUID(decoder->input_type, &MF_MT_SUBTYPE, &in_subtype)))
            goto done;

        if (info.flags & WINEDMO_DECODER_OUT_FLAG_HAS_PTS)
        {
            IMFSample_SetSampleTime(sample, info.pts);
            IMFSample_SetSampleDuration(sample, info.duration ? info.duration : duration);
        }
        else if (!IsEqualGUID(&in_subtype, &MFVideoFormat_theora))
        {
            IMFSample_SetSampleTime(sample, decoder->sample_time);
            IMFSample_SetSampleDuration(sample, duration);
            decoder->sample_time += duration;
        }
        hr = S_OK;
    }
    else
    {
        IMFMediaBuffer_SetCurrentLength(buffer, 0);
        IMFMediaBuffer_Release(buffer);

        if (ntstatus == STATUS_NO_MORE_ENTRIES)
            hr = MF_E_TRANSFORM_NEED_MORE_INPUT;
        else if (ntstatus == STATUS_MEDIA_CHANGED)
        {
            samples[0].dwStatus |= MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            *status |= MFT_OUTPUT_DATA_BUFFER_FORMAT_CHANGE;
            hr = handle_stream_type_change(decoder, info.width, info.height);
        }
        else if (ntstatus == STATUS_BUFFER_TOO_SMALL)
            hr = MF_E_BUFFERTOOSMALL;
        else
            hr = E_FAIL;
    }

done:
    if (decoder->output_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES)
    {
        if (hr == S_OK && FAILED(hr = output_sample(decoder, &samples->pSample, sample)))
            ERR("Failed to output sample, hr %#lx.\n", hr);
        IMFSample_Release(sample);
    }

    return hr;
}

static HRESULT WINAPI transform_ProcessOutput(IMFTransform *iface, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    struct video_decoder *decoder = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, flags %#lx, count %lu, samples %p, status %p.\n", iface, flags, count, samples, status);

    EnterCriticalSection(&decoder->cs);
    hr = transform_ProcessOutput_locked(decoder, flags, count, samples, status);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static const IMFTransformVtbl transform_vtbl =
{
    transform_QueryInterface,
    transform_AddRef,
    transform_Release,
    transform_GetStreamLimits,
    transform_GetStreamCount,
    transform_GetStreamIDs,
    transform_GetInputStreamInfo,
    transform_GetOutputStreamInfo,
    transform_GetAttributes,
    transform_GetInputStreamAttributes,
    transform_GetOutputStreamAttributes,
    transform_DeleteInputStream,
    transform_AddInputStreams,
    transform_GetInputAvailableType,
    transform_GetOutputAvailableType,
    transform_SetInputType,
    transform_SetOutputType,
    transform_GetInputCurrentType,
    transform_GetOutputCurrentType,
    transform_GetInputStatus,
    transform_GetOutputStatus,
    transform_SetOutputBounds,
    transform_ProcessEvent,
    transform_ProcessMessage,
    transform_ProcessInput,
    transform_ProcessOutput,
};

/* ---------------- IMediaObject (WMV DMO) ---------------- */

static inline struct video_decoder *impl_from_IMediaObject(IMediaObject *iface)
{
    return CONTAINING_RECORD(iface, struct video_decoder, IMediaObject_iface);
}

static HRESULT WINAPI media_object_QueryInterface(IMediaObject *iface, REFIID iid, void **obj)
{
    return IUnknown_QueryInterface(impl_from_IMediaObject(iface)->outer, iid, obj);
}

static ULONG WINAPI media_object_AddRef(IMediaObject *iface)
{
    return IUnknown_AddRef(impl_from_IMediaObject(iface)->outer);
}

static ULONG WINAPI media_object_Release(IMediaObject *iface)
{
    return IUnknown_Release(impl_from_IMediaObject(iface)->outer);
}

static HRESULT WINAPI media_object_GetStreamCount(IMediaObject *iface, DWORD *input, DWORD *output)
{
    TRACE("iface %p, input %p, output %p.\n", iface, input, output);

    if (!input || !output)
        return E_POINTER;

    *input = *output = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    FIXME("iface %p, index %lu, flags %p stub!\n", iface, index, flags);
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_GetOutputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    FIXME("iface %p, index %lu, flags %p stub!\n", iface, index, flags);
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_GetInputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);

    TRACE("iface %p, index %lu, type_index %lu, type %p.\n", iface, index, type_index, type);

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= decoder->input_type_count)
        return DMO_E_NO_MORE_ITEMS;
    if (!type)
        return S_OK;

    memset(type, 0, sizeof(*type));
    type->majortype = MFMediaType_Video;
    type->subtype = *get_dmo_subtype(decoder->input_types[type_index]);
    type->bFixedSizeSamples = FALSE;
    type->bTemporalCompression = TRUE;
    type->lSampleSize = 0;

    return S_OK;
}

static HRESULT media_object_GetOutputType_locked(struct video_decoder *decoder, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    UINT64 frame_size, frame_rate;
    IMFMediaType *media_type;
    VIDEOINFOHEADER *info;
    const GUID *subtype;
    LONG width, height;
    UINT32 image_size;
    HRESULT hr;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= decoder->output_type_count)
        return DMO_E_NO_MORE_ITEMS;
    if (!type)
        return S_OK;
    if (IsEqualGUID(&decoder->dmo_input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;

    if (FAILED(hr = MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION,
            &decoder->dmo_input_type, &media_type)))
        return hr;

    if (FAILED(IMFMediaType_GetUINT64(media_type, &MF_MT_FRAME_SIZE, &frame_size)))
        frame_size = 0;
    if (FAILED(IMFMediaType_GetUINT64(media_type, &MF_MT_FRAME_RATE, &frame_rate)))
        frame_rate = (UINT64)1 << 32 | 1;

    width = frame_size >> 32;
    height = (UINT32)frame_size;
    subtype = get_dmo_subtype(decoder->output_types[type_index]);
    if (FAILED(hr = MFCalculateImageSize(subtype, width, height, &image_size)))
    {
        FIXME("Failed to get image size of subtype %s.\n", debugstr_guid(subtype));
        IMFMediaType_Release(media_type);
        return hr;
    }

    memset(type, 0, sizeof(*type));
    type->majortype = MFMediaType_Video;
    type->subtype = *subtype;
    type->bFixedSizeSamples = TRUE;
    type->bTemporalCompression = FALSE;
    type->lSampleSize = image_size;
    type->formattype = FORMAT_VideoInfo;
    type->cbFormat = sizeof(VIDEOINFOHEADER);
    if (!(type->pbFormat = CoTaskMemAlloc(type->cbFormat)))
    {
        IMFMediaType_Release(media_type);
        return E_OUTOFMEMORY;
    }
    memset(type->pbFormat, 0, type->cbFormat);

    info = (VIDEOINFOHEADER *)type->pbFormat;
    info->rcSource.right  = width;
    info->rcSource.bottom = height;
    info->rcTarget.right  = width;
    info->rcTarget.bottom = height;
    if (frame_rate)
        MFFrameRateToAverageTimePerFrame(frame_rate >> 32, frame_rate, (UINT64 *)&info->AvgTimePerFrame);
    info->bmiHeader.biSize = sizeof(info->bmiHeader);
    info->bmiHeader.biWidth  = width;
    info->bmiHeader.biHeight = height;
    info->bmiHeader.biPlanes = 1;
    info->bmiHeader.biBitCount = get_subtype_bpp(subtype);
    info->bmiHeader.biCompression = get_subtype_compression(subtype);
    info->bmiHeader.biSizeImage = image_size;

    IMFMediaType_Release(media_type);
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type_index %lu, type %p.\n", iface, index, type_index, type);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetOutputType_locked(decoder, index, type_index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static void extract_dmo_video_info(const DMO_MEDIA_TYPE *mt, UINT32 *width, UINT32 *height,
        BOOL *bottom_up, const BYTE **extradata, UINT32 *extradata_size)
{
    const BITMAPINFOHEADER *bmi = NULL;

    *width = 0;
    *height = 0;
    if (bottom_up) *bottom_up = FALSE;
    if (extradata) *extradata = NULL;
    if (extradata_size) *extradata_size = 0;

    if (!mt->pbFormat) return;

    if (IsEqualGUID(&mt->formattype, &FORMAT_VideoInfo) && mt->cbFormat >= sizeof(VIDEOINFOHEADER))
    {
        const VIDEOINFOHEADER *vih = (const VIDEOINFOHEADER *)mt->pbFormat;
        bmi = &vih->bmiHeader;
        if (extradata && extradata_size && mt->cbFormat > sizeof(VIDEOINFOHEADER))
        {
            *extradata = mt->pbFormat + sizeof(VIDEOINFOHEADER);
            *extradata_size = mt->cbFormat - sizeof(VIDEOINFOHEADER);
        }
    }
    else if (IsEqualGUID(&mt->formattype, &FORMAT_VideoInfo2) && mt->cbFormat >= sizeof(VIDEOINFOHEADER2))
    {
        const VIDEOINFOHEADER2 *vih2 = (const VIDEOINFOHEADER2 *)mt->pbFormat;
        bmi = &vih2->bmiHeader;
        if (extradata && extradata_size && mt->cbFormat > sizeof(VIDEOINFOHEADER2))
        {
            *extradata = mt->pbFormat + sizeof(VIDEOINFOHEADER2);
            *extradata_size = mt->cbFormat - sizeof(VIDEOINFOHEADER2);
        }
    }
    else if (IsEqualGUID(&mt->formattype, &FORMAT_MPEG2Video) && mt->cbFormat >= sizeof(MPEG2VIDEOINFO))
    {
        const MPEG2VIDEOINFO *m2v = (const MPEG2VIDEOINFO *)mt->pbFormat;
        bmi = &m2v->hdr.bmiHeader;
        if (extradata && extradata_size && m2v->cbSequenceHeader
                && offsetof(MPEG2VIDEOINFO, dwSequenceHeader) + m2v->cbSequenceHeader <= mt->cbFormat)
        {
            *extradata = (const BYTE *)m2v->dwSequenceHeader;
            *extradata_size = m2v->cbSequenceHeader;
        }
    }

    if (bmi)
    {
        *width = (UINT32)abs(bmi->biWidth);
        *height = (UINT32)abs(bmi->biHeight);
        if (bottom_up && bmi->biHeight > 0 && bmi->biCompression == BI_RGB)
            *bottom_up = TRUE;
    }
}

static HRESULT create_winedmo_from_dmo(const DMO_MEDIA_TYPE *in_mt, const DMO_MEDIA_TYPE *out_mt,
        struct winedmo_decoder *out_dec, INT32 *out_stride)
{
    struct winedmo_video_decoder_config cfg = {0};
    const BYTE *extradata = NULL;
    UINT32 extradata_size = 0;
    BOOL bottom_up = FALSE;
    LONG default_stride = 0;
    NTSTATUS status;

    cfg.subtype = in_mt->subtype;
    extract_dmo_video_info(in_mt, &cfg.width, &cfg.height, NULL, &extradata, &extradata_size);

    cfg.output.subtype = out_mt->subtype;
    extract_dmo_video_info(out_mt, &cfg.output.width, &cfg.output.height, &bottom_up, NULL, NULL);
    if (!cfg.output.width || !cfg.output.height)
    {
        cfg.output.width = cfg.width;
        cfg.output.height = cfg.height;
    }
    if (!cfg.width || !cfg.height)
    {
        cfg.width = cfg.output.width;
        cfg.height = cfg.output.height;
    }

    if (SUCCEEDED(MFGetStrideForBitmapInfoHeader(cfg.output.subtype.Data1, cfg.output.width, &default_stride)))
    {
        if (default_stride < 0)
            cfg.output.stride = bottom_up ? default_stride : abs(default_stride);
        else
            cfg.output.stride = default_stride;
    }

    status = winedmo_video_decoder_create(&cfg, extradata, extradata_size, out_dec);
    if (status)
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (out_stride) *out_stride = cfg.output.stride;
    return S_OK;
}

static HRESULT media_object_SetInputType_locked(struct video_decoder *decoder, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    IMFMediaType *media_type;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;

    if (!type)
    {
        if (flags & DMO_SET_TYPEF_CLEAR)
        {
            free_dmo_media_type(&decoder->dmo_input_type);
            memset(&decoder->dmo_input_type, 0, sizeof(decoder->dmo_input_type));
            winedmo_video_decoder_destroy(&decoder->winedmo);
            return S_OK;
        }
        return DMO_E_TYPE_NOT_ACCEPTED;
    }

    if (!IsEqualGUID(&type->majortype, &MEDIATYPE_Video))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (FAILED(MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION,
            (void *)type, &media_type)))
        return DMO_E_TYPE_NOT_ACCEPTED;
    IMFMediaType_Release(media_type);

    if (flags & DMO_SET_TYPEF_TEST_ONLY)
        return S_OK;

    free_dmo_media_type(&decoder->dmo_input_type);
    if (FAILED(copy_dmo_media_type(&decoder->dmo_input_type, type)))
        return E_OUTOFMEMORY;
    winedmo_video_decoder_destroy(&decoder->winedmo);

    return S_OK;
}

static HRESULT WINAPI media_object_SetInputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p, flags %#lx.\n", iface, index, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_SetInputType_locked(decoder, index, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_SetOutputType_locked(struct video_decoder *decoder, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct winedmo_decoder new_dec = {0};
    INT32 new_stride = 0;
    IMFMediaType *media_type;
    unsigned int i;
    HRESULT hr;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;

    if (!type)
    {
        if (flags & DMO_SET_TYPEF_CLEAR)
        {
            free_dmo_media_type(&decoder->dmo_output_type);
            memset(&decoder->dmo_output_type, 0, sizeof(decoder->dmo_output_type));
            winedmo_video_decoder_destroy(&decoder->winedmo);
            return S_OK;
        }
        return E_POINTER;
    }

    if (IsEqualGUID(&decoder->dmo_input_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;

    if (!IsEqualGUID(&type->majortype, &MEDIATYPE_Video))
        return DMO_E_TYPE_NOT_ACCEPTED;

    for (i = 0; i < decoder->output_type_count; ++i)
        if (IsEqualGUID(&type->subtype, get_dmo_subtype(decoder->output_types[i])))
            break;
    if (i == decoder->output_type_count)
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (FAILED(MFCreateMediaTypeFromRepresentation(AM_MEDIA_TYPE_REPRESENTATION,
            (void *)type, &media_type)))
        return DMO_E_TYPE_NOT_ACCEPTED;
    IMFMediaType_Release(media_type);

    if (FAILED(hr = create_winedmo_from_dmo(&decoder->dmo_input_type, type, &new_dec, &new_stride)))
        return DMO_E_TYPE_NOT_ACCEPTED;

    if (flags & DMO_SET_TYPEF_TEST_ONLY)
    {
        winedmo_video_decoder_destroy(&new_dec);
        return S_OK;
    }

    free_dmo_media_type(&decoder->dmo_output_type);
    if (FAILED(hr = copy_dmo_media_type(&decoder->dmo_output_type, type)))
    {
        winedmo_video_decoder_destroy(&new_dec);
        return hr;
    }

    winedmo_video_decoder_destroy(&decoder->winedmo);
    decoder->winedmo = new_dec;
    decoder->output_stride = new_stride;

    return S_OK;
}

static HRESULT WINAPI media_object_SetOutputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p, flags %#lx.\n", iface, index, type, flags);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_SetOutputType_locked(decoder, index, type, flags);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_GetInputCurrentType_locked(struct video_decoder *decoder, DWORD index, DMO_MEDIA_TYPE *type)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!type) return E_POINTER;
    if (IsEqualGUID(&decoder->dmo_input_type.majortype, &GUID_NULL)) return DMO_E_TYPE_NOT_SET;

    return copy_dmo_media_type(type, &decoder->dmo_input_type);
}

static HRESULT WINAPI media_object_GetInputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p.\n", iface, index, type);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetInputCurrentType_locked(decoder, index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_GetOutputCurrentType_locked(struct video_decoder *decoder, DWORD index, DMO_MEDIA_TYPE *type)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!type) return E_POINTER;
    if (IsEqualGUID(&decoder->dmo_output_type.majortype, &GUID_NULL)) return DMO_E_TYPE_NOT_SET;

    return copy_dmo_media_type(type, &decoder->dmo_output_type);
}

static HRESULT WINAPI media_object_GetOutputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, type %p.\n", iface, index, type);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetOutputCurrentType_locked(decoder, index, type);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI media_object_GetInputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size,
        DWORD *lookahead, DWORD *alignment)
{
    FIXME("iface %p, index %lu, size %p, lookahead %p, alignment %p stub!\n", iface, index, size,
            lookahead, alignment);
    return E_NOTIMPL;
}

static HRESULT media_object_GetOutputSizeInfo_locked(struct video_decoder *decoder, DWORD index, DWORD *size,
        DWORD *alignment)
{
    IMFMediaType *media_type;
    HRESULT hr;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (IsEqualGUID(&decoder->dmo_output_type.majortype, &GUID_NULL))
        return DMO_E_TYPE_NOT_SET;

    if (FAILED(hr = MFCreateMediaType(&media_type)))
        return hr;
    if (SUCCEEDED(hr = MFInitMediaTypeFromAMMediaType(media_type, &decoder->dmo_output_type))
            && SUCCEEDED(hr = IMFMediaType_GetUINT32(media_type, &MF_MT_SAMPLE_SIZE, (UINT32 *)size)))
        *alignment = 1;
    IMFMediaType_Release(media_type);

    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size, DWORD *alignment)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, size %p, alignment %p.\n", iface, index, size, alignment);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_GetOutputSizeInfo_locked(decoder, index, size, alignment);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI media_object_GetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME *latency)
{
    FIXME("iface %p, index %lu, latency %p stub!\n", iface, index, latency);
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_SetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME latency)
{
    FIXME("iface %p, index %lu, latency %s stub!\n", iface, index, wine_dbgstr_longlong(latency));
    return E_NOTIMPL;
}

static HRESULT media_object_Flush_locked(struct video_decoder *decoder)
{
    if (!decoder->winedmo.handle)
        return DMO_E_TYPE_NOT_SET;

    return winedmo_video_decoder_flush(decoder->winedmo) ? E_FAIL : S_OK;
}

static HRESULT WINAPI media_object_Flush(IMediaObject *iface)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p.\n", iface);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_Flush_locked(decoder);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_Discontinuity_locked(struct video_decoder *decoder, DWORD index)
{
    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (decoder->winedmo.handle)
        winedmo_video_decoder_drain(decoder->winedmo);

    return S_OK;
}

static HRESULT WINAPI media_object_Discontinuity(IMediaObject *iface, DWORD index)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu.\n", iface, index);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_Discontinuity_locked(decoder, index);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI media_object_AllocateStreamingResources(IMediaObject *iface)
{
    TRACE("iface %p.\n", iface);
    return S_OK;
}

static HRESULT WINAPI media_object_FreeStreamingResources(IMediaObject *iface)
{
    FIXME("iface %p stub!\n", iface);
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_GetInputStatus(IMediaObject *iface, DWORD index, DWORD *flags)
{
    TRACE("iface %p, index %lu, flags %p.\n", iface, index, flags);

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (!flags)
        return E_POINTER;

    *flags = DMO_INPUT_STATUSF_ACCEPT_DATA;
    return S_OK;
}

static HRESULT media_object_ProcessInput_locked(struct video_decoder *decoder, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    struct winedmo_decoder_packet pkt = {0};
    BYTE *data = NULL;
    DWORD len = 0;
    NTSTATUS status;
    HRESULT hr;

    if (index > 0)
        return DMO_E_INVALIDSTREAMINDEX;
    if (!decoder->winedmo.handle)
        return DMO_E_TYPE_NOT_SET;
    if (!buffer)
        return E_POINTER;

    if (FAILED(hr = IMediaBuffer_GetBufferAndLength(buffer, &data, &len)))
        return hr;

    pkt.data = data;
    pkt.size = len;
    if (flags & DMO_INPUT_DATA_BUFFERF_TIME)
    {
        pkt.flags |= WINEDMO_DECODER_PKT_FLAG_HAS_PTS;
        pkt.pts = timestamp;
    }
    if (flags & DMO_INPUT_DATA_BUFFERF_TIMELENGTH)
        pkt.duration = timelength;

    status = winedmo_video_decoder_process_input(decoder->winedmo, &pkt);
    if (status == STATUS_DEVICE_BUSY)
        return DMO_E_NOTACCEPTING;
    return status ? E_FAIL : S_OK;
}

static HRESULT WINAPI media_object_ProcessInput(IMediaObject *iface, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, index %lu, buffer %p, flags %#lx, timestamp %s, timelength %s.\n", iface,
            index, buffer, flags, wine_dbgstr_longlong(timestamp), wine_dbgstr_longlong(timelength));

    EnterCriticalSection(&decoder->cs);
    hr = media_object_ProcessInput_locked(decoder, index, buffer, flags, timestamp, timelength);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT media_object_ProcessOutput_locked(struct video_decoder *decoder, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    struct winedmo_decoder_output_info info = {0};
    BYTE *data = NULL;
    DWORD len = 0, max_len = 0;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (!decoder->winedmo.handle)
        return DMO_E_TYPE_NOT_SET;
    if (!count || !buffers)
        return E_INVALIDARG;

    if (status) *status = 0;
    buffers[0].dwStatus = 0;

    if (!buffers[0].pBuffer)
        return S_FALSE;

    if (FAILED(hr = IMediaBuffer_GetBufferAndLength(buffers[0].pBuffer, &data, &len)))
        return hr;
    if (FAILED(hr = IMediaBuffer_GetMaxLength(buffers[0].pBuffer, &max_len)))
        return hr;

    ntstatus = winedmo_video_decoder_process_output(decoder->winedmo, data, max_len, decoder->output_stride, &info);
    if (ntstatus == STATUS_MEDIA_CHANGED)
        ntstatus = winedmo_video_decoder_process_output(decoder->winedmo, data, max_len, decoder->output_stride, &info);

    if (ntstatus == STATUS_SUCCESS)
    {
        IMediaBuffer_SetLength(buffers[0].pBuffer, info.size);
        if (info.flags & WINEDMO_DECODER_OUT_FLAG_HAS_PTS)
        {
            buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIME;
            buffers[0].rtTimestamp = info.pts;
        }
        if (info.duration > 0)
        {
            buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIMELENGTH;
            buffers[0].rtTimelength = info.duration;
        }
        if (info.flags & WINEDMO_DECODER_OUT_FLAG_KEYFRAME)
            buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_SYNCPOINT;
        return S_OK;
    }

    IMediaBuffer_SetLength(buffers[0].pBuffer, 0);
    if (ntstatus == STATUS_NO_MORE_ENTRIES)
        return S_FALSE;
    if (ntstatus == STATUS_BUFFER_TOO_SMALL)
        return E_INVALIDARG;
    return E_FAIL;
}

static HRESULT WINAPI media_object_ProcessOutput(IMediaObject *iface, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);
    HRESULT hr;

    TRACE("iface %p, flags %#lx, count %lu, buffers %p, status %p.\n", iface, flags, count, buffers, status);

    EnterCriticalSection(&decoder->cs);
    hr = media_object_ProcessOutput_locked(decoder, flags, count, buffers, status);
    LeaveCriticalSection(&decoder->cs);
    return hr;
}

static HRESULT WINAPI media_object_Lock(IMediaObject *iface, LONG lock)
{
    struct video_decoder *decoder = impl_from_IMediaObject(iface);

    TRACE("iface %p, lock %ld.\n", iface, lock);

    if (lock)
        EnterCriticalSection(&decoder->cs);
    else
        LeaveCriticalSection(&decoder->cs);
    return S_OK;
}

static const IMediaObjectVtbl media_object_vtbl =
{
    media_object_QueryInterface,
    media_object_AddRef,
    media_object_Release,
    media_object_GetStreamCount,
    media_object_GetInputStreamInfo,
    media_object_GetOutputStreamInfo,
    media_object_GetInputType,
    media_object_GetOutputType,
    media_object_SetInputType,
    media_object_SetOutputType,
    media_object_GetInputCurrentType,
    media_object_GetOutputCurrentType,
    media_object_GetInputSizeInfo,
    media_object_GetOutputSizeInfo,
    media_object_GetInputMaxLatency,
    media_object_SetInputMaxLatency,
    media_object_Flush,
    media_object_Discontinuity,
    media_object_AllocateStreamingResources,
    media_object_FreeStreamingResources,
    media_object_GetInputStatus,
    media_object_ProcessInput,
    media_object_ProcessOutput,
    media_object_Lock,
};

/* ---------------- IPropertyBag ---------------- */

static inline struct video_decoder *impl_from_IPropertyBag(IPropertyBag *iface)
{
    return CONTAINING_RECORD(iface, struct video_decoder, IPropertyBag_iface);
}

static HRESULT WINAPI property_bag_QueryInterface(IPropertyBag *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(impl_from_IPropertyBag(iface)->outer, iid, out);
}

static ULONG WINAPI property_bag_AddRef(IPropertyBag *iface)
{
    return IUnknown_AddRef(impl_from_IPropertyBag(iface)->outer);
}

static ULONG WINAPI property_bag_Release(IPropertyBag *iface)
{
    return IUnknown_Release(impl_from_IPropertyBag(iface)->outer);
}

static HRESULT WINAPI property_bag_Read(IPropertyBag *iface, const WCHAR *prop_name, VARIANT *value,
        IErrorLog *error_log)
{
    FIXME("iface %p, prop_name %s, value %p, error_log %p stub!\n", iface, debugstr_w(prop_name), value, error_log);
    return E_NOTIMPL;
}

static HRESULT WINAPI property_bag_Write(IPropertyBag *iface, const WCHAR *prop_name, VARIANT *value)
{
    FIXME("iface %p, prop_name %s, value %p stub!\n", iface, debugstr_w(prop_name), value);
    return S_OK;
}

static const IPropertyBagVtbl property_bag_vtbl =
{
    property_bag_QueryInterface,
    property_bag_AddRef,
    property_bag_Release,
    property_bag_Read,
    property_bag_Write,
};

/* ---------------- IPropertyStore ---------------- */

static inline struct video_decoder *impl_from_IPropertyStore(IPropertyStore *iface)
{
    return CONTAINING_RECORD(iface, struct video_decoder, IPropertyStore_iface);
}

static HRESULT WINAPI property_store_QueryInterface(IPropertyStore *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(impl_from_IPropertyStore(iface)->outer, iid, out);
}

static ULONG WINAPI property_store_AddRef(IPropertyStore *iface)
{
    return IUnknown_AddRef(impl_from_IPropertyStore(iface)->outer);
}

static ULONG WINAPI property_store_Release(IPropertyStore *iface)
{
    return IUnknown_Release(impl_from_IPropertyStore(iface)->outer);
}

static HRESULT WINAPI property_store_GetCount(IPropertyStore *iface, DWORD *count)
{
    FIXME("iface %p, count %p stub!\n", iface, count);
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_GetAt(IPropertyStore *iface, DWORD index, PROPERTYKEY *key)
{
    FIXME("iface %p, index %lu, key %p stub!\n", iface, index, key);
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_GetValue(IPropertyStore *iface, REFPROPERTYKEY key, PROPVARIANT *value)
{
    FIXME("iface %p, key %p, value %p stub!\n", iface, key, value);
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_SetValue(IPropertyStore *iface, REFPROPERTYKEY key, REFPROPVARIANT value)
{
    FIXME("iface %p, key %p, value %p stub!\n", iface, key, value);
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_Commit(IPropertyStore *iface)
{
    FIXME("iface %p stub!\n", iface);
    return E_NOTIMPL;
}

static const IPropertyStoreVtbl property_store_vtbl =
{
    property_store_QueryInterface,
    property_store_AddRef,
    property_store_Release,
    property_store_GetCount,
    property_store_GetAt,
    property_store_GetValue,
    property_store_SetValue,
    property_store_Commit,
};

/* ---------------- Factory & Constructors ---------------- */

static HRESULT video_decoder_create_with_types(const GUID *const *input_types, UINT input_type_count,
        const GUID *const *output_types, UINT output_type_count, IUnknown *outer, struct video_decoder **out)
{
    struct video_decoder *decoder;
    HRESULT hr;

    if (!(decoder = calloc(1, sizeof(*decoder))))
        return E_OUTOFMEMORY;

    decoder->IUnknown_inner.lpVtbl = &unknown_vtbl;
    decoder->IMFTransform_iface.lpVtbl = &transform_vtbl;
    decoder->refcount = 1;
    decoder->outer = outer ? outer : &decoder->IUnknown_inner;
    InitializeCriticalSection(&decoder->cs);

    decoder->input_type_count = input_type_count;
    decoder->input_types = input_types;
    decoder->output_type_count = output_type_count;
    decoder->output_types = output_types;

    if (FAILED(hr = MFCreateMediaType(&decoder->stream_type)))
        goto failed;
    if (FAILED(hr = MFCreateAttributes(&decoder->attributes, 16)))
        goto failed;
    if (FAILED(hr = IMFAttributes_SetUINT32(decoder->attributes, &MF_LOW_LATENCY, FALSE))
            || FAILED(hr = IMFAttributes_SetUINT32(decoder->attributes, &MF_SA_D3D_AWARE, TRUE))
            || FAILED(hr = IMFAttributes_SetUINT32(decoder->attributes, &MF_SA_D3D11_AWARE, TRUE))
            || FAILED(hr = IMFAttributes_SetUINT32(decoder->attributes,
                    &MFT_DECODER_EXPOSE_OUTPUT_TYPES_IN_NATIVE_ORDER, FALSE)))
        goto failed;

    {
        const char *sgi;
        if ((sgi = getenv("SteamGameId")) && (
                !strcmp(sgi, "2009100")
                || !strcmp(sgi, "2555360")
                || !strcmp(sgi, "4115450")
            ))
        {
            FIXME("HACK: setting MF_SA_D3D11_AWARE to FALSE.\n");
            IMFAttributes_SetUINT32(decoder->attributes, &MF_SA_D3D11_AWARE, FALSE);
        }
    }

    if (FAILED(hr = MFCreateAttributes(&decoder->output_attributes, 0)))
        goto failed;
    if (FAILED(hr = MFCreateVideoSampleAllocatorEx(&IID_IMFVideoSampleAllocatorEx, (void **)&decoder->allocator)))
        goto failed;
    if (FAILED(hr = MFCreateSampleCopierMFT(&decoder->copier)))
        goto failed;

    *out = decoder;
    TRACE("Created video decoder %p\n", decoder);
    return S_OK;

failed:
    if (decoder->copier)
        IMFTransform_Release(decoder->copier);
    if (decoder->allocator)
        IMFVideoSampleAllocatorEx_Release(decoder->allocator);
    if (decoder->output_attributes)
        IMFAttributes_Release(decoder->output_attributes);
    if (decoder->attributes)
        IMFAttributes_Release(decoder->attributes);
    if (decoder->stream_type)
        IMFMediaType_Release(decoder->stream_type);
    DeleteCriticalSection(&decoder->cs);
    free(decoder);
    return hr;
}

static HRESULT WINAPI h264_decoder_factory_CreateInstance(IClassFactory *iface, IUnknown *outer,
        REFIID riid, void **out)
{
    struct video_decoder *decoder;
    HRESULT hr;

    TRACE("iface %p, outer %p, riid %s, out %p.\n", iface, outer, debugstr_guid(riid), out);

    if (outer)
        return CLASS_E_NOAGGREGATION;

    if (winedmo_video_decoder_check(&MFVideoFormat_H264))
    {
        ERR_(winediag)("FFmpeg doesn't support H.264 decoding.\n");
        return E_FAIL;
    }

    if (FAILED(hr = video_decoder_create_with_types(h264_decoder_input_types, ARRAY_SIZE(h264_decoder_input_types),
            h264_decoder_output_types, ARRAY_SIZE(h264_decoder_output_types), NULL, &decoder)))
        return hr;

    if (FAILED(hr = IMFAttributes_SetUINT32(decoder->attributes, &CODECAPI_AVDecVideoAcceleration_H264, TRUE)))
    {
        IMFTransform_Release(&decoder->IMFTransform_iface);
        return hr;
    }

    decoder->input_info.dwFlags = MFT_INPUT_STREAM_WHOLE_SAMPLES | MFT_INPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER
            | MFT_INPUT_STREAM_FIXED_SAMPLE_SIZE;
    decoder->input_info.cbSize = 0x1000;
    decoder->output_info.dwFlags = MFT_OUTPUT_STREAM_WHOLE_SAMPLES | MFT_OUTPUT_STREAM_SINGLE_SAMPLE_PER_BUFFER
            | MFT_OUTPUT_STREAM_FIXED_SAMPLE_SIZE;
    decoder->output_info.cbSize = 1920 * 1088 * 2;
    decoder->align_16 = TRUE;
    decoder->edge_replicate = TRUE;

    hr = IMFTransform_QueryInterface(&decoder->IMFTransform_iface, riid, out);
    IMFTransform_Release(&decoder->IMFTransform_iface);
    return hr;
}

static const IClassFactoryVtbl h264_decoder_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    h264_decoder_factory_CreateInstance,
    class_factory_LockServer,
};

IClassFactory h264_decoder_factory = {&h264_decoder_factory_vtbl};

static HRESULT WINAPI wmv_decoder_factory_CreateInstance(IClassFactory *iface, IUnknown *outer,
        REFIID riid, void **out)
{
    struct video_decoder *decoder;
    HRESULT hr;

    TRACE("iface %p, outer %p, riid %s, out %p.\n", iface, outer, debugstr_guid(riid), out);

    if (outer && !IsEqualGUID(riid, &IID_IUnknown))
        return E_NOINTERFACE;

    if (FAILED(hr = video_decoder_create_with_types(wmv_decoder_input_types, ARRAY_SIZE(wmv_decoder_input_types),
            wmv_decoder_output_types, ARRAY_SIZE(wmv_decoder_output_types), outer, &decoder)))
        return hr;

    decoder->IMediaObject_iface.lpVtbl = &media_object_vtbl;
    decoder->IPropertyBag_iface.lpVtbl = &property_bag_vtbl;
    decoder->IPropertyStore_iface.lpVtbl = &property_store_vtbl;

    if (outer)
    {
        *out = &decoder->IUnknown_inner;
        return S_OK;
    }

    hr = IUnknown_QueryInterface(&decoder->IUnknown_inner, riid, out);
    IUnknown_Release(&decoder->IUnknown_inner);
    return hr;
}

static const IClassFactoryVtbl wmv_decoder_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    wmv_decoder_factory_CreateInstance,
    class_factory_LockServer,
};

IClassFactory wmv_decoder_factory = {&wmv_decoder_factory_vtbl};
