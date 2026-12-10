/*
 * mach semaphore-based synchronization objects (blocking wait primitives)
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

static inline mach_timespec_t convert_to_mach_time( LONGLONG win32_time )
{
    mach_timespec_t ret;
    ULONGLONG secs;

    if (win32_time <= 0)
    {
        ret.tv_sec = 0;
        ret.tv_nsec = 0;
        return ret;
    }

    secs = (ULONGLONG)win32_time / (ULONGLONG)TICKSPERSEC;
    if (secs > INT_MAX)
    {
        ret.tv_sec = INT_MAX;
        ret.tv_nsec = 0;
    }
    else
    {
        ret.tv_sec = (unsigned int)secs;
        ret.tv_nsec = (int)(((ULONGLONG)win32_time % (ULONGLONG)TICKSPERSEC) * 100);
    }
    return ret;
}

typedef struct
{
    mach_msg_header_t header;
    mach_msg_body_t body;
    mach_msg_port_descriptor_t descriptor;
} mach_register_message_prolog_t;

typedef struct
{
    mach_register_message_prolog_t prolog;
    unsigned int shm_idx[MAXIMUM_WAIT_OBJECTS + 1];
} mach_register_message_t;

typedef struct
{
    mach_msg_header_t header;
    unsigned int shm_idx[MAXIMUM_WAIT_OBJECTS + 1];
} mach_unregister_message_t;

static constexpr mach_msg_bits_t msgh_bits_complex_send = MACH_MSGH_BITS_SET(
    MACH_MSG_TYPE_COPY_SEND, 0, 0, MACH_MSGH_BITS_COMPLEX );

[[nodiscard]] static inline mach_msg_return_t server_register_wait( semaphore_t sem, unsigned int msgh_id,
                                                                    struct msync **wait_objs, const int count )
{
    int i, is_mutex;
    mach_msg_return_t mr;
    mach_register_message_t message;

    message.prolog = (mach_register_message_prolog_t){};
    message.prolog.header.msgh_remote_port = msync_server_port;
    message.prolog.header.msgh_bits = msgh_bits_complex_send;
    message.prolog.header.msgh_id = msgh_id;

    message.prolog.body.msgh_descriptor_count = 1;

    message.prolog.descriptor.name = sem;
    message.prolog.descriptor.disposition = MACH_MSG_TYPE_COPY_SEND;
    message.prolog.descriptor.type = MACH_MSG_PORT_DESCRIPTOR;

    for (i = 0; i < count; i++)
    {
        uint32_t gen_tag = msync_alive_gen( wait_objs[i]->alive_gen ) & MSYNC_REG_GEN_MASK;
        is_mutex = wait_objs[i]->type == MSYNC_MUTEX ? 1 : 0;
        message.shm_idx[i] = wait_objs[i]->shm_idx |
                             (gen_tag << MSYNC_REG_GEN_SHIFT) |
                             (is_mutex ? MSYNC_REG_MUTEX_BIT : 0u);
        atomic_fetch_add_explicit( msync_regcount( wait_objs[i] ), 1, memory_order_seq_cst );
    }

    message.prolog.header.msgh_size = sizeof(mach_register_message_prolog_t) +
                                      count * sizeof(unsigned int);

    mr = mach_msg2( (mach_msg_header_t *)&message, MACH_SEND_MSG, message.prolog.header.msgh_size,
                    0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, 0 );

    if (mr != MACH_MSG_SUCCESS)
        ERR( "Failed to send server register wait: %#x\n", mr );

    return mr;
}

static inline void drop_registration( struct msync *obj )
{
    int old_val, new_val;

    if (!msync_obj_same_gen( obj )) return;
    do
    {
        old_val = atomic_load_explicit( msync_regcount( obj ), memory_order_seq_cst );
        if (old_val <= 0) break;
        new_val = old_val - 1;
    } while (!atomic_compare_exchange_strong_explicit( msync_regcount( obj ), &old_val, new_val, memory_order_seq_cst, memory_order_seq_cst ));
}

static inline void release_registrations( struct msync **wait_objs, const int count )
{
    int i;
    for (i = 0; i < count; i++)
        drop_registration( wait_objs[i] );
}

static inline void server_remove_wait( unsigned int msgh_id, struct msync **wait_objs, const int count )
{
    int i;
    mach_msg_return_t mr;
    mach_unregister_message_t message;

    message.header = (mach_msg_header_t){};
    message.header.msgh_remote_port = msync_server_port;
    message.header.msgh_bits = msgh_bits_send;
    message.header.msgh_id = msgh_id;

    /* regcount is owned and decremented solely by mach_message_pump once a
     * REGISTER message is enqueued, avoiding double-decrements if this thread
     * is terminated before UNREGISTER arrives. */
    for (i = 0; i < count; i++)
        message.shm_idx[i] = wait_objs[i]->shm_idx;

    message.header.msgh_size = sizeof(mach_msg_header_t) + count * sizeof(unsigned int);

    mr = mach_msg2( (mach_msg_header_t *)&message, MACH_SEND_MSG, message.header.msgh_size,
                    0, MACH_PORT_NULL, MACH_MSG_TIMEOUT_NONE, 0 );

    if (mr != MACH_MSG_SUCCESS)
        ERR( "Failed to send server remove wait: %#x\n", mr );
}

