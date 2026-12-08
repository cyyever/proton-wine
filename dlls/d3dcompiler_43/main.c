/*
 * Direct3D shader compiler initialization, adapted from WineD3D.
 *
 * Copyright 2002-2003 The wine-d3d team
 * Copyright 2002-2003 Raphael Junqueira
 * Copyright 2004      Jason Edmeades
 * Copyright 2007-2008 Stefan Dösinger for CodeWeavers
 * Copyright 2009 Henri Verbeet for CodeWeavers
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

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "d3dcompiler_private.h"

WINE_DECLARE_DEBUG_CHANNEL(vkd3d);

static void vkd3d_log_callback(const char *fmt, va_list args)
{
    char buffer[1024];

    vsnprintf(buffer, sizeof(buffer), fmt, args);
    __wine_dbg_output(buffer);
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, void *reserved)
{
    const char *level;

    if (reason != DLL_PROCESS_ATTACH) return TRUE;
    DisableThreadLibraryCalls(instance);

    if (TRACE_ON(vkd3d)) level = "trace";
    else if (WARN_ON(vkd3d)) level = "warn";
    else if (FIXME_ON(vkd3d)) level = "fixme";
    else if (ERR_ON(vkd3d)) level = "err";
    else level = "none";

    if (!getenv("VKD3D_DEBUG")) _putenv_s("VKD3D_DEBUG", level);
    if (!getenv("VKD3D_SHADER_DEBUG")) _putenv_s("VKD3D_SHADER_DEBUG", level);
    vkd3d_shader_set_log_callback(vkd3d_log_callback);
    return TRUE;
}
