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

#ifndef __WINE_VIDEO_TRANSFORM_H
#define __WINE_VIDEO_TRANSFORM_H

#include <stddef.h>
#include <stdarg.h>

#define COBJMACROS
#include "windef.h"
#include "winbase.h"

#include "d3d9.h"
#include "mfapi.h"
#include "mfidl.h"
#include "mfobjects.h"
#include "mftransform.h"

struct video_transform_desc
{
    const GUID *const *input_types;
    UINT input_type_count;
    const GUID *const *output_types;
    UINT output_type_count;
    BOOL is_video_processor;
    BOOL aggregatable;
    BOOL enable_dmo;
    BOOL enable_video_processor;
};

HRESULT video_transform_create(const struct video_transform_desc *desc, IUnknown *outer,
        REFIID riid, void **out);

#endif /* __WINE_VIDEO_TRANSFORM_H */