static NTSTATUS destroyed_wait( ULONGLONG *end )
{
    if (end)
    {
        auto left = update_timeout( *end );
        if (left > 0)
        {
            auto usecs = (ULONGLONG)left / 10;
            while (usecs > 0)
            {
                useconds_t slice = usecs > 1'000'000u ? 1'000'000u : (useconds_t)usecs;
                usleep( slice );
                left = update_timeout( *end );
                if (left <= 0) break;
                usecs = (ULONGLONG)left / 10;
            }
        }
        return STATUS_TIMEOUT;
    }
    pause();
    return STATUS_PENDING;
}

[[nodiscard]] static inline bool is_destroyed( struct msync **objs, int count )
{
    int i;

    for (i = 0; i < count; i++)
        if (msync_obj_is_alive( objs[i] ))
            return false;

    return true;
}

NTSTATUS msync_run_apcs( BOOLEAN alertable )
{
    static constexpr LARGE_INTEGER zero = {};
    auto ret = server_wait( nullptr, 0,
                            SELECT_INTERRUPTIBLE | (alertable ? SELECT_ALERTABLE : 0), &zero );

    if (alertable && ret == STATUS_TIMEOUT) ret = STATUS_USER_APC;
    return ret;
}

[[nodiscard]] static inline NTSTATUS msync_wait_single( struct msync *wait_obj, ULONGLONG *end, int tid )
{
    int ret, val;
    auto addr = wait_obj->shm;
    ULONGLONG ns_timeleft = 0;

    do
    {
        val = msync_wait_value( wait_obj, tid );

        if (atomic_load_explicit( (atomic_int *)addr, memory_order_acquire ) != val)
            return STATUS_PENDING;

        if (end)
        {
            auto left = update_timeout( *end );
            if (left <= 0) return STATUS_TIMEOUT;
            /* Clamp far-future deadlines before *100 to prevent ULONGLONG overflow. */
            if (ckd_mul( &ns_timeleft, (ULONGLONG)left, 100ULL ))
                ns_timeleft = 0; /* treat >584y deadline as unbounded slice */
        }
        ret = __ulock_wait2( UL_COMPARE_AND_WAIT_SHARED | ULF_NO_ERRNO, addr, val, ns_timeleft, 0 );
        if (ret == -EINTR) msync_run_apcs( FALSE );
    } while (ret == -EINTR);

    if (ret == -ETIMEDOUT)
        return STATUS_TIMEOUT;

    /* Check readiness BEFORE destroyed state: objects like I/O completion ports
     * signal their sync object in close_handle immediately before destroying
     * it, so woken waiters must observe the signal rather than stalling forever
     * in destroyed_wait(). */
    if (msync_ready( wait_obj, tid ))
        return STATUS_PENDING;

    if (is_destroyed( &wait_obj, 1 ))
        return destroyed_wait( end );

    return STATUS_SUCCESS;
}

[[nodiscard]] static inline int resize_wait_objs( struct msync **wait_objs, struct msync **objs, int count )
{
    int read_index, write_index = 0;

    for (read_index = 0; read_index < count; read_index++)
    {
        if (wait_objs[read_index] && msync_obj_is_alive( wait_objs[read_index] ))
        {
            objs[write_index++] = wait_objs[read_index];
        }
    }

    return write_index;
}

[[nodiscard]] static inline bool check_shm_contention( struct msync **wait_objs, int count, int tid )
{
    int i;

    for (i = 0; i < count; i++)
        if (msync_ready( wait_objs[i], tid )) return true;

    return false;
}

