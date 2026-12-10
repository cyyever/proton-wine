/*
 * Shared synchronous 1-in-1-out video transform (colorcnv / msvproc)
 *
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

#include <stdlib.h>
#include <string.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "video_transform.h"

#include "d3d11.h"
#include "dshow.h"
#include "mediaerr.h"
#include "mferror.h"
#include "propsys.h"

#include "wine/debug.h"
#include "wine/winedmo.h"
#include "wine/winedmo_com.h"

WINE_DEFAULT_DEBUG_CHANNEL(dmo);

static const GUID MF_XVP_PLAYBACK_MODE = { 0x3c5d293f, 0xad67, 0x4e29, { 0xaf, 0x12, 0xcf, 0x3e, 0x23, 0x8a, 0xcc, 0xe9 } };

struct video_transform
{
    IUnknown IUnknown_inner;
    IMFTransform IMFTransform_iface;
    IMediaObject IMediaObject_iface;
    IPropertyBag IPropertyBag_iface;
    IPropertyStore IPropertyStore_iface;
    IMFVideoProcessorControl IMFVideoProcessorControl_iface;
    IUnknown *outer;
    LONG refcount;
    CRITICAL_SECTION cs;

    const struct video_transform_desc *desc;

    IMFAttributes *attributes;
    IMFAttributes *output_attributes;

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

    IUnknown *device_manager;
    IMFVideoSampleAllocatorEx *allocator;
};

static HRESULT video_format_from_media_type(IMFMediaType *type, BOOL compute_default_stride,
        BOOL default_bottom_up, struct winedmo_video_format *fmt)
{
    UINT64 frame_size;
    UINT32 value;
    LONG stride;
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
    else if (compute_default_stride
            && SUCCEEDED(MFGetStrideForBitmapInfoHeader(fmt->subtype.Data1, fmt->width, &stride)))
        fmt->stride = default_bottom_up ? (INT32)stride : abs((INT32)stride);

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

static HRESULT try_create_converter(struct video_transform *impl)
{
    BOOL is_vp = impl->desc->is_video_processor;
    BOOL bottom_up = is_vp && !impl->device_manager;
    struct winedmo_video_format in_fmt, out_fmt;
    NTSTATUS status;
    HRESULT hr;

    winedmo_video_converter_destroy(&impl->converter);

    if (FAILED(hr = video_format_from_media_type(impl->input_type, is_vp, bottom_up, &in_fmt)))
        return hr;
    if (FAILED(hr = video_format_from_media_type(impl->output_type, is_vp, bottom_up, &out_fmt)))
        return hr;

    if ((status = winedmo_video_converter_create(&in_fmt, &out_fmt, &impl->converter)))
    {
        WARN("winedmo_video_converter_create failed, status %#lx\n", status);
        return MF_E_INVALIDMEDIATYPE;
    }

    return S_OK;
}

static void video_transform_clear_pending(struct video_transform *impl)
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

static HRESULT video_processor_init_allocator(struct video_transform *processor)
{
    IMFVideoSampleAllocatorEx *allocator;
    UINT32 count;
    HRESULT hr;

    if (processor->allocator)
        return S_OK;

    if (FAILED(hr = MFCreateVideoSampleAllocatorEx(&IID_IMFVideoSampleAllocatorEx, (void **)&allocator)))
        return hr;
    if (FAILED(IMFAttributes_GetUINT32(processor->attributes, &MF_SA_MINIMUM_OUTPUT_SAMPLE_COUNT, &count)))
        count = 2;
    if (FAILED(hr = IMFVideoSampleAllocatorEx_SetDirectXManager(allocator, processor->device_manager))
            || FAILED(hr = IMFVideoSampleAllocatorEx_InitializeSampleAllocatorEx(allocator, count, max(count + 2, 10),
            processor->output_attributes, processor->output_type)))
    {
        IMFVideoSampleAllocatorEx_Release(allocator);
        return hr;
    }

    processor->allocator = allocator;
    return S_OK;
}

static HRESULT video_processor_uninit_allocator(struct video_transform *processor)
{
    HRESULT hr;

    if (!processor->allocator)
        return S_OK;

    if (SUCCEEDED(hr = IMFVideoSampleAllocatorEx_UninitializeSampleAllocator(processor->allocator)))
        hr = IMFVideoSampleAllocatorEx_SetDirectXManager(processor->allocator, NULL);
    IMFVideoSampleAllocatorEx_Release(processor->allocator);
    processor->allocator = NULL;

    return hr;
}

static HRESULT video_processor_get_d3d11_resource(IMFSample *sample, ID3D11Resource **resource)
{
    IMFMediaBuffer *buffer;
    DWORD count;
    HRESULT hr;

    if (FAILED(IMFSample_GetBufferCount(sample, &count)) || count > 1)
        return E_FAIL;

    if (SUCCEEDED(hr = IMFSample_GetBufferByIndex(sample, 0, &buffer)))
    {
        IMFDXGIBuffer *dxgi_buffer;

        if (SUCCEEDED(hr = IMFMediaBuffer_QueryInterface(buffer, &IID_IMFDXGIBuffer, (void **)&dxgi_buffer)))
        {
            hr = IMFDXGIBuffer_GetResource(dxgi_buffer, &IID_ID3D11Resource, (void **)resource);
            IMFDXGIBuffer_Release(dxgi_buffer);
        }

        IMFMediaBuffer_Release(buffer);
    }

    return hr;
}

static HRESULT get_d3d11_video_device(ID3D11Resource *resource, ID3D11VideoDevice **video_device)
{
    ID3D11Device *device;
    HRESULT hr;

    ID3D11Resource_GetDevice(resource, &device);
    hr = ID3D11Device_QueryInterface(device, &IID_ID3D11VideoDevice, (void **)video_device);
    ID3D11Device_Release(device);
    return hr;
}

static HRESULT get_d3d11_video_context(ID3D11Resource *resource, ID3D11VideoContext **video_context)
{
    ID3D11DeviceContext *context;
    ID3D11Device *device;
    HRESULT hr;

    ID3D11Resource_GetDevice(resource, &device);
    ID3D11Device_GetImmediateContext(device, &context);
    hr = ID3D11DeviceContext_QueryInterface(context, &IID_ID3D11VideoContext, (void **)video_context);
    ID3D11DeviceContext_Release(context);
    ID3D11Device_Release(device);
    return hr;
}

static HRESULT create_video_processor_enumerator(ID3D11Resource *resource, UINT64 input_size, UINT64 output_size,
        ID3D11VideoDevice **video_device, ID3D11VideoProcessorEnumerator **enumerator)
{
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC enum_desc = {0};
    HRESULT hr;

    enum_desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    enum_desc.InputFrameRate.Denominator = 1;
    enum_desc.InputFrameRate.Numerator = 1;
    enum_desc.InputWidth = input_size >> 32;
    enum_desc.InputHeight = (UINT32)input_size;
    enum_desc.OutputFrameRate.Denominator = 1;
    enum_desc.OutputFrameRate.Numerator = 1;
    enum_desc.OutputWidth = output_size >> 32;
    enum_desc.OutputHeight = (UINT32)output_size;
    enum_desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

    if (FAILED(hr = get_d3d11_video_device(resource, video_device)))
        return hr;
    if (FAILED(hr = ID3D11VideoDevice_CreateVideoProcessorEnumerator(*video_device, &enum_desc, enumerator)))
    {
        ID3D11VideoDevice_Release(*video_device);
        *video_device = NULL;
    }

    return hr;
}

struct resource_desc
{
    GUID subtype;
    UINT64 frame_size;
};

static HRESULT init_d3d11_video_processor(const struct resource_desc *input_desc, ID3D11Resource *input,
        const struct resource_desc *output_desc, ID3D11Resource *output, ID3D11VideoProcessor **processor,
        ID3D11VideoProcessorInputView **input_view, ID3D11VideoProcessorOutputView **output_view)
{
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC output_view_desc = {0};
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input_view_desc = {0};
    ID3D11VideoProcessorEnumerator *enumerator;
    UINT input_flags = 0, output_flags = 0;
    ID3D11VideoDevice *device;
    HRESULT hr;

    *processor = NULL;
    *input_view = NULL;
    *output_view = NULL;

    input_view_desc.FourCC = input_desc->subtype.Data1;
    input_view_desc.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    output_view_desc.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;

    if (FAILED(hr = create_video_processor_enumerator(input, input_desc->frame_size,
            output_desc->frame_size, &device, &enumerator)))
        return hr;

    if (FAILED(hr = ID3D11VideoProcessorEnumerator_CheckVideoProcessorFormat(enumerator,
            input_desc->subtype.Data1, &input_flags))
            || FAILED(hr = ID3D11VideoProcessorEnumerator_CheckVideoProcessorFormat(enumerator,
            output_desc->subtype.Data1, &output_flags)))
        goto failed;
    if (!(input_flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)
            || !(output_flags & D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT))
    {
        hr = MF_E_INVALIDMEDIATYPE;
        goto failed;
    }

    if (FAILED(hr = ID3D11VideoDevice_CreateVideoProcessorInputView(device, input, enumerator,
            &input_view_desc, input_view)))
        goto failed;
    if (FAILED(hr = ID3D11VideoDevice_CreateVideoProcessorOutputView(device, output, enumerator,
            &output_view_desc, output_view)))
    {
        ID3D11VideoProcessorInputView_Release(*input_view);
        *input_view = NULL;
        goto failed;
    }

    if (FAILED(hr = ID3D11VideoDevice_CreateVideoProcessor(device, enumerator, 0, processor)))
    {
        ID3D11VideoProcessorOutputView_Release(*output_view);
        *output_view = NULL;
        ID3D11VideoProcessorInputView_Release(*input_view);
        *input_view = NULL;
        goto failed;
    }

failed:
    ID3D11VideoProcessorEnumerator_Release(enumerator);
    ID3D11VideoDevice_Release(device);
    return hr;
}

static HRESULT video_processor_process_output_d3d11(struct video_transform *processor,
        IMFSample *input_sample, IMFSample *output_sample)
{
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE color_space;
    D3D11_VIDEO_PROCESSOR_STREAM streams = {0};
    struct resource_desc input_desc, output_desc;
    ID3D11VideoProcessorOutputView *output_view;
    ID3D11VideoProcessorInputView *input_view;
    ID3D11VideoProcessor *video_processor;
    ID3D11VideoContext *video_context;
    ID3D11Resource *input, *output;
    MFVideoArea aperture;
    RECT rect = {0};
    LONGLONG time;
    UINT32 value;
    DWORD flags;
    HRESULT hr;

    if (FAILED(hr = IMFMediaType_GetUINT64(processor->input_type, &MF_MT_FRAME_SIZE, &input_desc.frame_size))
            || FAILED(hr = IMFMediaType_GetGUID(processor->input_type, &MF_MT_SUBTYPE, &input_desc.subtype))
            || FAILED(hr = IMFMediaType_GetUINT64(processor->output_type, &MF_MT_FRAME_SIZE, &output_desc.frame_size))
            || FAILED(hr = IMFMediaType_GetGUID(processor->output_type, &MF_MT_SUBTYPE, &output_desc.subtype)))
        return hr;

    if (FAILED(hr = video_processor_get_d3d11_resource(input_sample, &input)))
        return hr;
    if (FAILED(hr = video_processor_get_d3d11_resource(output_sample, &output)))
    {
        ID3D11Resource_Release(input);
        return hr;
    }

    if (FAILED(hr = get_d3d11_video_context(input, &video_context)))
        goto failed;
    if (FAILED(hr = init_d3d11_video_processor(&input_desc, input, &output_desc, output,
            &video_processor, &input_view, &output_view)))
    {
        ID3D11VideoContext_Release(video_context);
        goto failed;
    }

    streams.Enable = TRUE;
    streams.pInputSurface = input_view;

    if (SUCCEEDED(IMFMediaType_GetBlob(processor->input_type, &MF_MT_MINIMUM_DISPLAY_APERTURE, (BYTE *)&aperture, sizeof(aperture), NULL)))
    {
        rect.left = aperture.OffsetX.value;
        rect.top = aperture.OffsetY.value;
        rect.right = aperture.OffsetX.value + aperture.Area.cx;
        rect.bottom = aperture.OffsetY.value + aperture.Area.cy;
    }
    else
    {
        rect.left = 0;
        rect.top = 0;
        rect.right = (LONG)(input_desc.frame_size >> 32);
        rect.bottom = (LONG)(UINT32)input_desc.frame_size;
    }
    ID3D11VideoContext_VideoProcessorSetStreamSourceRect(video_context, video_processor, 0, TRUE, &rect);

    if (SUCCEEDED(IMFMediaType_GetBlob(processor->output_type, &MF_MT_MINIMUM_DISPLAY_APERTURE, (BYTE *)&aperture, sizeof(aperture), NULL)))
    {
        rect.left = aperture.OffsetX.value;
        rect.top = aperture.OffsetY.value;
        rect.right = aperture.OffsetX.value + aperture.Area.cx;
        rect.bottom = aperture.OffsetY.value + aperture.Area.cy;
    }
    else
    {
        rect.left = 0;
        rect.top = 0;
        rect.right = (LONG)(output_desc.frame_size >> 32);
        rect.bottom = (LONG)(UINT32)output_desc.frame_size;
    }
    ID3D11VideoContext_VideoProcessorSetStreamDestRect(video_context, video_processor, 0, TRUE, &rect);

    memset(&color_space, 0, sizeof(color_space));
    if (SUCCEEDED(IMFMediaType_GetUINT32(processor->input_type, &MF_MT_VIDEO_NOMINAL_RANGE, &value)))
        color_space.Nominal_Range = value == MFNominalRange_Wide ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235
                                                                 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    ID3D11VideoContext_VideoProcessorSetStreamColorSpace(video_context, video_processor, 0, &color_space);

    memset(&color_space, 0, sizeof(color_space));
    if (SUCCEEDED(IMFMediaType_GetUINT32(processor->output_type, &MF_MT_VIDEO_NOMINAL_RANGE, &value)))
        color_space.Nominal_Range = value == MFNominalRange_Wide ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235
                                                                 : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    ID3D11VideoContext_VideoProcessorSetOutputColorSpace(video_context, video_processor, &color_space);

    ID3D11VideoContext_VideoProcessorBlt(video_context, video_processor, output_view, 0, 1, &streams);

    IMFSample_CopyAllItems(input_sample, (IMFAttributes *)output_sample);
    if (SUCCEEDED(IMFSample_GetSampleDuration(input_sample, &time)))
        IMFSample_SetSampleDuration(output_sample, time);
    if (SUCCEEDED(IMFSample_GetSampleTime(input_sample, &time)))
        IMFSample_SetSampleTime(output_sample, time);
    if (SUCCEEDED(IMFSample_GetSampleFlags(input_sample, &flags)))
        IMFSample_SetSampleFlags(output_sample, flags);

    ID3D11VideoProcessorOutputView_Release(output_view);
    ID3D11VideoProcessorInputView_Release(input_view);
    ID3D11VideoProcessor_Release(video_processor);
    ID3D11VideoContext_Release(video_context);

failed:
    ID3D11Resource_Release(output);
    ID3D11Resource_Release(input);
    return hr;
}

static HRESULT video_transform_process_output_sw(struct video_transform *impl,
        IMFSample *input_sample, IMFSample *output_sample)
{
    IMFMediaBuffer *src_buf = NULL, *dst_buf = NULL;
    BYTE *src_data = NULL, *dst_data = NULL;
    DWORD src_max = 0, src_len = 0, dst_max = 0;
    LONGLONG sample_time, sample_dur;
    DWORD sample_flags;
    NTSTATUS ntstatus;
    HRESULT hr;

    if (FAILED(hr = IMFSample_ConvertToContiguousBuffer(input_sample, &src_buf)))
        return hr;
    if (FAILED(hr = IMFSample_GetBufferByIndex(output_sample, 0, &dst_buf)))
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

    IMFSample_CopyAllItems(input_sample, (IMFAttributes *)output_sample);
    if (SUCCEEDED(IMFSample_GetSampleTime(input_sample, &sample_time)))
        IMFSample_SetSampleTime(output_sample, sample_time);
    if (SUCCEEDED(IMFSample_GetSampleDuration(input_sample, &sample_dur)))
        IMFSample_SetSampleDuration(output_sample, sample_dur);
    if (SUCCEEDED(IMFSample_GetSampleFlags(input_sample, &sample_flags)))
        IMFSample_SetSampleFlags(output_sample, sample_flags);

    hr = S_OK;

done:
    if (dst_buf) IMFMediaBuffer_Release(dst_buf);
    if (src_buf) IMFMediaBuffer_Release(src_buf);
    return hr;
}

static inline struct video_transform *impl_from_IUnknown(IUnknown *iface)
{
    return CONTAINING_RECORD(iface, struct video_transform, IUnknown_inner);
}

static HRESULT WINAPI unknown_QueryInterface(IUnknown *iface, REFIID iid, void **out)
{
    struct video_transform *impl = impl_from_IUnknown(iface);

    TRACE("iface %p, iid %s, out %p.\n", iface, debugstr_guid(iid), out);

    if (IsEqualGUID(iid, &IID_IUnknown))
        *out = &impl->IUnknown_inner;
    else if (IsEqualGUID(iid, &IID_IMFTransform))
        *out = &impl->IMFTransform_iface;
    else if (IsEqualGUID(iid, &IID_IMediaObject) && impl->desc->enable_dmo)
        *out = &impl->IMediaObject_iface;
    else if (IsEqualIID(iid, &IID_IPropertyBag) && impl->desc->enable_dmo)
        *out = &impl->IPropertyBag_iface;
    else if (IsEqualIID(iid, &IID_IPropertyStore) && impl->desc->enable_dmo)
        *out = &impl->IPropertyStore_iface;
    else if (IsEqualGUID(iid, &IID_IMFVideoProcessorControl) && impl->desc->enable_video_processor)
        *out = &impl->IMFVideoProcessorControl_iface;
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
    struct video_transform *impl = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedIncrement(&impl->refcount);

    TRACE("iface %p increasing refcount to %lu.\n", iface, refcount);
    return refcount;
}

static ULONG WINAPI unknown_Release(IUnknown *iface)
{
    struct video_transform *impl = impl_from_IUnknown(iface);
    ULONG refcount = InterlockedDecrement(&impl->refcount);

    TRACE("iface %p decreasing refcount to %lu.\n", iface, refcount);

    if (!refcount)
    {
        video_transform_clear_pending(impl);
        if (impl->desc->enable_video_processor)
        {
            video_processor_uninit_allocator(impl);
            if (impl->device_manager)
                IUnknown_Release(impl->device_manager);
        }
        winedmo_video_converter_destroy(&impl->converter);
        if (impl->input_type)
            IMFMediaType_Release(impl->input_type);
        if (impl->output_type)
            IMFMediaType_Release(impl->output_type);
        if (impl->attributes)
            IMFAttributes_Release(impl->attributes);
        if (impl->output_attributes)
            IMFAttributes_Release(impl->output_attributes);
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

static struct video_transform *impl_from_IMFTransform(IMFTransform *iface)
{
    return CONTAINING_RECORD(iface, struct video_transform, IMFTransform_iface);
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

static HRESULT transform_GetInputStreamInfo_locked(struct video_transform *impl, DWORD id,
        MFT_INPUT_STREAM_INFO *info)
{
    if (impl->desc->is_video_processor)
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        *info = impl->input_info;
        return S_OK;
    }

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
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetInputStreamInfo_locked(impl, id, info);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetOutputStreamInfo_locked(struct video_transform *impl, DWORD id,
        MFT_OUTPUT_STREAM_INFO *info)
{
    if (impl->desc->is_video_processor)
    {
        if (id) return MF_E_INVALIDSTREAMNUMBER;
        *info = impl->output_info;
        return S_OK;
    }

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
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetOutputStreamInfo_locked(impl, id, info);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI transform_GetAttributes(IMFTransform *iface, IMFAttributes **attributes)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);

    if (!impl->attributes)
        return E_NOTIMPL;
    if (!attributes)
        return E_POINTER;
    IMFAttributes_AddRef((*attributes = impl->attributes));
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_GetOutputStreamAttributes(IMFTransform *iface, DWORD id, IMFAttributes **attributes)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);

    if (!impl->output_attributes)
        return E_NOTIMPL;
    if (!attributes)
        return E_POINTER;
    if (id)
        return MF_E_INVALIDSTREAMNUMBER;
    IMFAttributes_AddRef((*attributes = impl->output_attributes));
    return S_OK;
}

static HRESULT WINAPI transform_DeleteInputStream(IMFTransform *iface, DWORD id)
{
    return E_NOTIMPL;
}

static HRESULT WINAPI transform_AddInputStreams(IMFTransform *iface, DWORD streams, DWORD *ids)
{
    return E_NOTIMPL;
}

static HRESULT create_available_video_type(const GUID *subtype, BOOL fixed_independent,
        const UINT64 *frame_size, IMFMediaType **type)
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
    if (fixed_independent)
    {
        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_FIXED_SIZE_SAMPLES, 1)))
            goto done;
        if (FAILED(hr = IMFMediaType_SetUINT32(media_type, &MF_MT_ALL_SAMPLES_INDEPENDENT, 1)))
            goto done;
    }
    if (frame_size && FAILED(hr = IMFMediaType_SetUINT64(media_type, &MF_MT_FRAME_SIZE, *frame_size)))
        goto done;

    IMFMediaType_AddRef((*type = media_type));

done:
    IMFMediaType_Release(media_type);
    return hr;
}

static HRESULT WINAPI transform_GetInputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);

    *type = NULL;
    if (index >= impl->desc->input_type_count)
        return MF_E_NO_MORE_TYPES;

    return create_available_video_type(impl->desc->input_types[index], !impl->desc->is_video_processor,
            NULL, type);
}

static HRESULT transform_GetOutputAvailableType_locked(struct video_transform *impl, DWORD id, DWORD index,
        IMFMediaType **type)
{
    UINT64 frame_size;
    GUID subtype;
    HRESULT hr;

    *type = NULL;

    if (!impl->desc->is_video_processor)
    {
        if (index >= impl->desc->output_type_count)
            return MF_E_NO_MORE_TYPES;
        return create_available_video_type(impl->desc->output_types[index], TRUE, NULL, type);
    }

    if (!impl->input_type)
        return MF_E_NO_MORE_TYPES;

    if (FAILED(hr = IMFMediaType_GetGUID(impl->input_type, &MF_MT_SUBTYPE, &subtype))
            || FAILED(hr = IMFMediaType_GetUINT64(impl->input_type, &MF_MT_FRAME_SIZE, &frame_size)))
        return hr;

    if (index > impl->desc->output_type_count)
        return MF_E_NO_MORE_TYPES;
    if (index > 0)
        subtype = *impl->desc->output_types[index - 1];

    return create_available_video_type(&subtype, FALSE, &frame_size, type);
}

static HRESULT WINAPI transform_GetOutputAvailableType(IMFTransform *iface, DWORD id, DWORD index,
        IMFMediaType **type)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetOutputAvailableType_locked(impl, id, index, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT video_transform_set_media_type_locked(struct video_transform *impl, BOOL is_output,
        IMFMediaType *type, DWORD flags)
{
    IMFMediaType **slot = is_output ? &impl->output_type : &impl->input_type;
    IMFMediaType *other = is_output ? impl->input_type : impl->output_type;
    const GUID *const *allowed = is_output ? impl->desc->output_types : impl->desc->input_types;
    UINT allowed_count = is_output ? impl->desc->output_type_count : impl->desc->input_type_count;
    DWORD *cb_size = is_output ? &impl->output_info.cbSize : &impl->input_info.cbSize;
    GUID major, subtype;
    UINT64 frame_size;
    UINT32 stride;
    HRESULT hr = S_OK;
    ULONG i;

    if (!type)
    {
        video_transform_clear_pending(impl);
        if (*slot)
        {
            IMFMediaType_Release(*slot);
            *slot = NULL;
        }
        winedmo_video_converter_destroy(&impl->converter);
        return S_OK;
    }

    if (impl->desc->is_video_processor)
    {
        if (FAILED(IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major))
                || !IsEqualGUID(&major, &MFMediaType_Video))
            return E_INVALIDARG;
        if (FAILED(IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
            return MF_E_INVALIDMEDIATYPE;
        if (FAILED(hr = IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)))
            return hr;
    }
    else
    {
        if (FAILED(IMFMediaType_GetGUID(type, &MF_MT_MAJOR_TYPE, &major))
                || FAILED(IMFMediaType_GetGUID(type, &MF_MT_SUBTYPE, &subtype)))
            return MF_E_ATTRIBUTENOTFOUND;
        if (!IsEqualGUID(&major, &MFMediaType_Video)
                || FAILED(IMFMediaType_GetUINT64(type, &MF_MT_FRAME_SIZE, &frame_size)))
            return E_INVALIDARG;
    }

    for (i = 0; i < allowed_count; ++i)
        if (IsEqualGUID(&subtype, allowed[i]))
            break;
    if (i == allowed_count)
        return MF_E_INVALIDMEDIATYPE;
    if (flags & MFT_SET_TYPE_TEST_ONLY)
        return S_OK;

    if (impl->desc->is_video_processor)
    {
        if (is_output && FAILED(hr = video_processor_uninit_allocator(impl)))
            return hr;

        if (*slot)
            IMFMediaType_Release(*slot);
        IMFMediaType_AddRef((*slot = type));
    }
    else
    {
        if (!*slot && FAILED(hr = MFCreateMediaType(slot)))
            return hr;

        if (FAILED(hr = IMFMediaType_CopyAllItems(type, (IMFAttributes *)*slot)))
        {
            IMFMediaType_Release(*slot);
            *slot = NULL;
            return hr;
        }
        if (FAILED(IMFMediaType_GetUINT32(*slot, &MF_MT_DEFAULT_STRIDE, &stride)))
        {
            if (FAILED(hr = MFGetStrideForBitmapInfoHeader(subtype.Data1, (UINT32)(frame_size >> 32), (LONG *)&stride))
                    || FAILED(hr = IMFMediaType_SetUINT32(*slot, &MF_MT_DEFAULT_STRIDE, abs((INT32)stride))))
            {
                IMFMediaType_Release(*slot);
                *slot = NULL;
                return hr;
            }
        }
    }

    if (other && FAILED(hr = try_create_converter(impl)))
    {
        IMFMediaType_Release(*slot);
        *slot = NULL;
    }

    if (FAILED(hr) || FAILED(MFCalculateImageSize(&subtype, (UINT32)(frame_size >> 32), (UINT32)frame_size,
            (UINT32 *)cb_size)))
        *cb_size = 0;

    return hr;
}

static HRESULT WINAPI transform_SetInputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&impl->cs);
    hr = video_transform_set_media_type_locked(impl, FALSE, type, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI transform_SetOutputType(IMFTransform *iface, DWORD id, IMFMediaType *type, DWORD flags)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, type %p, flags %#lx.\n", iface, id, type, flags);

    EnterCriticalSection(&impl->cs);
    hr = video_transform_set_media_type_locked(impl, TRUE, type, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT video_transform_get_current_type_locked(IMFMediaType *current, DWORD id, IMFMediaType **type)
{
    HRESULT hr;

    if (id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!current)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    if (FAILED(hr = MFCreateMediaType(type)))
        return hr;
    if (FAILED(hr = IMFMediaType_CopyAllItems(current, (IMFAttributes *)*type)))
    {
        IMFMediaType_Release(*type);
        *type = NULL;
    }
    return hr;
}

static HRESULT WINAPI transform_GetInputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = video_transform_get_current_type_locked(impl->input_type, id, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI transform_GetOutputCurrentType(IMFTransform *iface, DWORD id, IMFMediaType **type)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = video_transform_get_current_type_locked(impl->output_type, id, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetInputStatus_locked(struct video_transform *impl, DWORD id, DWORD *flags)
{
    if (!impl->desc->is_video_processor && id != 0)
        return MF_E_INVALIDSTREAMNUMBER;
    if (!impl->input_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    *flags = impl->input_sample ? 0 : MFT_INPUT_STATUS_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI transform_GetInputStatus(IMFTransform *iface, DWORD id, DWORD *flags)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = transform_GetInputStatus_locked(impl, id, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_GetOutputStatus_locked(struct video_transform *impl, DWORD *flags)
{
    if (!impl->output_type)
        return MF_E_TRANSFORM_TYPE_NOT_SET;
    *flags = impl->input_sample ? MFT_OUTPUT_STATUS_SAMPLE_READY : 0;
    return S_OK;
}

static HRESULT WINAPI transform_GetOutputStatus(IMFTransform *iface, DWORD *flags)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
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

static HRESULT transform_ProcessMessage_locked(struct video_transform *impl, MFT_MESSAGE_TYPE message,
        ULONG_PTR param)
{
    HRESULT hr;

    switch (message)
    {
    case MFT_MESSAGE_SET_D3D_MANAGER:
        if (!impl->desc->enable_video_processor)
            return S_OK;
        if (FAILED(hr = video_processor_uninit_allocator(impl)))
            return hr;
        if (impl->device_manager)
        {
            impl->output_info.dwFlags &= ~MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
            IUnknown_Release(impl->device_manager);
        }
        if ((impl->device_manager = (IUnknown *)param))
        {
            IUnknown_AddRef(impl->device_manager);
            impl->output_info.dwFlags |= MFT_OUTPUT_STREAM_PROVIDES_SAMPLES;
        }
        if (impl->input_type && impl->output_type)
            try_create_converter(impl);
        return S_OK;

    case MFT_MESSAGE_COMMAND_FLUSH:
        video_transform_clear_pending(impl);
        return S_OK;

    default:
        return S_OK;
    }
}

static HRESULT WINAPI transform_ProcessMessage(IMFTransform *iface, MFT_MESSAGE_TYPE message, ULONG_PTR param)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, message %#x, param %#Ix.\n", iface, message, param);

    EnterCriticalSection(&impl->cs);
    hr = transform_ProcessMessage_locked(impl, message, param);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_ProcessInput_locked(struct video_transform *impl, DWORD id, IMFSample *sample, DWORD flags)
{
    if (!impl->desc->is_video_processor && id != 0)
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
    struct video_transform *impl = impl_from_IMFTransform(iface);
    HRESULT hr;

    TRACE("iface %p, id %#lx, sample %p, flags %#lx.\n", iface, id, sample, flags);

    EnterCriticalSection(&impl->cs);
    hr = transform_ProcessInput_locked(impl, id, sample, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT transform_ProcessOutput_locked(struct video_transform *impl, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    IMFSample *output_sample, *input_sample;
    BOOL playback_mode, provide_samples;
    HRESULT hr;

    if (count != 1 || !samples || !status)
        return E_INVALIDARG;
    if (!impl->converter.handle)
        return MF_E_TRANSFORM_TYPE_NOT_SET;

    *status = samples->dwStatus = 0;

    if (!impl->desc->enable_video_processor)
    {
        if (!samples->pSample)
            return E_INVALIDARG;
        if (!(input_sample = impl->input_sample))
            return MF_E_TRANSFORM_NEED_MORE_INPUT;
        impl->input_sample = NULL;

        hr = video_transform_process_output_sw(impl, input_sample, samples->pSample);
        IMFSample_Release(input_sample);
        return hr;
    }

    if (!(input_sample = impl->input_sample))
        return MF_E_TRANSFORM_NEED_MORE_INPUT;
    impl->input_sample = NULL;

    if (FAILED(IMFAttributes_GetUINT32(impl->attributes, &MF_XVP_PLAYBACK_MODE, (UINT32 *)&playback_mode)))
        playback_mode = FALSE;

    provide_samples = (impl->output_info.dwFlags & MFT_OUTPUT_STREAM_PROVIDES_SAMPLES) && !playback_mode;

    if (provide_samples)
    {
        if (FAILED(hr = video_processor_init_allocator(impl))
                || FAILED(hr = IMFVideoSampleAllocatorEx_AllocateSample(impl->allocator, &output_sample)))
        {
            IMFSample_Release(input_sample);
            return hr;
        }
    }
    else
    {
        if (!(output_sample = samples->pSample))
        {
            IMFSample_Release(input_sample);
            return E_INVALIDARG;
        }
        IMFSample_AddRef(output_sample);
    }

    if (FAILED(hr = video_processor_process_output_d3d11(impl, input_sample, output_sample)))
        hr = video_transform_process_output_sw(impl, input_sample, output_sample);

    if (SUCCEEDED(hr) && provide_samples)
    {
        samples->pSample = output_sample;
        IMFSample_AddRef(output_sample);
    }

    IMFSample_Release(output_sample);
    IMFSample_Release(input_sample);
    return hr;
}

static HRESULT WINAPI transform_ProcessOutput(IMFTransform *iface, DWORD flags, DWORD count,
        MFT_OUTPUT_DATA_BUFFER *samples, DWORD *status)
{
    struct video_transform *impl = impl_from_IMFTransform(iface);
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

static inline struct video_transform *impl_from_IMediaObject(IMediaObject *iface)
{
    return CONTAINING_RECORD(iface, struct video_transform, IMediaObject_iface);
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
    struct video_transform *impl = impl_from_IMediaObject(iface);

    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= impl->desc->input_type_count) return DMO_E_NO_MORE_ITEMS;
    if (type)
    {
        memset(type, 0, sizeof(*type));
        type->majortype = MEDIATYPE_Video;
        type->subtype = *impl->desc->input_types[type_index];
    }
    return S_OK;
}

static HRESULT WINAPI media_object_GetOutputType(IMediaObject *iface, DWORD index, DWORD type_index,
        DMO_MEDIA_TYPE *type)
{
    struct video_transform *impl = impl_from_IMediaObject(iface);

    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (type_index >= impl->desc->output_type_count) return DMO_E_NO_MORE_ITEMS;
    if (type)
    {
        memset(type, 0, sizeof(*type));
        type->majortype = MEDIATYPE_Video;
        type->subtype = *impl->desc->output_types[type_index];
    }
    return S_OK;
}

static HRESULT dmo_set_video_type(struct video_transform *impl, BOOL is_output,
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

static HRESULT media_object_get_current_type_locked(IMFMediaType *current, DWORD index, DMO_MEDIA_TYPE *type)
{
    AM_MEDIA_TYPE *am_type;
    HRESULT hr;

    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!type) return E_POINTER;
    if (!current) return DMO_E_TYPE_NOT_SET;
    if (FAILED(hr = MFCreateAMMediaTypeFromMFMediaType(current, FORMAT_VideoInfo2, &am_type)))
        return hr;
    *type = *(DMO_MEDIA_TYPE *)am_type;
    CoTaskMemFree(am_type);
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct video_transform *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_get_current_type_locked(impl->input_type, index, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI media_object_GetOutputCurrentType(IMediaObject *iface, DWORD index, DMO_MEDIA_TYPE *type)
{
    struct video_transform *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_get_current_type_locked(impl->output_type, index, type);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_GetInputSizeInfo_locked(struct video_transform *impl, DWORD index, DWORD *size,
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
    struct video_transform *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetInputSizeInfo_locked(impl, index, size, lookahead, alignment);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_GetOutputSizeInfo_locked(struct video_transform *impl, DWORD index, DWORD *size,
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
    struct video_transform *impl = impl_from_IMediaObject(iface);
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
    struct video_transform *impl = impl_from_IMediaObject(iface);

    EnterCriticalSection(&impl->cs);
    video_transform_clear_pending(impl);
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

static HRESULT media_object_GetInputStatus_locked(struct video_transform *impl, DWORD index, DWORD *flags)
{
    if (index != 0) return DMO_E_INVALIDSTREAMINDEX;
    if (!flags) return E_POINTER;
    if (!impl->input_type || !impl->output_type) return DMO_E_TYPE_NOT_SET;
    *flags = impl->dmo_input_buffer ? 0 : DMO_INPUT_STATUSF_ACCEPT_DATA;
    return S_OK;
}

static HRESULT WINAPI media_object_GetInputStatus(IMediaObject *iface, DWORD index, DWORD *flags)
{
    struct video_transform *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_GetInputStatus_locked(impl, index, flags);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_ProcessInput_locked(struct video_transform *impl, DWORD index,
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
    struct video_transform *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_ProcessInput_locked(impl, index, buffer, flags, timestamp, timelength);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT media_object_ProcessOutput_locked(struct video_transform *impl, DWORD flags, DWORD count,
        DMO_OUTPUT_DATA_BUFFER *buffers, DWORD *status)
{
    BYTE *src_data = NULL, *dst_data = NULL;
    DWORD src_len = 0, src_max = 0, dst_max = 0;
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

    if (FAILED(hr = IMediaBuffer_GetBufferAndLength(in_buf, &src_data, &src_len)) ||
        FAILED(hr = IMediaBuffer_GetMaxLength(in_buf, &src_max)) ||
        FAILED(hr = IMediaBuffer_GetBufferAndLength(buffers[0].pBuffer, &dst_data, NULL)) ||
        FAILED(hr = IMediaBuffer_GetMaxLength(buffers[0].pBuffer, &dst_max)))
    {
        IMediaBuffer_Release(in_buf);
        return hr;
    }
    if (!src_len) src_len = src_max;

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
    struct video_transform *impl = impl_from_IMediaObject(iface);
    HRESULT hr;

    EnterCriticalSection(&impl->cs);
    hr = media_object_ProcessOutput_locked(impl, flags, count, buffers, status);
    LeaveCriticalSection(&impl->cs);
    return hr;
}

static HRESULT WINAPI media_object_Lock(IMediaObject *iface, LONG lock)
{
    struct video_transform *impl = impl_from_IMediaObject(iface);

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

WINEDMO_DEFINE_PROPERTY_BAG_STUB(video_transform, IPropertyBag_iface, outer);
WINEDMO_DEFINE_PROPERTY_STORE_STUB(video_transform, IPropertyStore_iface, outer);

static struct video_transform *impl_from_IMFVideoProcessorControl(IMFVideoProcessorControl *iface)
{
    return CONTAINING_RECORD(iface, struct video_transform, IMFVideoProcessorControl_iface);
}

static HRESULT WINAPI video_processor_control_QueryInterface(IMFVideoProcessorControl *iface, REFIID iid, void **out)
{
    return IUnknown_QueryInterface(impl_from_IMFVideoProcessorControl(iface)->outer, iid, out);
}

static ULONG WINAPI video_processor_control_AddRef(IMFVideoProcessorControl *iface)
{
    return IUnknown_AddRef(impl_from_IMFVideoProcessorControl(iface)->outer);
}

static ULONG WINAPI video_processor_control_Release(IMFVideoProcessorControl *iface)
{
    return IUnknown_Release(impl_from_IMFVideoProcessorControl(iface)->outer);
}

static HRESULT WINAPI video_processor_control_SetBorderColor(IMFVideoProcessorControl *iface, MFARGB *color)
{
    return S_OK;
}

static HRESULT WINAPI video_processor_control_SetSourceRectangle(IMFVideoProcessorControl *iface, RECT *rect)
{
    return S_OK;
}

static HRESULT WINAPI video_processor_control_SetDestinationRectangle(IMFVideoProcessorControl *iface, RECT *rect)
{
    return S_OK;
}

static HRESULT WINAPI video_processor_control_SetMirror(IMFVideoProcessorControl *iface, MF_VIDEO_PROCESSOR_MIRROR mirror)
{
    return S_OK;
}

static HRESULT WINAPI video_processor_control_SetRotation(IMFVideoProcessorControl *iface, MF_VIDEO_PROCESSOR_ROTATION rotation)
{
    return S_OK;
}

static HRESULT WINAPI video_processor_control_SetConstrictionSize(IMFVideoProcessorControl *iface, SIZE *size)
{
    return S_OK;
}

static const IMFVideoProcessorControlVtbl video_processor_control_vtbl =
{
    video_processor_control_QueryInterface,
    video_processor_control_AddRef,
    video_processor_control_Release,
    video_processor_control_SetBorderColor,
    video_processor_control_SetSourceRectangle,
    video_processor_control_SetDestinationRectangle,
    video_processor_control_SetMirror,
    video_processor_control_SetRotation,
    video_processor_control_SetConstrictionSize,
};

HRESULT video_transform_create(const struct video_transform_desc *desc, IUnknown *outer,
        REFIID riid, void **out)
{
    struct video_transform *impl;
    HRESULT hr;

    TRACE("desc %p, outer %p, riid %s, out %p.\n", desc, outer, debugstr_guid(riid), out);

    if (outer && (!desc->aggregatable || !IsEqualGUID(riid, &IID_IUnknown)))
        return CLASS_E_NOAGGREGATION;

    if (!(impl = calloc(1, sizeof(*impl))))
        return E_OUTOFMEMORY;

    impl->desc = desc;
    impl->IUnknown_inner.lpVtbl = &unknown_vtbl;
    impl->IMFTransform_iface.lpVtbl = &transform_vtbl;
    if (desc->enable_dmo)
    {
        impl->IMediaObject_iface.lpVtbl = &media_object_vtbl;
        impl->IPropertyBag_iface.lpVtbl = &property_bag_vtbl;
        impl->IPropertyStore_iface.lpVtbl = &property_store_vtbl;
    }
    if (desc->enable_video_processor)
        impl->IMFVideoProcessorControl_iface.lpVtbl = &video_processor_control_vtbl;

    impl->refcount = 1;
    impl->outer = outer ? outer : &impl->IUnknown_inner;
    InitializeCriticalSection(&impl->cs);

    if (desc->enable_video_processor)
    {
        if (FAILED(hr = MFCreateAttributes(&impl->attributes, 0)))
            goto failed;
        if (FAILED(hr = IMFAttributes_SetUINT32(impl->attributes, &MF_SA_D3D11_AWARE, TRUE)))
            goto failed;
        if (FAILED(hr = IMFAttributes_SetUINT32(impl->attributes, &MF_SA_D3D_AWARE, TRUE)))
            goto failed;
        if (FAILED(hr = MFCreateAttributes(&impl->output_attributes, 0)))
            goto failed;
    }
    else
    {
        impl->input_info.cbAlignment = 1;
        impl->output_info.cbAlignment = 1;
    }

    if (outer)
    {
        *out = &impl->IUnknown_inner;
        return S_OK;
    }

    hr = IUnknown_QueryInterface(&impl->IUnknown_inner, riid, out);
    IUnknown_Release(&impl->IUnknown_inner);
    return hr;

failed:
    if (impl->output_attributes)
        IMFAttributes_Release(impl->output_attributes);
    if (impl->attributes)
        IMFAttributes_Release(impl->attributes);
    DeleteCriticalSection(&impl->cs);
    free(impl);
    return hr;
}
