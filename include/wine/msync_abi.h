/*
 * msync definitions shared by the ntdll and wineserver halves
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

#ifndef __WINE_MSYNC_ABI_H
#define __WINE_MSYNC_ABI_H

/* msync is implemented as a Wine 10 inproc_sync backend on macOS, mirroring
 * Proton's fsync integration: server/inproc_sync.c creates an msync shm slot
 * for every waitable server object (events, mutexes, semaphores, queues, fds,
 * threads, processes, timers, alert_sync) and hands its index to clients via
 * the standard get_inproc_sync_fd / get_inproc_alert_fd requests.
 *
 * This header holds the cross-process ABI shared between server/msync.c and
 * dlls/ntdll/unix/msync_*.c: shm naming, slot layout, lock-free page mapping,
 * and waiter wake protocol.
 */

#include <stdatomic.h>
#include <stdckdint.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <sys/mman.h>

#ifdef __APPLE__
# include <mach/message.h>
# include <mach/port.h>
#endif

/* Matches FSYNC_* values in server/protocol.def so get_inproc_sync_fd's
 * reply->type carries the exact type without changing server_protocol.h. */
enum msync_type : uint32_t
{
    MSYNC_SEMAPHORE     = 1,
    MSYNC_AUTO_EVENT    = 2,
    MSYNC_MANUAL_EVENT  = 3,
    MSYNC_MUTEX         = 4,
    MSYNC_AUTO_SERVER   = 5,
    MSYNC_MANUAL_SERVER = 6,
};

/* "/wine-" + up to 16 hex digits of inode + "-msync" + NUL, exactly. */
static constexpr size_t MSYNC_SHM_NAME_LEN = 29;
static_assert( MSYNC_SHM_NAME_LEN == sizeof("/wine-0123456789abcdef-msync") );

static inline void msync_shm_name( char *name, unsigned long long ino )
{
    if (ino != (unsigned long)ino)
        snprintf( name, MSYNC_SHM_NAME_LEN, "/wine-%lx%08lx-msync",
                  (unsigned long)(ino >> 32), (unsigned long)ino );
    else
        snprintf( name, MSYNC_SHM_NAME_LEN, "/wine-%lx-msync", (unsigned long)ino );
}

/* Mach bootstrap service name (no leading slash). */
[[nodiscard]] static inline const char *msync_bootstrap_name( const char *shm_name )
{
    return shm_name + 1;
}

/* Fixed upper bound on shm slots: on XNU ftruncate() can only be called once
 * on a POSIX shm fd. 1M * 16 bytes = 16 MiB virtual (lazily faulted), which
 * needs only 1024 page-table pointers (8 KiB) on 16 KiB Apple Silicon pages
 * (or 4096 pointers = 32 KiB on 4 KiB pages). Pre-allocating the pointer table
 * completely eliminates realloc() races between threads. */
static constexpr unsigned int MSYNC_MAX_INDEX     = 0x10'0000u;
static constexpr unsigned int MSYNC_SHM_SLOT_SIZE = 16u;
static_assert( MSYNC_SHM_SLOT_SIZE == 4 * sizeof(int) );
static_assert( ATOMIC_INT_LOCK_FREE == 2 );
static_assert( sizeof(atomic_int) == 4 && _Alignof(atomic_int) == _Alignof(int) );
static_assert( MSYNC_MAX_INDEX <= (1u << 24) );

/* One 16-byte slot per object:
 *   [0..1] type-specific payload; word [0] is always the readiness word
 *          (__ulock_wait2 parks on it, mach_message_pump re-checks it).
 *   [2]    packed (gen << 1) | alive: bit 0 is 1 while live and 0 once
 *          destroyed/free; bits 1..31 hold a monotonic per-slot generation
 *          bumped on every allocation so stale handles / late Mach REGISTER
 *          messages never alias a reallocated object.
 *   [3]    registered multi-waiter count on the server's mach message pump. */
static constexpr uint32_t MSYNC_ALIVE_BIT     = 1u;
static constexpr uint32_t MSYNC_GEN_MASK      = 0x7fff'ffffu;
static constexpr uint32_t MSYNC_REG_GEN_SHIFT = 20u;
static constexpr uint32_t MSYNC_REG_GEN_MASK  = 0xffu;
static constexpr uint32_t MSYNC_REG_MUTEX_BIT = 1u << 28;
static_assert( (MSYNC_MAX_INDEX - 1u) < (1u << MSYNC_REG_GEN_SHIFT) );

[[nodiscard]] static inline atomic_int *msync_shm_alive( void *shm )    { return (atomic_int *)shm + 2; }
[[nodiscard]] static inline atomic_int *msync_shm_regcount( void *shm ) { return (atomic_int *)shm + 3; }

