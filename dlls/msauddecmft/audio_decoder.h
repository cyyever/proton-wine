/*
 * Shared winedmo-backed Audio Decoder MFT core (msauddecmft / wmadmod)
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

#ifndef __WINE_AUDIO_DECODER_H
#define __WINE_AUDIO_DECODER_H

#include <stddef.h>
#include <stdarg.h>
#include <stdlib.h>

#define COBJMACROS
#include "windef.h"
#include "winbase.h"

#include "ks.h"
#include "ksmedia.h"
#include "mfapi.h"
#include "mferror.h"
#include "mfidl.h"
#include "mfobjects.h"
#include "mftransform.h"
#include "wmcodecdsp.h"

#include "wine/winedmo.h"

extern const GUID MFAudioFormat_RAW_AAC;

struct audio_decoder;

struct winedmo_audio_mft_desc
{
    /* Either input_formats (WAVEFORMATEXTENSIBLE/HEAACWAVEINFO list) or input_subtypes (GUID list). */
    const WAVEFORMATEXTENSIBLE *input_formats;
    const GUID *const *input_subtypes;
    UINT input_type_count;

    BOOL aggregatable;
    BOOL downmix_stereo;
    BOOL fixed_stream_info;
    BOOL require_wma_attrs;
    BOOL strict_process_message;
    BOOL null_output_need_more;

    /* Optional extension hooks (used by wmadmod for IMediaObject / IPropertyBag / DMO_MEDIA_TYPE sync). */
    HRESULT (*query_interface)(struct audio_decoder *decoder, REFIID iid, void **out);
    HRESULT (*on_set_input_type)(struct audio_decoder *decoder, IMFMediaType *type);
    HRESULT (*on_set_output_type)(struct audio_decoder *decoder, IMFMediaType *type);
    void (*cleanup)(struct audio_decoder *decoder);
};

struct audio_decoder
{
    IUnknown IUnknown_inner;
    IMFTransform IMFTransform_iface;
    IUnknown *outer;
    LONG refcount;
    CRITICAL_SECTION cs;

    const struct winedmo_audio_mft_desc *desc;

    IMFMediaType *input_type;
    IMFMediaType *output_type;

    DWORD input_buf_size;
    DWORD output_buf_size;

    struct winedmo_decoder decoder;
};

void audio_decoder_init(struct audio_decoder *decoder, const struct winedmo_audio_mft_desc *desc,
        IUnknown *outer);
HRESULT audio_decoder_create(const struct winedmo_audio_mft_desc *desc, IUnknown *outer,
        REFIID riid, void **out);
HRESULT audio_decoder_create_from_wfx(const GUID *in_subtype, const WAVEFORMATEX *in_wfx, UINT32 in_cb_format,
        const GUID *out_subtype, const WAVEFORMATEX *out_wfx, UINT32 out_cb_format,
        struct winedmo_decoder *out_dec);

#endif /* __WINE_AUDIO_DECODER_H */
