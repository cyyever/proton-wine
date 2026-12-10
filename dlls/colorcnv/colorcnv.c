/*
 * Copyright 2022-2024 Rémi Bernon for CodeWeavers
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

#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>

#define COBJMACROS
#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winbase.h"

#include "d3d9.h"
#include "dmoreg.h"
#include "dshow.h"
#include "mediaerr.h"
#include "mfapi.h"
#include "mferror.h"
#include "mfobjects.h"
#include "mftransform.h"
#include "propsys.h"
#include "rpcproxy.h"
#include "wmcodecdsp.h"

#include "wine/debug.h"
#include "wine/winedmo.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

#include "initguid.h"

DEFINE_MEDIATYPE_GUID(MFVideoFormat_ABGR32, D3DFMT_A8B8G8R8);
DEFINE_GUID(DMOVideoFormat_RGB32,D3DFMT_X8R8G8B8,0x524f,0x11ce,0x9f,0x53,0x00,0x20,0xaf,0x0b,0xa7,0x70);
DEFINE_GUID(DMOVideoFormat_RGB24,D3DFMT_R8G8B8,0x524f,0x11ce,0x9f,0x53,0x00,0x20,0xaf,0x0b,0xa7,0x70);
DEFINE_GUID(DMOVideoFormat_RGB565,D3DFMT_R5G6B5,0x524f,0x11ce,0x9f,0x53,0x00,0x20,0xaf,0x0b,0xa7,0x70);
DEFINE_GUID(DMOVideoFormat_RGB555,D3DFMT_X1R5G5B5,0x524f,0x11ce,0x9f,0x53,0x00,0x20,0xaf,0x0b,0xa7,0x70);
DEFINE_GUID(DMOVideoFormat_RGB8,D3DFMT_P8,0x524f,0x11ce,0x9f,0x53,0x00,0x20,0xaf,0x0b,0xa7,0x70);

static const GUID *const input_types[] =
{
    &MFVideoFormat_YV12,
    &MFVideoFormat_YUY2,
    &MFVideoFormat_UYVY,
    &MFVideoFormat_AYUV,
    &MFVideoFormat_NV12,
    &MFVideoFormat_RGB32,
    &MFVideoFormat_RGB565,
    &MFVideoFormat_I420,
    &MFVideoFormat_IYUV,
    &MFVideoFormat_YVYU,
    &MFVideoFormat_RGB24,
    &MFVideoFormat_RGB555,
    &MEDIASUBTYPE_RGB8,
    &MFVideoFormat_ARGB32,
    &MFVideoFormat_ABGR32,
};

static const GUID *const output_types[] =
{
    &MFVideoFormat_YV12,
    &MFVideoFormat_YUY2,
    &MFVideoFormat_UYVY,
    &MFVideoFormat_AYUV,
    &MFVideoFormat_NV12,
    &MFVideoFormat_RGB32,
    &MFVideoFormat_RGB565,
    &MFVideoFormat_I420,
    &MFVideoFormat_IYUV,
    &MFVideoFormat_YVYU,
    &MFVideoFormat_RGB24,
    &MFVideoFormat_RGB555,
    &MEDIASUBTYPE_RGB8,
    &MFVideoFormat_ARGB32,
    &MFVideoFormat_ABGR32,
};

struct color_convert
{
    IUnknown IUnknown_inner;
    IMFTransform IMFTransform_iface;
    IMediaObject IMediaObject_iface;
    IPropertyBag IPropertyBag_iface;
    IPropertyStore IPropertyStore_iface;
    IUnknown *outer;
    LONG refcount;
    CRITICAL_SECTION cs;

    IMFMediaType *input_type;
    MFT_INPUT_STREAM_INFO input_info;
    IMFMediaType *output_type;
    MFT_OUTPUT_STREAM_INFO output_info;

    IMFSample *input_sample;
    IMediaBuffer *dmo_input_buffer;
    REFERENCE_TIME dmo_timestamp;
    REFERENCE_TIME dmo_timelength;
    DWORD dmo_flags;

    struct winedmo_video_converter converter;
};

static HRESULT video_format_from_media_type(IMFMediaType *type, struct winedmo_video_format *fmt)
{
    UINT64 frame_size;
    UINT32 value;
    HRESULT hr;

    memset(fmt, 0, sizeof(*fmt));

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &fmt->subtype)))
        return hr;
    if (FAILED(hr = IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)))
        return hr;

    fmt->width = (UINT32)(frame_size >> 32);
    fmt->height = (UINT32)frame_size;

    if (SUCCEEDED(IMFMediaType_GetUINT32(type, &MF_MT_DEFAULT_STRIDE, &value)))
        fmt->stride = (INT32)value;

    if (SUCCEEDED(IMFMediaType_GetUINT32(type, &MF_MT_VIDEO_NOMINAL_RANGE, &value)) &&
        value == MFNominalRange_Normal)
        fmt->color_range = 1;

    if (SUCCEEDED(IMFMediaType_GetUINT32(type, &MF_MT_YUV_MATRIX, &value)))
    {
        if (value == MFVideoTransferMatrix_BT709) fmt->color_space = 2;
        else if (value == MFVideoTransferMatrix_BT601) fmt->color_space = 1;
    }

    return S_OK;
}

static HRESULT try_create_converter(struct color_convert *impl)
{
    struct winedmo_video_format in_fmt, out_fmt;
    NTSTATUS status;
    HRESULT hr;

    winedmo_video_converter_destroy(&impl->converter);

    if (FAILED(hr = video_format_from_media_type(impl->input_type, &in_fmt)))
        return hr;
    if (FAILED(hr = video_format_from_media_type(impl->output_type, &out_fmt)))
        return hr;

    if ((status = winedmo_video_converter_create(&in_fmt, &out_fmt, &impl->converter)))
    {
        WARN("winedmo_video_converter_create failed, status %#lx\n", status);
        return MF_E_INVALIDMEDIATYPE;
    }

    return S_OK;
}

static void color_convert_clear_pending(struct color_convert *impl)
{
    if (impl->input_sample)
    {
        IMFSample_Release(impl->input_sample);
        impl->input_sample = NULL;
    }
    if (impl->dmo_input_buffer)
    {
        IMediaBuffer_Release(impl->dmo_input_buffer);
        impl->dmo_input_buffer = NULL;
    }
}

static inline struct color_convert *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct color_convert, IUnknown_inner);
}

static HRESULT WINAPI unknown_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    struct color_convert *impl = impl_from_IUnknown(iface);

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown))
        *out = &impl->IUnknown_inner;
    else if (IsEqualGUID(iid, &IID_IMFTransform))
        *out = &impl->IMFTransform_iface;
    else if (IsEqualGUID(iid, &IID_IMediaObject))
        *out = &impl->IMediaObject_iface;
    else if (IsEqualIID(iid, &IID_IPropertyBag))
        *out = &impl->IPropertyBag_iface;
    else if (IsEqualIID(iid, &IID_IPropertyStore))
        *out = &impl->IPropertyStore_iface;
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
    struct color_convert *impl = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedIncrement(&impl->refcount);

    TRACE("iface %p increasing refcount to %lu.\n", iface, refcount);
    return refcount;
}

static ULONG WINAPI unknown_Release(IUnknown *iface)
{
    struct color_convert *impl = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedDecrement(&impl->refcount);

    TRACE("iface %p decreasing refcount to %lu.\n", iface, refcount);

    if (!refcount)
    {
        color_convert_clear_pending(impl);
        winedmo_video_converter_destroy(&impl->converter);
        if (impl->input_type)
            IMFMediaType_Release(impl->input_type);
        if (impl->output_type)
            IMFMediaType_Release(impl->output_type);
        DeleteCriticalSection(&impl->cs);
        free(impl);
    }

    return refcount;
}

static const IUnknownVtbl unknown_vtbl =
{
    unknown_QueryInterface,
    unknown_AddRef,
    unknown_Release,
};

static struct color_convert *impl_from_IMFTransform(IMFTransform *iface)
{
    return CONTAINING_RECORD(iface, struct color_convert, IMFTransform_iface);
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
    *input_minimum = *input_maximum = *output_minimum = *output_maximum = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetStreamCount(IMFTransform *iface, DWORD *inputs, DWORD *outputs)
{
    *inputs = *outputs = 1;
    return S_OK;
}

static HRESULT WINAPI transform_GetStreamIDs(IMFTransform *iface, DWORD input_size, DWORD *inputs,
        DWORD output_size, DWORD *outputs)
{
    return E_NOTIMPL;
}

static HRESULT transform_GetInputStreamInfo_locked(struct color_convert *impl, DWORD id,
        MFT_INPUT_STREAM_INFO *info)
{
    if (!impl->input_type || !impl->output_type)
    {
        memset(info, 0, sizeof(*info));
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }

    *info = impl->input_info;
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStreamInfo(IMFTransform *iface, DWORD id, MFT_INPUT_STREAM_INFO *info)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetInputStreamInfo_locked(impl, id, info);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetOutputStreamInfo_locked(struct color_convert *impl, DWORD id,
        MFT_OUTPUT_STREAM_INFO *info)
{
    if (!impl->input_type || !impl->output_type)
    {
        memset(info, 0, sizeof(*info));
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    }

    *info = impl->output_info;
    return S_OK;
}

static HRESULT WINAPI transform_GetOutputStreamInfo(IMFTransform *iface, DWORD id, MFT_OUTPUT_STREAM_INFO *info)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetOutputStreamInfo_locked(impl, id, info);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI transform_GetAttributes(IMFTransform *iface, IMFAttributes **attributes)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetInputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetOutputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_DeleteInputStream(IMFTransform *iface, DWORD id)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_AddInputStreams(IMFTransform *iface, DWORD streams, DWORD *ids)
{
    return E_NOTIMPL;
}

static HRESULT create_available_video_type(const GUID *subtype, IMFMediaType **type)
{
    IMFMediaType *media_type;
    HRESULT hr;

    *type = NULL;
    if (FAILED(hr = MFCreateMediaType(&media_type)))
        return hr;

    if (FAILED(hr = IMFMediaType_SetGUID(media_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetGUID(media_type, &MF_MT_SUBTYPE, subtype)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_FIXED_SIZE_SAMPLES, 1)))
        goto done;
    if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_ALL_SAMPLES_INDEPENDENT, 1)))
        goto done;

    IMFMediaType_AddRef((*type = media_type));

done:
    IMFMediaType_Release(media_type);
    return hr;
}

static HRESULT WINAPI transform_GetInputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    if (index >= ARRAY_SIZE(input_types))
    {
        *type = NULL;
        return MF_E_NO_MORE_TYPES;
    }
    return create_available_video_type(input_types[index], type);
}

static HRESULT WINAPI transform_GetOutputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    if (index >= ARRAY_SIZE(output_types))
    {
        *type = NULL;
        return MF_E_NO_MORE_TYPES;
    }
    return create_available_video_type(output_types[index], type);
}

static HRESULT transform_SetInputType_locked(struct color_convert *impl, DWORD id, IMFMediaType *type, DWORD flags)
{
    GUID major, subtype;
    UINT64 frame_size;
    UINT32 stride;
    HRESULT hr;
    ULONG i;

    if (!type)
    {
        color_convert_clear_pending(impl);
        if (impl->input_type)
        {
            IMFMediaType_Release(impl->input_type);
            impl->input_type = NULL;
        }
        winedmo_video_converter_destroy(&impl->converter);
        return S_OK;
    }

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
            FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
        return MF_E_ATTRIBUTENOTFOUND;

    if (!IsEqualGUID(&major, &MFMediaType_Video)
            || FAILED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)))
        return E_INVALIDARG;

    for (i = 0; i < ARRAY_SIZE(input_types); ++i)
        if (IsEqualGUID(&subtype, input_types[i]))
            break;
    if (i == ARRAY_SIZE(input_types))
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    if (!impl->input_type && FAILED(hr = MFCreateMediaType(&impl->input_type)))
        return hr;

    if (FAILED(hr = IMFMediaType_CopyAllItems(type, (IMFAttributes *)impl->input_type)))
    {
        IMFMediaType_Release(impl->input_type);
        impl->input_type = NULL;
        return hr;
    }
    if (FAILED(IMFMediaType_GetUINT32(impl->input_type, &MF_MT_DEFAULT_STRIDE, &stride)))
    {
        if (FAILED(hr = MFGetStrideForBitmapInfoHeader(subtype.Data1, (UINT32)(frame_size >> 32), (LONG *)&stride)) ||
            FAILED(hr = IMFMediaType_SetUINT32(impl->input_type, &MF_MT_DEFAULT_STRIDE, abs((INT32)stride))))
        {
            IMFMediaType_Release(impl->input_type);
            impl->input_type = NULL;
            return hr;
        }
    }

    if (impl->output_type && FAILED(hr = try_create_converter(impl)))
    {
        IMFMediaType_Release(impl->input_type);
        impl->input_type = NULL;
    }

    if (FAILED(hr) || FAILED(MFCalculateImageSize(&subtype, (UINT32)(frame_size >> 32), (UINT32)frame_size,
            (UINT32 *)&impl->input_info.cbSize)))
        impl->input_info.cbSize = 0;

    return hr;
}

static HRESULT WINAPI transform_SetInputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&impl->cs);
    hr = transform_SetInputType_locked(impl, id, type, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_SetOutputType_locked(struct color_convert *impl, DWORD id, IMFMediaType *type, DWORD flags)
{
    GUID major, subtype;
    UINT64 frame_size;
    UINT32 stride;
    HRESULT hr;
    ULONG i;

    if (!type)
    {
        color_convert_clear_pending(impl);
        if (impl->output_type)
        {
            IMFMediaType_Release(impl->output_type);
            impl->output_type = NULL;
        }
        winedmo_video_converter_destroy(&impl->converter);
        return S_OK;
    }

    if (FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major)) ||
            FAILED(hr = IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
        return MF_E_ATTRIBUTENOTFOUND;

    if (!IsEqualGUID(&major, &MFMediaType_Video)
            || FAILED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)))
        return E_INVALIDARG;

    for (i = 0; i < ARRAY_SIZE(output_types); ++i)
        if (IsEqualGUID(&subtype, output_types[i]))
            break;
    if (i == ARRAY_SIZE(output_types))
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    if (!impl->output_type && FAILED(hr = MFCreateMediaType(&impl->output_type)))
        return hr;

    if (FAILED(hr = IMFMediaType_CopyAllItems(type, (IMFAttributes *)impl->output_type)))
    {
        IMFMediaType_Release(impl->output_type);
        impl->output_type = NULL;
        return hr;
    }
    if (FAILED(IMFMediaType_GetUINT32(impl->output_type, &MF_MT_DEFAULT_STRIDE, &stride)))
    {
        if (FAILED(hr = MFGetStrideForBitmapInfoHeader(subtype.Data1, (UINT32)(frame_size >> 32), (LONG *)&stride)) ||
            FAILED(hr = IMFMediaType_SetUINT32(impl->output_type, &MF_MT_DEFAULT_STRIDE, abs((INT32)stride))))
        {
            IMFMediaType_Release(impl->output_type);
            impl->output_type = NULL;
            return hr;
        }
    }

    if (impl->input_type && FAILED(hr = try_create_converter(impl)))
    {
        IMFMediaType_Release(impl->output_type);
        impl->output_type = NULL;
    }

    if (FAILED(hr) || FAILED(MFCalculateImageSize(&subtype, (UINT32)(frame_size >> 32), (UINT32)frame_size,
            (UINT32 *)&impl->output_info.cbSize)))
        impl->output_info.cbSize = 0;

    return hr;
}

static HRESULT WINAPI transform_SetOutputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&impl->cs);
    hr = transform_SetOutputType_locked(impl, id, type, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetInputCurrentType_locked(struct color_convert *impl, DWORD id, IMFMediaType **type)
{
    HRESULT hr;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (FAILED(hr = MFCreateMediaType(type)))
        return hr;
    if (FAILED(hr = IMFMediaType_CopyAllItems(impl->input_type, (IMFAttributes *)*type)))
    {
        IMFMediaType_Release(*type);
        *type = NULL;
    }
    return hr;
}

static HRESULT WINAPI transform_GetInputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetInputCurrentType_locked(impl, id, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetOutputCurrentType_locked(struct color_convert *impl, DWORD id, IMFMediaType **type)
{
    HRESULT hr;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->output_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (FAILED(hr = MFCreateMediaType(type)))
        return hr;
    if (FAILED(hr = IMFMediaType_CopyAllItems(impl->output_type, (IMFAttributes *)*type)))
    {
        IMFMediaType_Release(*type);
        *type = NULL;
    }
    return hr;
}

static HRESULT WINAPI transform_GetOutputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetOutputCurrentType_locked(impl, id, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetInputStatus_locked(struct color_convert *impl, DWORD id, DWORD *flags)
{
    if (id != 0) return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->input_type) return MF_E_TRANSFORM_TYPE_NOT_SET;
    *flags = impl->input_sample ? 0 : MFT_INPUT_STATUS_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStatus(IMFTransform *iface, DWORD id, DWORD *flags)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetInputStatus_locked(impl, id, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetOutputStatus_locked(struct color_convert *impl, DWORD *flags)
{
    if (!impl->output_type) return MF_E_TRANSFORM_TYPE_NOT_SET;
    *flags = impl->input_sample ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
    return S_OK;
}

static HRESULT WINAPI transform_GetOutputStatus(IMFTransform *iface, DWORD *flags)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetOutputStatus_locked(impl, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI transform_SetOutputBounds(IMFTransform *iface, LONGLONG lower, LONGLONG upper)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_ProcessEvent(IMFTransform *iface, DWORD id, IMFMediaEvent *event)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_ProcessMessage(IMFTransform *iface, MFT_MESSAGE_TYPE message, ULONG_PTR param)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);

    TRACE("iface %p, message %#x, param %#Ix.\n", iface, message, param);

    EnterCriticalSection(&impl->cs);
    if (message == MFT_MESSAGE_COMMAND_FLUSH)
        color_convert_clear_pending(impl);
    LeaveCriticalSection(&impl->cs);

    return S_OK;
}

static HRESULT transform_ProcessInput_locked(struct color_convert *impl, DWORD id, IMFSample *sample, DWORD flags)
{
    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->converter.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (!sample)
        return E_POINTER;
    if (impl->input_sample)
        return MF_E_NOTACCEPTING;

    impl->input_sample = sample;
    IMFSample_AddRef(sample);
    return S_OK;
}

static HRESULT WINAPI transform_ProcessInput(IMFTransform *iface, DWORD id, IMFSample *sample, DWORD flags)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, sample %p, flags %#lx.\n", iface, id, sample, flags);

    EnterCriticalSection(&impl->cs);
    hr = transform_ProcessInput_locked(impl, id, sample, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_ProcessOutput_locked(struct color_convert *impl, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    IMFMediaBuffer *src_buf = NULL, *dst_buf = NULL;
    BYTE *src_data = NULL, *dst_data = NULL;
    DWORD src_max = 0, src_len = 0, dst_max = 0;
    IMFSample *input_sample;
    LONGLONG sample_time, sample_dur;
    DWORD sample_flags;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (count != 1 || !samples || !status)
        return E_INVALIDARG;
    if (!impl->converter.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    *status = samples->dwStatus = 0;
    if (!samples->pSample)
        return E_INVALIDARG;

    if (!(input_sample = impl->input_sample))
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    impl->input_sample = NULL;

    if (FAILED(hr = IMFSample_ConvertToContiguousBuffer(input_sample, &src_buf)))
        goto done;
    if (FAILED(hr = IMFSample_GetBufferByIndex(samples->pSample, 0, &dst_buf)))
        goto done;

    if (FAILED(hr = IMFMediaBuffer_Lock(src_buf, &src_data, &src_max, &src_len)))
        goto done;
    if (FAILED(hr = IMFMediaBuffer_Lock(dst_buf, &dst_data, &dst_max, NULL)))
    {
        IMFMediaBuffer_Unlock(src_buf);
        goto done;
    }

    ntstatus = winedmo_video_converter_convert(impl->converter,
            src_data, src_len ? src_len : src_max, dst_data, dst_max);

    IMFMediaBuffer_Unlock(dst_buf);
    IMFMediaBuffer_Unlock(src_buf);

    if (ntstatus)
    {
        hr = ntstatus == STATUS_BUFFER_TOO_SMALL ? MF_E_BUFFERTOOSMALL : E_FAIL;
        goto done;
    }

    if (impl->output_info.cbSize)
        IMFMediaBuffer_SetCurrentLength(dst_buf, impl->output_info.cbSize);

    IMFSample_CopyAllItems(input_sample, (IMFAttributes *)samples->pSample);
    if (SUCCEEDED(IMFSample_GetSampleTime(input_sample, &sample_time)))
        IMFSample_SetSampleTime(samples->pSample, sample_time);
    if (SUCCEEDED(IMFSample_GetSampleDuration(input_sample, &sample_dur)))
        IMFSample_SetSampleDuration(samples->pSample, sample_dur);
    if (SUCCEEDED(IMFSample_GetSampleFlags(input_sample, &sample_flags)))
        IMFSample_SetSampleFlags(samples->pSample, sample_flags);

    hr = S_OK;

done:
    if (dst_buf) IMFMediaBuffer_Release(dst_buf);
    if (src_buf) IMFMediaBuffer_Release(src_buf);
    IMFSample_Release(input_sample);
    return hr;
}

static HRESULT WINAPI transform_ProcessOutput(IMFTransform *iface, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    struct color_convert *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, flags %#lx, count %lu, samples %p, status %p.\n", iface, flags, count, samples, status);

    EnterCriticalSection(&impl->cs);
    hr = transform_ProcessOutput_locked(impl, flags, count, samples, status);
    LeaveCriticalSection(&impl->cs);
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

static inline struct color_convert *impl_from_IMediaObject(IMediaObject *iface)
{
    return CONTAINING_RECORD(iface, struct color_convert, IMediaObject_iface);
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
    if (!input || !output) return E_POINTER;
    *input = *output = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    *flags = 0;
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputStreamInfo(IMediaObject *iface, DWORD index, DWORD *flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    *flags = DMO_OUTPUT_STREAMF_WHOLE_SAMPLES | DMO_OUTPUT_STREAMF_SINGLE_SAMPLE_PER_BUFFER;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= ARRAY_SIZE(input_types)) return DMO_E_NO_MORE_ITEMS;
    if (type)
    {
        memset(type, 0, sizeof(*type));
        type->majortype = MEDIATYPE_Video;
        type->subtype = *input_types[type_index];
    }
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= ARRAY_SIZE(output_types)) return DMO_E_NO_MORE_ITEMS;
    if (type)
    {
        memset(type, 0, sizeof(*type));
        type->majortype = MEDIATYPE_Video;
        type->subtype = *output_types[type_index];
    }
    return S_OK;
}

static HRESULT dmo_set_video_type(struct color_convert *impl, BOOL is_output,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    IMFMediaType *mf_type = NULL;
    DWORD mft_flags = (flags & DMO_SET_TYPEF_TEST_ONLY) ? MFT_SET_TYPE_TEST_ONLY : 0;
    HRESULT hr;

    if (flags & DMO_SET_TYPEF_CLEAR)
        return is_output ? transform_SetOutputType(&impl->IMFTransform_iface, 0, NULL, 0)
                         : transform_SetInputType(&impl->IMFTransform_iface, 0, NULL, 0);

    if (!type) return E_POINTER;
    if (FAILED(hr = MFCreateMediaType(&mf_type))) return hr;
    if (FAILED(hr = MFInitMediaTypeFromAMMediaType(mf_type, (const AM_MEDIA_TYPE *)type)))
    {
        IMFMediaType_Release(mf_type);
        return DMO_E_TYPE_NOT_ACCEPTED;
    }

    hr = is_output ? transform_SetOutputType(&impl->IMFTransform_iface, 0, mf_type, mft_flags)
                   : transform_SetInputType(&impl->IMFTransform_iface, 0, mf_type, mft_flags);
    IMFMediaType_Release(mf_type);
    return SUCCEEDED(hr) ? S_OK : DMO_E_TYPE_NOT_ACCEPTED;
}

static HRESULT WINAPI media_object_SetInputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    return dmo_set_video_type(impl_from_IMediaObject(iface), FALSE, type, flags);
}

static HRESULT WINAPI media_object_SetOutputType(IMediaObject *iface, DWORD index,
        const DMO_MEDIA_TYPE *type, DWORD flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    return dmo_set_video_type(impl_from_IMediaObject(iface), TRUE, type, flags);
}

static HRESULT media_object_GetInputCurrentType_locked(struct color_convert *impl, DWORD index,
        DMO_MEDIA_TYPE *type)
{
    AM_MEDIA_TYPE *am_type;
    HRESULT hr;

    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!type) return E_POINTER;
    if (!impl->input_type) return DMO_E_TYPE_NOT_SET;
    if (FAILED(hr = MFCreateAMMediaTypeFromMFMediaType(impl->input_type, FORMAT_VideoInfo2, &am_type)))
        return hr;
    *type = *(DMO_MEDIA_TYPE *)am_type;
    CoTaskMemFree(am_type);
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetInputCurrentType_locked(impl, index, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_GetOutputCurrentType_locked(struct color_convert *impl, DWORD index,
        DMO_MEDIA_TYPE *type)
{
    AM_MEDIA_TYPE *am_type;
    HRESULT hr;

    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!type) return E_POINTER;
    if (!impl->output_type) return DMO_E_TYPE_NOT_SET;
    if (FAILED(hr = MFCreateAMMediaTypeFromMFMediaType(impl->output_type, FORMAT_VideoInfo2, &am_type)))
        return hr;
    *type = *(DMO_MEDIA_TYPE *)am_type;
    CoTaskMemFree(am_type);
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetOutputCurrentType_locked(impl, index, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_GetInputSizeInfo_locked(struct color_convert *impl, DWORD index, DWORD *size,
        DWORD *lookahead, DWORD *alignment)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!impl->input_type || !impl->output_type) return DMO_E_TYPE_NOT_SET;
    if (size) *size = impl->input_info.cbSize;
    if (lookahead) *lookahead = 0;
    if (alignment) *alignment = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size,
        DWORD *lookahead, DWORD *alignment)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetInputSizeInfo_locked(impl, index, size, lookahead, alignment);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_GetOutputSizeInfo_locked(struct color_convert *impl, DWORD index, DWORD *size,
        DWORD *alignment)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!impl->input_type || !impl->output_type) return DMO_E_TYPE_NOT_SET;
    if (size) *size = impl->output_info.cbSize;
    if (alignment) *alignment = 1;
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputSizeInfo(IMediaObject *iface, DWORD index, DWORD *size, DWORD *alignment)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetOutputSizeInfo_locked(impl, index, size, alignment);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI media_object_GetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME *latency)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_SetInputMaxLatency(IMediaObject *iface, DWORD index, REFERENCE_TIME latency)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI media_object_Flush(IMediaObject *iface)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);

    EnterCriticalSection(&impl->cs);
    color_convert_clear_pending(impl);
    LeaveCriticalSection(&impl->cs);
    return S_OK;
}

static HRESULT WINAPI media_object_Discontinuity(IMediaObject *iface, DWORD index)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    return S_OK;
}

static HRESULT WINAPI media_object_AllocateStreamingResources(IMediaObject *iface)
{
    return S_OK;
}

static HRESULT WINAPI media_object_FreeStreamingResources(IMediaObject *iface)
{
    return S_OK;
}

static HRESULT media_object_GetInputStatus_locked(struct color_convert *impl, DWORD index, DWORD *flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    if (!impl->input_type || !impl->output_type) return DMO_E_TYPE_NOT_SET;
    *flags = impl->dmo_input_buffer ? 0 : DMO_INPUT_STATUSF_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStatus(IMediaObject *iface, DWORD index, DWORD *flags)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetInputStatus_locked(impl, index, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_ProcessInput_locked(struct color_convert *impl, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!impl->converter.handle) return DMO_E_TYPE_NOT_SET;
    if (!buffer) return E_POINTER;
    if (impl->dmo_input_buffer) return DMO_E_NOTACCEPTING;

    impl->dmo_input_buffer = buffer;
    IMediaBuffer_AddRef(buffer);
    impl->dmo_flags = flags;
    impl->dmo_timestamp = timestamp;
    impl->dmo_timelength = timelength;
    return S_OK;
}

static HRESULT WINAPI media_object_ProcessInput(IMediaObject *iface, DWORD index,
        IMediaBuffer *buffer, DWORD flags, REFERENCE_TIME timestamp, REFERENCE_TIME timelength)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_ProcessInput_locked(impl, index, buffer, flags, timestamp, timelength);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_ProcessOutput_locked(struct color_convert *impl, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    BYTE *src_data = NULL, *dst_data = NULL;
    DWORD src_len = 0, dst_max = 0;
    IMediaBuffer *in_buf;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (count != 1 || !buffers) return E_INVALIDARG;
    if (status) *status = 0;
    buffers[0].dwStatus = 0;

    if (!impl->converter.handle) return DMO_E_TYPE_NOT_SET;
    if (!(in_buf = impl->dmo_input_buffer)) return S_FALSE;
    impl->dmo_input_buffer = NULL;

    if (!buffers[0].pBuffer)
    {
        IMediaBuffer_Release(in_buf);
        return S_OK;
    }

    {
        DWORD src_max = 0;
        if (FAILED(hr = IMediaBuffer_GetBufferAndLength(in_buf, &src_data, &src_len)) ||
            FAILED(hr = IMediaBuffer_GetMaxLength(in_buf, &src_max)) ||
            FAILED(hr = IMediaBuffer_GetBufferAndLength(buffers[0].pBuffer, &dst_data, NULL)) ||
            FAILED(hr = IMediaBuffer_GetMaxLength(buffers[0].pBuffer, &dst_max)))
        {
            IMediaBuffer_Release(in_buf);
            return hr;
        }
        if (!src_len) src_len = src_max;
    }

    ntstatus = winedmo_video_converter_convert(impl->converter, src_data, src_len, dst_data, dst_max);
    IMediaBuffer_Release(in_buf);
    if (ntstatus == STATUS_BUFFER_TOO_SMALL)
        return E_INVALIDARG;
    if (ntstatus)
        return E_FAIL;

    if (impl->output_info.cbSize)
        IMediaBuffer_SetLength(buffers[0].pBuffer, impl->output_info.cbSize);
    if (impl->dmo_flags & DMO_INPUT_DATA_BUFFERF_TIME)
    {
        buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIME;
        buffers[0].rtTimestamp = impl->dmo_timestamp;
    }
    if (impl->dmo_flags & DMO_INPUT_DATA_BUFFERF_TIMELENGTH)
    {
        buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIMELENGTH;
        buffers[0].rtTimelength = impl->dmo_timelength;
    }
    if (impl->dmo_flags & DMO_INPUT_DATA_BUFFERF_SYNCPOINT)
        buffers[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_SYNCPOINT;

    return S_OK;
}

static HRESULT WINAPI media_object_ProcessOutput(IMediaObject *iface, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_ProcessOutput_locked(impl, flags, count, buffers, status);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI media_object_Lock(IMediaObject *iface, LONG lock)
{
    struct color_convert *impl = impl_from_IMediaObject(iface);

    if (lock)
        EnterCriticalSection(&impl->cs);
    else
        LeaveCriticalSection(&impl->cs);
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

static inline struct color_convert *impl_from_IPropertyBag(IPropertyBag *iface)
{
    return CONTAINING_RECORD(iface, struct color_convert, IPropertyBag_iface);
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
    return E_NOTIMPL;
}

static HRESULT WINAPI property_bag_Write(IPropertyBag *iface, const WCHAR *prop_name, VARIANT *value)
{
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

static inline struct color_convert *impl_from_IPropertyStore(IPropertyStore *iface)
{
    return CONTAINING_RECORD(iface, struct color_convert, IPropertyStore_iface);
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
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_GetAt(IPropertyStore *iface, DWORD index, PROPERTYKEY *key)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_GetValue(IPropertyStore *iface, REFPROPERTYKEY key, PROPVARIANT *value)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_SetValue(IPropertyStore *iface, REFPROPERTYKEY key, REFPROPVARIANT value)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI property_store_Commit(IPropertyStore *iface)
{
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

static HRESULT WINAPI color_converter_factory_CreateInstance(IClassFactory *iface, IUnknown *outer,
        REFIID riid, void **out)
{
    struct color_convert *impl;
    HRESULT hr;

    TRACE("outer %p, riid %s, out %p.\n", outer, debugstr_guid(riid), out);

    if (outer && !IsEqualGUID(riid, &IID_IUnknown))
        return CLASS_E_NOAGGREGATION;

    if (!(impl = calloc(1, sizeof(*impl))))
        return E_OUTOFMEMORY;

    impl->IUnknown_inner.lpVtbl = &unknown_vtbl;
    impl->IMFTransform_iface.lpVtbl = &transform_vtbl;
    impl->IMediaObject_iface.lpVtbl = &media_object_vtbl;
    impl->IPropertyBag_iface.lpVtbl = &property_bag_vtbl;
    impl->IPropertyStore_iface.lpVtbl = &property_store_vtbl;
    impl->refcount = 1;
    impl->outer = outer ? outer : &impl->IUnknown_inner;
    InitializeCriticalSection(&impl->cs);
    impl->input_info.cbAlignment = 1;
    impl->output_info.cbAlignment = 1;

    if (outer)
    {
        *out = &impl->IUnknown_inner;
        return S_OK;
    }

    hr = IUnknown_QueryInterface(&impl->IUnknown_inner, riid, out);
    IUnknown_Release(&impl->IUnknown_inner);
    return hr;
}

static HRESULT WINAPI class_factory_QueryInterface(IClassFactory *iface, REFIID riid, void **out)
{
    *out = IsEqualGUID(riid, &IID_IClassFactory) || IsEqualGUID(riid, &IID_IUnknown) ? iface : NULL;
    return *out ? S_OK : E_NOINTERFACE;
}
static ULONG WINAPI class_factory_AddRef(IClassFactory *iface)
{
    return 2;
}
static ULONG WINAPI class_factory_Release(IClassFactory *iface)
{
    return 1;
}
static HRESULT WINAPI class_factory_LockServer(IClassFactory *iface, BOOL dolock)
{
    return S_OK;
}

static const IClassFactoryVtbl color_converter_factory_vtbl =
{
    class_factory_QueryInterface,
    class_factory_AddRef,
    class_factory_Release,
    color_converter_factory_CreateInstance,
    class_factory_LockServer,
};

static IClassFactory color_converter_factory = {&color_converter_factory_vtbl};

/***********************************************************************
 *              DllGetClassObject (colorcnv.@)
 */
