/*
 * mach semaphore-based synchronization objects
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

#ifndef __WINE_NTDLL_MSYNC_PRIVATE_H
#define __WINE_NTDLL_MSYNC_PRIVATE_H

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdckdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#ifdef HAVE_SYS_STAT_H
# include <sys/stat.h>
#endif
#ifdef HAVE_SYS_SYSCALL_H
# include <sys/syscall.h>
#endif
#ifdef __APPLE__
# include <mach/mach_init.h>
# include <mach/mach_port.h>
# include <mach/message.h>
# include <mach/port.h>
# include <mach/task.h>
# include <mach/semaphore.h>
# include <mach/mach_error.h>
# include <servers/bootstrap.h>
#endif
#include <sched.h>
#include <unistd.h>
#include <pthread.h>

#include "ntstatus.h"
#define WIN32_NO_STATUS
#include "windef.h"
#include "winternl.h"
#include "wine/debug.h"
#include "wine/server.h"

#include "unix_private.h"
#include "msync.h"
#include "wine/msync_abi.h"

/* Verify enum msync_type stays byte-identical to server/protocol.def's FSYNC_* */
static_assert( (int)MSYNC_SEMAPHORE     == (int)FSYNC_SEMAPHORE );
static_assert( (int)MSYNC_AUTO_EVENT    == (int)FSYNC_AUTO_EVENT );
static_assert( (int)MSYNC_MANUAL_EVENT  == (int)FSYNC_MANUAL_EVENT );
static_assert( (int)MSYNC_MUTEX         == (int)FSYNC_MUTEX );
static_assert( (int)MSYNC_AUTO_SERVER   == (int)FSYNC_AUTO_SERVER );
static_assert( (int)MSYNC_MANUAL_SERVER == (int)FSYNC_MANUAL_SERVER );

extern pthread_mutex_t fd_cache_mutex;
extern int get_inproc_alert_fd(void);

#ifdef __APPLE__

static constexpr uint32_t ULF_NO_ERRNO = 0x0100'0000u;

extern int __ulock_wait2( uint32_t operation, void *addr, uint64_t value,
                          uint64_t timeout_ns, uint64_t value2 );

