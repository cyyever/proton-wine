/* Avrt dll implementation
 *
 * Copyright (C) 2009 Maarten Lankhorst
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include <stdarg.h>
#include <stdlib.h>
#include <wchar.h>

#include "windef.h"
#include "winbase.h"
#include "winnls.h"
#include "wine/debug.h"
#include "avrt.h"

WINE_DEFAULT_DEBUG_CHANNEL(avrt);

static inline WCHAR *strdupAW(const char *src)
{
    int len;
    WCHAR *dst;
    if (!src) return NULL;
    len = MultiByteToWideChar(CP_ACP, 0, src, -1, NULL, 0);
    if ((dst = malloc(len * sizeof(*dst)))) MultiByteToWideChar(CP_ACP, 0, src, -1, dst, len);
    return dst;
}

HANDLE WINAPI AvSetMmThreadCharacteristicsA(const char *name, DWORD *index)
{
    WCHAR *nameW = NULL;
    HANDLE ret;

    if (name && !(nameW = strdupAW(name)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    ret = AvSetMmThreadCharacteristicsW(nameW, index);

    free(nameW);
    return ret;
}

#define AVRT_HANDLE_BASE 0x12340000u
#define AVRT_MAX_TASKS   64

struct avrt_task
{
    BOOL in_use;
    int saved_priority;
};

static struct avrt_task avrt_tasks[AVRT_MAX_TASKS];
static CRITICAL_SECTION avrt_cs;
static CRITICAL_SECTION_DEBUG avrt_cs_debug =
{
    0, 0, &avrt_cs,
    { &avrt_cs_debug.ProcessLocksList, &avrt_cs_debug.ProcessLocksList },
    0, 0, { (DWORD_PTR)(__FILE__ ": avrt_cs") }
};
static CRITICAL_SECTION avrt_cs = { &avrt_cs_debug, -1, 0, 0, 0, 0 };

static int avrt_task_base_priority(const WCHAR *name)
{
    /* Map MMCSS audio/games tasks to THREAD_PRIORITY_HIGHEST (macOS
     * USER_INTERACTIVE + TIER_0 QoS with timeshare=1) rather than
     * THREAD_PRIORITY_TIME_CRITICAL (fixed non-timeshare priority), which
     * risks priority inversion / starving normal threads on non-PI futexes
     * when a game runs heavy CPU DSP work on an audio thread. */
    if (!_wcsicmp(name, L"Pro Audio") || !_wcsicmp(name, L"Audio") || !_wcsicmp(name, L"Games") ||
        !_wcsicmp(name, L"Playback") || !_wcsicmp(name, L"Capture") || !_wcsicmp(name, L"DisplayPostProcessing"))
        return THREAD_PRIORITY_HIGHEST;
    return THREAD_PRIORITY_ABOVE_NORMAL;
}

static int avrt_handle_to_index(HANDLE handle)
{
    ULONG_PTR val = (ULONG_PTR)handle;
    if (val < AVRT_HANDLE_BASE || val >= AVRT_HANDLE_BASE + AVRT_MAX_TASKS)
        return -1;
    return (int)(val - AVRT_HANDLE_BASE);
}

HANDLE WINAPI AvSetMmThreadCharacteristicsW(const WCHAR *name, DWORD *index)
{
    int slot = -1, i;

    TRACE("(%s,%p)\n", debugstr_w(name), index);

    if (!name)
    {
        SetLastError(ERROR_INVALID_TASK_NAME);
        return NULL;
    }

    if (!index)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }

    EnterCriticalSection(&avrt_cs);
    for (i = 0; i < AVRT_MAX_TASKS; i++)
    {
        if (!avrt_tasks[i].in_use)
        {
            avrt_tasks[i].in_use = TRUE;
            avrt_tasks[i].saved_priority = GetThreadPriority(GetCurrentThread());
            slot = i;
            break;
        }
    }
    LeaveCriticalSection(&avrt_cs);

    SetThreadPriority(GetCurrentThread(), avrt_task_base_priority(name));
    if (slot < 0)
        return (HANDLE)(ULONG_PTR)0x12345678u;
    return (HANDLE)(ULONG_PTR)(AVRT_HANDLE_BASE + (ULONG_PTR)slot);
}