HRESULT WINAPI DllGetClassObject(REFCLSID clsid, REFIID riid, void **out)
{
    if (IsEqualGUID(clsid, &CLSID_CColorConvertDMO))
        return IClassFactory_QueryInterface(&color_converter_factory, riid, out);

    *out = NULL;
    FIXME("Unknown clsid %s.\n", debugstr_guid(clsid));
    return CLASS_E_CLASSNOTAVAILABLE;
}

/***********************************************************************
 *              DllRegisterServer (colorcnv.@)
 */
HRESULT WINAPI DllRegisterServer(void)
{
    MFT_REGISTER_TYPE_INFO color_converter_mft_inputs[] =
    {
        {MFMediaType_Video, MFVideoFormat_YV12},
        {MFMediaType_Video, MFVideoFormat_YUY2},
        {MFMediaType_Video, MFVideoFormat_UYVY},
        {MFMediaType_Video, MFVideoFormat_AYUV},
        {MFMediaType_Video, MFVideoFormat_NV12},
        {MFMediaType_Video, DMOVideoFormat_RGB32},
        {MFMediaType_Video, DMOVideoFormat_RGB565},
        {MFMediaType_Video, MFVideoFormat_I420},
        {MFMediaType_Video, MFVideoFormat_IYUV},
        {MFMediaType_Video, MFVideoFormat_YVYU},
        {MFMediaType_Video, DMOVideoFormat_RGB24},
        {MFMediaType_Video, DMOVideoFormat_RGB555},
        {MFMediaType_Video, DMOVideoFormat_RGB8},
        {MFMediaType_Video, MEDIASUBTYPE_V216},
        {MFMediaType_Video, MEDIASUBTYPE_V410},
        {MFMediaType_Video, MFVideoFormat_NV11},
        {MFMediaType_Video, MFVideoFormat_Y41P},
        {MFMediaType_Video, MFVideoFormat_Y41T},
        {MFMediaType_Video, MFVideoFormat_Y42T},
        {MFMediaType_Video, MFVideoFormat_YVU9},
    };
    MFT_REGISTER_TYPE_INFO color_converter_mft_outputs[] =
    {
        {MFMediaType_Video, MFVideoFormat_YV12},
        {MFMediaType_Video, MFVideoFormat_YUY2},
        {MFMediaType_Video, MFVideoFormat_UYVY},
        {MFMediaType_Video, MFVideoFormat_AYUV},
        {MFMediaType_Video, MFVideoFormat_NV12},
        {MFMediaType_Video, DMOVideoFormat_RGB32},
        {MFMediaType_Video, DMOVideoFormat_RGB565},
        {MFMediaType_Video, MFVideoFormat_I420},
        {MFMediaType_Video, MFVideoFormat_IYUV},
        {MFMediaType_Video, MFVideoFormat_YVYU},
        {MFMediaType_Video, DMOVideoFormat_RGB24},
        {MFMediaType_Video, DMOVideoFormat_RGB555},
        {MFMediaType_Video, DMOVideoFormat_RGB8},
        {MFMediaType_Video, MEDIASUBTYPE_V216},
        {MFMediaType_Video, MEDIASUBTYPE_V410},
        {MFMediaType_Video, MFVideoFormat_NV11},
    };
    DMO_PARTIAL_MEDIATYPE color_converter_dmo_inputs[] =
    {
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_YV12},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_YUY2},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_UYVY},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_AYUV},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_NV12},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB32},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB565},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_I420},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_IYUV},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_YVYU},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB24},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB555},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB8},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_V216},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_V410},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_NV11},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_Y41P},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_Y41T},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_Y42T},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_YVU9},
    };
    DMO_PARTIAL_MEDIATYPE color_converter_dmo_outputs[] =
    {
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_YV12},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_YUY2},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_UYVY},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_AYUV},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_NV12},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB32},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB565},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_I420},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_IYUV},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_YVYU},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB24},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB555},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_RGB8},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_V216},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_V410},
        {.type = MEDIATYPE_Video, .subtype = MEDIASUBTYPE_NV11},
    };
    HRESULT hr;

    TRACE("\n");

    if (FAILED(hr = __wine_register_resources()))
        return hr;
    if (FAILED(hr = MFTRegister(CLSID_CColorConvertDMO, MFT_CATEGORY_VIDEO_EFFECT,
            (WCHAR *)L"Color Converter MFT", MFT_ENUM_FLAG_SYNCMFT,
            ARRAY_SIZE(color_converter_mft_inputs), color_converter_mft_inputs,
            ARRAY_SIZE(color_converter_mft_outputs), color_converter_mft_outputs, NULL)))
        return hr;
    if (FAILED(hr = DMORegister(L"Color Converter DMO", &CLSID_CColorConvertDMO, &DMOCATEGORY_VIDEO_EFFECT, 0,
            ARRAY_SIZE(color_converter_dmo_inputs), color_converter_dmo_inputs,
            ARRAY_SIZE(color_converter_dmo_outputs), color_converter_dmo_outputs)))
        return hr;

    return S_OK;
}

/***********************************************************************
 *              DllUnregisterServer (colorcnv.@)
 */
HRESULT WINAPI DllUnregisterServer(void)
{
    HRESULT hr;

    TRACE("\n");

    if (FAILED(hr = __wine_unregister_resources()))
        return hr;
    if (FAILED(hr = MFTUnregister(CLSID_CColorConvertDMO)))
        return hr;
    if (FAILED(hr = DMOUnregister(&CLSID_CColorConvertDMO, &DMOCATEGORY_VIDEO_EFFECT)))
        return hr;

    return S_OK;
}