[[nodiscard]] static inline bool msync_alive_is_live( uint32_t alive_gen )
{
    return (alive_gen & MSYNC_ALIVE_BIT) != 0;
}

[[nodiscard]] static inline uint32_t msync_alive_gen( uint32_t alive_gen )
{
    return alive_gen >> 1;
}

[[nodiscard]] static inline uint32_t msync_next_alive_gen( uint32_t prev_alive_gen )
{
    uint32_t next_gen = (msync_alive_gen( prev_alive_gen ) + 1u) & MSYNC_GEN_MASK;
    if (!next_gen) next_gen = 1u;
    return (next_gen << 1) | MSYNC_ALIVE_BIT;
}

struct msync_shm_map
{
    _Atomic(void *) *addrs;      /* pre-allocated to full page count; never realloc'd */
    int    addrs_size; /* total pages covering MSYNC_MAX_INDEX slots */
    long   pagesize;
    int    fd;
};

struct msync_shm_map_info
{
    int   entry;
    void *mapped;
    bool  mmap_failed;
};

[[nodiscard]] static inline bool msync_shm_map_init( struct msync_shm_map *map, int fd, long pagesize )
{
    size_t total_bytes = 0, padded_bytes = 0;
    int num_pages;

    if (pagesize <= 0) return false;
    if (ckd_mul( &total_bytes, (size_t)MSYNC_MAX_INDEX, (size_t)MSYNC_SHM_SLOT_SIZE )) return false;
    if (ckd_add( &padded_bytes, total_bytes, (size_t)pagesize - 1 )) return false;
    num_pages = (int)(padded_bytes / (size_t)pagesize);

    map->fd = fd;
    map->pagesize = pagesize;
    map->addrs_size = num_pages;
    map->addrs = calloc( (size_t)num_pages, sizeof(map->addrs[0]) );
    if (!map->addrs) return false;
    for (int i = 0; i < num_pages; ++i) atomic_init( &map->addrs[i], nullptr );
    return true;
}

/* Lock-free, thread-safe page lookup & lazy mmap. Never reallocates map->addrs. */
[[nodiscard]] static inline void *msync_shm_slot( struct msync_shm_map *map, unsigned int idx,
                                                  struct msync_shm_map_info *info )
{
    size_t byte_off = 0;
    int entry, offset;
    void *page;

    *info = (struct msync_shm_map_info){};
    if (map->pagesize <= 0 || ckd_mul( &byte_off, (size_t)idx, (size_t)MSYNC_SHM_SLOT_SIZE ))
        return nullptr;
    entry  = (int)(byte_off / (size_t)map->pagesize);
    offset = (int)(byte_off % (size_t)map->pagesize);
    info->entry = entry;

    if (entry < 0 || entry >= map->addrs_size)
        return nullptr;

    page = atomic_load_explicit( &map->addrs[entry], memory_order_acquire );
    if (!page)
    {
        auto addr = mmap( nullptr, (size_t)map->pagesize, PROT_READ | PROT_WRITE, MAP_SHARED,
                          map->fd, (off_t)entry * map->pagesize );
        void *expected = nullptr;

        if (addr == MAP_FAILED)
        {
            info->mmap_failed = true;
            return nullptr;
        }

        if (atomic_compare_exchange_strong_explicit( &map->addrs[entry], &expected, addr,
                                                      memory_order_acq_rel, memory_order_acquire ))
        {
            page = addr;
            info->mapped = addr;
        }
        else
        {
            munmap( addr, (size_t)map->pagesize );
            page = expected;
        }
    }

    return (char *)page + offset;
}

#ifdef __APPLE__

static constexpr uint32_t UL_COMPARE_AND_WAIT_SHARED = 0x3u;
static constexpr uint32_t ULF_WAKE_ALL               = 0x0000'0100u;

extern int __ulock_wake( uint32_t operation, void *addr, uint64_t wake_value );

[[nodiscard]] static inline bool msync_signal_wake( mach_msg_header_t *header, unsigned int shm_idx,
                                                    void *shm, mach_port_t port )
{
    __ulock_wake( UL_COMPARE_AND_WAIT_SHARED | ULF_WAKE_ALL, shm, 0 );

    if (!atomic_load_explicit( msync_shm_regcount( shm ), memory_order_seq_cst ))
        return false;

    header->msgh_bits = MACH_MSGH_BITS_REMOTE( MACH_MSG_TYPE_COPY_SEND );
    header->msgh_id = shm_idx;
    header->msgh_size = sizeof(*header);
    header->msgh_remote_port = port;
    return true;
}

#endif /* __APPLE__ */

#endif /* __WINE_MSYNC_ABI_H */