BOOL WINAPI AvQuerySystemResponsiveness(HANDLE AvrtHandle, ULONG *value)
{
    FIXME("(%p, %p): stub\n", AvrtHandle, value);
    return FALSE;
}

BOOL WINAPI AvRevertMmThreadCharacteristics(HANDLE AvrtHandle)
{
    int slot = avrt_handle_to_index(AvrtHandle);
    int saved = THREAD_PRIORITY_ERROR_RETURN;

    TRACE("(%p)\n", AvrtHandle);

    if (slot < 0)
    {
        if ((ULONG_PTR)AvrtHandle == 0x12345678u) return TRUE;
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }

    EnterCriticalSection(&avrt_cs);
    if (!avrt_tasks[slot].in_use)
    {
        LeaveCriticalSection(&avrt_cs);
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    saved = avrt_tasks[slot].saved_priority;
    avrt_tasks[slot].in_use = FALSE;
    LeaveCriticalSection(&avrt_cs);

    if (saved != THREAD_PRIORITY_ERROR_RETURN)
        SetThreadPriority(GetCurrentThread(), saved);
    return TRUE;
}

BOOL WINAPI AvSetMmThreadPriority(HANDLE AvrtHandle, AVRT_PRIORITY prio)
{
    int slot = avrt_handle_to_index(AvrtHandle);
    int win_prio;

    TRACE("(%p)->(%d)\n", AvrtHandle, prio);

    if (slot < 0 && (ULONG_PTR)AvrtHandle != 0x12345678u)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return FALSE;
    }
    if (slot >= 0)
    {
        BOOL valid;
        EnterCriticalSection(&avrt_cs);
        valid = avrt_tasks[slot].in_use;
        LeaveCriticalSection(&avrt_cs);
        if (!valid)
        {
            SetLastError(ERROR_INVALID_HANDLE);
            return FALSE;
        }
    }

    switch (prio)
    {
    case AVRT_PRIORITY_CRITICAL: win_prio = THREAD_PRIORITY_HIGHEST; break;
    case AVRT_PRIORITY_HIGH:     win_prio = THREAD_PRIORITY_HIGHEST; break;
    case AVRT_PRIORITY_NORMAL:   win_prio = THREAD_PRIORITY_ABOVE_NORMAL; break;
    case AVRT_PRIORITY_LOW:      win_prio = THREAD_PRIORITY_NORMAL; break;
    case AVRT_PRIORITY_VERYLOW:  win_prio = THREAD_PRIORITY_BELOW_NORMAL; break;
    default:
        SetLastError(ERROR_INVALID_PARAMETER);
        return FALSE;
    }

    return SetThreadPriority(GetCurrentThread(), win_prio);
}

HANDLE WINAPI AvSetMmMaxThreadCharacteristicsA(const char *task1, const char *task2, DWORD *index)
{
    WCHAR *task1W = NULL, *task2W = NULL;
    HANDLE ret;

    if (task1 && !(task1W = strdupAW(task1)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    if (task2 && !(task2W = strdupAW(task2)))
    {
        SetLastError(ERROR_OUTOFMEMORY);
        return NULL;
    }

    ret = AvSetMmMaxThreadCharacteristicsW(task1W, task2W, index);

    free(task2W);
    free(task1W);
    return ret;
}

HANDLE WINAPI AvSetMmMaxThreadCharacteristicsW(const WCHAR *task1, const WCHAR *task2, DWORD *index)
{
    FIXME("(%s,%s,%p): stub\n", debugstr_w(task1), debugstr_w(task2), index);

    if (!task1 || task2)
    {
        SetLastError(ERROR_INVALID_TASK_NAME);
        return NULL;
    }

    if (!index)
    {
        SetLastError(ERROR_INVALID_HANDLE);
        return NULL;
    }

    return (HANDLE)0x12345678;
}