static inline mach_msg_return_t mach_msg2( mach_msg_header_t *data, uint64_t option64,
    mach_msg_size_t send_size, mach_msg_size_t rcv_size, mach_port_t rcv_name, uint64_t timeout,
    uint32_t )
{
    assert( !(option64 >> 32) );
    assert( timeout <= 0xffff'ffffu );
    return mach_msg( data, (mach_msg_option_t)option64, send_size, rcv_size,
                     rcv_name, (mach_msg_timeout_t)timeout, MACH_PORT_NULL );
}

#endif /* __APPLE__ */

struct msync
{
    void *shm;
    enum msync_type type;
    unsigned int shm_idx;
    unsigned int access;
};

struct semaphore
{
    atomic_int count;
    atomic_int max;
};
static_assert( sizeof(struct semaphore) == 8 );
static_assert( offsetof(struct semaphore, count) == 0 );

struct event
{
    atomic_int signaled;
    atomic_int unused;
};
static_assert( sizeof(struct event) == 8 );
static_assert( offsetof(struct event, signaled) == 0 );

struct mutex
{
    atomic_int tid;
    atomic_int count;
};
static_assert( sizeof(struct mutex) == 8 );
static_assert( offsetof(struct mutex, tid) == 0 );

[[nodiscard]] static inline bool msync_type_is_semaphore( enum msync_type type )
{
    return type == MSYNC_SEMAPHORE;
}

[[nodiscard]] static inline bool msync_type_is_mutex( enum msync_type type )
{
    return type == MSYNC_MUTEX;
}

[[nodiscard]] static inline bool msync_type_is_settable_event( enum msync_type type )
{
    return type == MSYNC_AUTO_EVENT || type == MSYNC_MANUAL_EVENT;
}

[[nodiscard]] static inline atomic_int *msync_alive( const struct msync *obj )    { return msync_shm_alive( obj->shm ); }
[[nodiscard]] static inline atomic_int *msync_regcount( const struct msync *obj ) { return msync_shm_regcount( obj->shm ); }

static inline LONGLONG update_timeout( ULONGLONG end )
{
    LARGE_INTEGER now;
    NtQuerySystemTime( &now );
    if ((ULONGLONG)now.QuadPart >= end) return 0;
    return (LONGLONG)(end - (ULONGLONG)now.QuadPart);
}

static inline int msync_wait_value( const struct msync *obj, int tid )
{
    int val;

    if (obj->type != MSYNC_MUTEX) return 0;
    val = atomic_load_explicit( (const atomic_int *)obj->shm, memory_order_acquire );
    return (!val || val == ~0) ? tid : val;
}

[[nodiscard]] static inline bool msync_ready( const struct msync *obj, int tid )
{
    auto val = atomic_load_explicit( (const atomic_int *)obj->shm, memory_order_seq_cst );

    if (obj->type == MSYNC_MUTEX)
        return val == 0 || val == ~0 || val == tid;

    return val != 0;
}

[[nodiscard]] static inline NTSTATUS msync_try_grab( struct msync *obj, int tid )
{
    switch (obj->type)
    {
    case MSYNC_SEMAPHORE:
    {
        auto semaphore = (struct semaphore *)obj->shm;
        auto current = atomic_load_explicit( &semaphore->count, memory_order_acquire );

        if (current && atomic_compare_exchange_strong_explicit( &semaphore->count, &current, current - 1, memory_order_release, memory_order_relaxed ))
            return STATUS_SUCCESS;
        return STATUS_PENDING;
    }
    case MSYNC_MUTEX:
    {
        auto mutex = (struct mutex *)obj->shm;
        int owner = 0;

        if (atomic_load_explicit( &mutex->tid, memory_order_acquire ) == tid)
        {
            mutex->count++;
            return STATUS_SUCCESS;
        }
        if (atomic_compare_exchange_strong_explicit( &mutex->tid, &owner, tid, memory_order_acq_rel, memory_order_relaxed ))
        {
            mutex->count = 1;
            return STATUS_SUCCESS;
        }
        if (owner == ~0 && atomic_compare_exchange_strong_explicit( &mutex->tid, &owner, tid, memory_order_acq_rel, memory_order_relaxed ))
        {
            mutex->count = 1;
            return STATUS_ABANDONED;
        }
        return STATUS_PENDING;
    }
    case MSYNC_AUTO_EVENT:
    case MSYNC_AUTO_SERVER:
    {
        auto event = (struct event *)obj->shm;
        int signaled = 1;

        if (atomic_compare_exchange_strong_explicit( &event->signaled, &signaled, 0, memory_order_acq_rel, memory_order_relaxed ))
            return STATUS_SUCCESS;
        return STATUS_PENDING;
    }
    case MSYNC_MANUAL_EVENT:
    case MSYNC_MANUAL_SERVER:
    {
        auto event = (struct event *)obj->shm;

        if (atomic_load_explicit( &event->signaled, memory_order_acquire ))
            return STATUS_SUCCESS;
        return STATUS_PENDING;
    }
    default:
        return STATUS_OBJECT_TYPE_MISMATCH;
    }
}

static inline void msync_ungrab( struct msync *obj )
{
    switch (obj->type)
    {
    case MSYNC_MUTEX:
    {
        auto mutex = (struct mutex *)obj->shm;
        if (mutex->count > 1)
            mutex->count--;
        else
        {
            mutex->count = 0;
            atomic_store_explicit( &mutex->tid, 0, memory_order_seq_cst );
        }
        break;
    }
    case MSYNC_SEMAPHORE:
    {
        auto semaphore = (struct semaphore *)obj->shm;
        atomic_fetch_add_explicit( &semaphore->count, 1, memory_order_seq_cst );
        break;
    }
    case MSYNC_AUTO_EVENT:
    case MSYNC_AUTO_SERVER:
    {
        auto event = (struct event *)obj->shm;
        atomic_store_explicit( &event->signaled, 1, memory_order_seq_cst );
        break;
    }
    default:
        break;
    }
}

#ifdef __APPLE__
static constexpr mach_msg_bits_t msgh_bits_send = MACH_MSGH_BITS_REMOTE( MACH_MSG_TYPE_COPY_SEND );
[[nodiscard]] extern semaphore_t *msync_thread_semaphore(void);
extern mach_port_t msync_server_port;
#endif

[[nodiscard]] extern void *msync_get_shm( unsigned int idx );
[[nodiscard]] extern NTSTATUS msync_get_object( HANDLE handle, struct msync *out );
extern NTSTATUS msync_run_apcs( BOOLEAN alertable );
[[nodiscard]] extern NTSTATUS msync_wait_multiple( struct msync **wait_objs, int count,
                                                   ULONGLONG *end, int tid );
[[nodiscard]] extern NTSTATUS msync_do_single_wait( struct msync *obj, struct msync *apc_obj,
                                                    ULONGLONG *end, BOOLEAN alertable, int tid );

#endif /* __WINE_NTDLL_MSYNC_PRIVATE_H */
