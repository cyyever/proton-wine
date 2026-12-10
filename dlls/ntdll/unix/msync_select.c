/*
 * mach semaphore-based synchronization objects (wait-any / wait-all / signal-and-wait)
 *
 * Copyright (C) 2018 Zebediah Figura
 * Copyright (C) 2023 Marc-Aurel Zent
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

#include "msync_private.h"

WINE_DEFAULT_DEBUG_CHANNEL(msync);

#ifdef __APPLE__

static NTSTATUS msync_wait_user_apc(void)
{
    TRACE( "Woken up by user APC.\n" );
    return msync_run_apcs( TRUE );
}

static NTSTATUS msync_wait_any(
    DWORD count, const HANDLE *handles, struct msync **objs, struct msync *apc_obj,
    BOOLEAN alertable, const LARGE_INTEGER *timeout, ULONGLONG end, int current_tid )
{
    DWORD waitcount;
    int i, ret;

    while (1)
    {
        if (alertable)
        {
            if (atomic_load_explicit( (atomic_int *)apc_obj->shm, memory_order_seq_cst ))
                return msync_wait_user_apc();
        }

        for (i = 0; i < (int)count; i++)
        {
            auto obj = objs[i];
            NTSTATUS status;

            if (!obj) continue;

            status = msync_try_grab( obj, current_tid );
            if (status == STATUS_SUCCESS)
            {
                TRACE( "Woken up by handle %p [%d].\n", handles[i], i );
                return i;
            }
            if (status == STATUS_ABANDONED)
            {
                TRACE( "Woken up by abandoned mutex %p [%d].\n", handles[i], i );
                return STATUS_ABANDONED_WAIT_0 + i;
            }
            if (status == STATUS_OBJECT_TYPE_MISMATCH)
            {
                ERR( "Invalid type %#x for handle %p.\n", obj->type, handles[i] );
                assert( 0 );
            }
        }

        if (alertable)
        {
            objs[i] = apc_obj;
            i++;
        }
        waitcount = i;

        if (timeout && !timeout->QuadPart)
        {
            TRACE( "Wait timed out.\n" );
            return STATUS_TIMEOUT;
        }

        ret = msync_wait_multiple( objs, waitcount, timeout ? &end : nullptr, current_tid );
        if (ret == STATUS_TIMEOUT)
        {
            TRACE( "Wait timed out.\n" );
            return STATUS_TIMEOUT;
        }
    }
}

static NTSTATUS msync_wait_all(
    DWORD count, const HANDLE *handles, struct msync **objs, struct msync *apc_obj,
    BOOLEAN alertable, const LARGE_INTEGER *timeout, ULONGLONG end, int current_tid )
{
    int i;

    while (1)
    {
        bool abandoned = false;

        if (alertable && atomic_load_explicit( (atomic_int *)apc_obj->shm, memory_order_seq_cst ))
            return msync_wait_user_apc();

        for (i = 0; i < (int)count; i++)
        {
            auto obj = objs[i];
            NTSTATUS status = STATUS_SUCCESS;

            if (!obj) continue;

            while (!msync_ready( obj, current_tid ))
            {
                if (timeout && !timeout->QuadPart)
                    return STATUS_TIMEOUT;
                status = msync_do_single_wait( obj, apc_obj, timeout ? &end : nullptr, alertable, current_tid );
                if (status != STATUS_PENDING)
                    break;
            }

            if (status == STATUS_TIMEOUT)
            {
                TRACE( "Wait timed out.\n" );
                return STATUS_TIMEOUT;
            }
            if (status == STATUS_USER_APC)
                return msync_wait_user_apc();
        }

        for (i = 0; i < (int)count; i++)
            if (objs[i] && !msync_ready( objs[i], current_tid )) break;
        if (i < (int)count)
        {
            if (timeout && (!timeout->QuadPart || update_timeout( end ) <= 0))
            {
                TRACE( "Wait timed out.\n" );
                return STATUS_TIMEOUT;
            }
            continue;
        }

        {
            bool grabbed_abandoned[MAXIMUM_WAIT_OBJECTS] = {};

            for (i = 0; i < (int)count; i++)
            {
                auto obj = objs[i];
                NTSTATUS grabbed;

                if (!obj) continue;
                grabbed = msync_try_grab( obj, current_tid );
                if (grabbed == STATUS_ABANDONED)
                {
                    grabbed_abandoned[i] = true;
                    abandoned = true;
                }
                else if (grabbed != STATUS_SUCCESS)
                    break;
            }

            if (i < (int)count)
            {
                while (i--)
                    if (objs[i]) msync_ungrab( objs[i], current_tid, grabbed_abandoned[i] );
                if (timeout && (!timeout->QuadPart || update_timeout( end ) <= 0))
                {
                    TRACE( "Wait timed out.\n" );
                    return STATUS_TIMEOUT;
                }
                continue;
            }
        }

        if (abandoned)
        {
            TRACE( "Wait successful, but some object(s) were abandoned.\n" );
            return STATUS_ABANDONED;
        }
        TRACE( "Wait successful.\n" );
        return STATUS_SUCCESS;
    }
}

[[nodiscard]] static bool init_apc_obj( struct msync *apc_obj )
{
    auto idx = get_inproc_alert_fd();
    void *shm;

    if (idx <= 0) return false;
    shm = msync_get_shm( (unsigned int)idx );
    if (!shm) return false;

    apc_obj->type      = MSYNC_MANUAL_SERVER;
    apc_obj->shm_idx   = (unsigned int)idx;
    apc_obj->shm       = shm;
    apc_obj->access    = SYNCHRONIZE;
    apc_obj->alive_gen = (uint32_t)atomic_load_explicit( msync_shm_alive( shm ), memory_order_acquire );
    return true;
}

NTSTATUS msync_wait_objects( DWORD count, const HANDLE *handles, BOOLEAN wait_any,
                             BOOLEAN alertable, const LARGE_INTEGER *timeout )
{
    struct msync objs_storage[MAXIMUM_WAIT_OBJECTS + 1];
    struct msync *objs[MAXIMUM_WAIT_OBJECTS + 1];
    struct msync apc_obj = {};
    auto current_tid = (int)GetCurrentThreadId();
    ULONGLONG end = 0;
    DWORD i;
    NTSTATUS ret;

    if (alertable && !init_apc_obj( &apc_obj ))
    {
        static int warned;
        if (!warned++) ERR( "no msync alert_sync index; waiting non-alertably\n" );
        alertable = FALSE;
    }

    if (timeout)
    {
        if (timeout->QuadPart == TIMEOUT_INFINITE)
            timeout = nullptr;
        else if (timeout->QuadPart > 0)
            end = (ULONGLONG)timeout->QuadPart;
        else
        {
            LARGE_INTEGER now;
            NtQuerySystemTime( &now );
            end = (ULONGLONG)now.QuadPart - (ULONGLONG)timeout->QuadPart;
        }
    }

    for (i = 0; i < count; i++)
    {
        ret = msync_get_object( handles[i], &objs_storage[i] );
        if (ret) return ret;

        if (!(objs_storage[i].access & SYNCHRONIZE))
            return STATUS_ACCESS_DENIED;

        objs[i] = &objs_storage[i];
    }

    /* Windows rejects duplicate handles or duplicated underlying objects in a WaitAll set. */
    if (!wait_any && count > 1)
    {
        DWORD j;
        for (i = 0; i < count; i++)
            for (j = i + 1; j < count; j++)
                if (handles[i] == handles[j] || objs_storage[i].shm_idx == objs_storage[j].shm_idx)
                    return STATUS_INVALID_PARAMETER;
    }

    if (TRACE_ON(msync))
    {
        TRACE( "Waiting for %s of %u handles:", wait_any ? "any" : "all", count );
        for (i = 0; i < count; i++) TRACE( " %p", handles[i] );
        if (alertable) TRACE( ", alertable" );
        if (!timeout) TRACE( ", timeout = INFINITE.\n" );
        else
        {
            auto timeleft = update_timeout( end );
            TRACE( ", timeout = %ld.%07ld sec.\n",
                   (long)(timeleft / TICKSPERSEC), (long)(timeleft % TICKSPERSEC) );
        }
    }

    if (wait_any || count <= 1)
        return msync_wait_any( count, handles, objs, &apc_obj, alertable, timeout, end, current_tid );

    return msync_wait_all( count, handles, objs, &apc_obj, alertable, timeout, end, current_tid );
}