NTSTATUS msync_wait_multiple( struct msync **wait_objs, int count, ULONGLONG *end, int tid )
{
    semaphore_t *sem;
    kern_return_t kr;
    mach_msg_return_t mr;
    unsigned int msgh_id;
    struct msync *objs[MAXIMUM_WAIT_OBJECTS + 1];

    if (check_shm_contention( wait_objs, count, tid ))
        return STATUS_PENDING;

    count = resize_wait_objs( wait_objs, objs, count );

    if (count == 1) return msync_wait_single( objs[0], end, tid );
    if (!count) return destroyed_wait( end );

    sem = msync_thread_semaphore();
    if (!sem) return STATUS_PENDING;

    {
        static constexpr mach_timespec_t zero_ts = {};
        while (semaphore_timedwait( *sem, zero_ts ) == KERN_SUCCESS) {}
    }

    if (tid >> 24)
    {
        static int warned;
        if (!warned) { warned = 1; ERR( "thread id %#x exceeds 24 bits; msync waits may be lost\n", tid ); }
    }
    msgh_id = ((unsigned int)tid << 8) | (unsigned int)count;
    mr = server_register_wait( *sem, msgh_id, objs, count );

    if (mr != MACH_MSG_SUCCESS)
    {
        release_registrations( objs, count );
        if (mr == MACH_SEND_INVALID_DEST)
            return STATUS_PENDING;

        if (*sem != MACH_PORT_NULL)
            semaphore_destroy( mach_task_self(), *sem );
        *sem = MACH_PORT_NULL;

        if ((kr = semaphore_create( mach_task_self(), sem, SYNC_POLICY_FIFO, 0 )) != KERN_SUCCESS)
            ERR( "Cannot create semaphore: %#x %s\n", kr, mach_error_string( kr ) );
        else if ((mr = server_register_wait( *sem, msgh_id, objs, count )) != MACH_MSG_SUCCESS)
            release_registrations( objs, count );

        if (mr != MACH_MSG_SUCCESS)
            return STATUS_PENDING;
    }

    if (check_shm_contention( objs, count, tid ))
    {
        server_remove_wait( msgh_id, objs, count );
        return STATUS_PENDING;
    }

    do
    {
        if (end)
            kr = semaphore_timedwait( *sem, convert_to_mach_time( update_timeout( *end ) ) );
        else
            kr = semaphore_wait( *sem );
        if (kr == KERN_ABORTED) msync_run_apcs( FALSE );
    } while (kr == KERN_ABORTED);

    server_remove_wait( msgh_id, objs, count );

    if (check_shm_contention( objs, count, tid ))
        return STATUS_PENDING;

    if (is_destroyed( objs, count ))
        return destroyed_wait( end );

    switch (kr)
    {
    case KERN_SUCCESS:
        return STATUS_SUCCESS;
    case KERN_OPERATION_TIMED_OUT:
        if (check_shm_contention( objs, count, tid ))
            return STATUS_PENDING;
        return STATUS_TIMEOUT;
    case KERN_TERMINATED:
        return destroyed_wait( end );
    default:
        ERR( "Unexpected kernel return code: %#x %s\n", kr, mach_error_string( kr ) );
        return STATUS_PENDING;
    }
}

NTSTATUS msync_do_single_wait( struct msync *obj, struct msync *apc_obj,
                               ULONGLONG *end, BOOLEAN alertable, int tid )
{
    NTSTATUS status;
    struct msync *wait_objs[2];

    wait_objs[0] = obj;

    if (alertable && apc_obj && apc_obj->shm)
    {
        if (atomic_load_explicit( (atomic_int *)apc_obj->shm, memory_order_seq_cst ))
            return STATUS_USER_APC;

        wait_objs[1] = apc_obj;
        status = msync_wait_multiple( wait_objs, 2, end, tid );

        if (atomic_load_explicit( (atomic_int *)apc_obj->shm, memory_order_seq_cst ))
            return STATUS_USER_APC;
    }
    else
    {
        status = msync_wait_multiple( wait_objs, 1, end, tid );
    }
    return status;
}

#else /* !__APPLE__ */

NTSTATUS msync_run_apcs( BOOLEAN ) { return STATUS_NOT_IMPLEMENTED; }
NTSTATUS msync_wait_multiple( struct msync **, int, ULONGLONG *, int ) { return STATUS_NOT_IMPLEMENTED; }
NTSTATUS msync_do_single_wait( struct msync *, struct msync *, ULONGLONG *, BOOLEAN, int ) { return STATUS_NOT_IMPLEMENTED; }

#endif /* __APPLE__ */