NTSTATUS msync_signal_and_wait( HANDLE signal, HANDLE wait, BOOLEAN alertable,
                                const LARGE_INTEGER *timeout )
{
    struct msync sig_obj, wait_obj;
    NTSTATUS ret;

    /* Validate both handles (type + access) BEFORE signaling, matching Windows
     * and inproc_signal_and_wait() in sync.c. If either handle has no
     * inproc_sync (e.g. KeyedEvent), return STATUS_NOT_IMPLEMENTED to fall back
     * to server_wait(). */
    ret = msync_get_object( signal, &sig_obj );
    if (ret) return ret;

    switch (sig_obj.type)
    {
    case MSYNC_SEMAPHORE:
        if (!(sig_obj.access & SEMAPHORE_MODIFY_STATE)) return STATUS_ACCESS_DENIED;
        break;
    case MSYNC_AUTO_EVENT:
    case MSYNC_MANUAL_EVENT:
        if (!(sig_obj.access & EVENT_MODIFY_STATE)) return STATUS_ACCESS_DENIED;
        break;
    case MSYNC_MUTEX:
        if (!(sig_obj.access & SYNCHRONIZE)) return STATUS_ACCESS_DENIED;
        break;
    default:
        return STATUS_OBJECT_TYPE_MISMATCH;
    }

    ret = msync_get_object( wait, &wait_obj );
    if (ret) return ret;
    if (!(wait_obj.access & SYNCHRONIZE)) return STATUS_ACCESS_DENIED;

    switch (sig_obj.type)
    {
    case MSYNC_SEMAPHORE:
        ret = msync_release_semaphore( signal, 1, nullptr );
        break;
    case MSYNC_AUTO_EVENT:
    case MSYNC_MANUAL_EVENT:
        ret = msync_set_event( signal, nullptr );
        break;
    case MSYNC_MUTEX:
        ret = msync_release_mutex( signal, nullptr );
        break;
    default:
        return STATUS_OBJECT_TYPE_MISMATCH;
    }
    if (ret) return ret;

    return msync_wait_objects( 1, &wait, TRUE, alertable, timeout );
}

#else /* !__APPLE__ */

NTSTATUS msync_wait_objects( DWORD, const HANDLE *, BOOLEAN, BOOLEAN, const LARGE_INTEGER * )
{
    return STATUS_NOT_IMPLEMENTED;
}

NTSTATUS msync_signal_and_wait( HANDLE, HANDLE, BOOLEAN, const LARGE_INTEGER * )
{
    return STATUS_NOT_IMPLEMENTED;
}

#endif /* __APPLE__ */
