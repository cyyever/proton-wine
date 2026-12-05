/*
 * macOS shared-memory + ulock + Mach doorbell fast-path RPC (server side)
 *
 * Keeps pipes as transparent fallback for oversized (>3936B) payloads or
 * thread overflow, while handling 99%+ of Wine server RPCs via shared memory
 * with zero read/write/malloc syscalls under burst load and zero idle CPU.
 */

#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef __APPLE__
# include <mach/mach_init.h>
# include <mach/mach_port.h>
# include <mach/message.h>
# include <mach/port.h>
# include <mach/task.h>
# include <os/os_sync_wait_on_address.h>
# include <servers/bootstrap.h>
#endif

#include "file.h"
#include "handle.h"
#include "process.h"
#include "request.h"
#include "shm_rpc.h"
#include "thread.h"

#ifdef __APPLE__

extern kern_return_t bootstrap_register2( mach_port_t bp, name_t service_name, mach_port_t sp, int flags );

static struct wine_rpc_shm_header *shm_hdr;
static int shm_fd = -1;
static char shm_name[WINE_RPC_SHM_NAME_LEN];
static mach_port_t doorbell_port = MACH_PORT_NULL;
static mach_port_t doorbell_pset = MACH_PORT_NULL;
static struct thread *slot_threads[WINE_RPC_MAX_SLOTS];
static uint32_t free_ring[WINE_RPC_MAX_SLOTS];
static uint32_t free_head;
static uint32_t free_tail;
static uint32_t free_count;
static uint32_t active_word_limit; /* 1 + highest bitmap word with a live slot */
static uint32_t word_live_count[WINE_RPC_BITMAP_WORDS];
static int shm_rpc_ready;

/* Time-based adaptive spin window (50 us) while a burst is active:
 * covers inter-RPC Win32 client gaps (1-40 us) with zero syscalls, then drops
 * immediately into kevent() sleep for 0% idle CPU. */
static constexpr uint64_t SHM_RPC_SERVER_SPIN_NS = 50000ULL;
/* Bound one burst batch before returning to main_loop so kqueue fds/timers never starve. */
static constexpr int SHM_RPC_MAX_BATCH = 256;

int do_shm_rpc(void)
{
    static int cached = -1;
    if (cached == -1)
    {
        const char *env = getenv( "WINESHMRPC" );
        cached = env ? atoi( env ) : 1;
    }
    return cached;
}

int shm_rpc_is_ready(void)
{
    return shm_rpc_ready;
}

mach_port_t shm_rpc_get_doorbell_pset(void)
{
    return doorbell_pset;
}

void shm_rpc_drain_doorbell(void)
{
    struct
    {
        mach_msg_header_t  hdr;
        mach_msg_trailer_t trailer;
    } msg;

    if (doorbell_port == MACH_PORT_NULL) return;
    while (mach_msg( &msg.hdr, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(msg),
                     doorbell_port, 0, MACH_PORT_NULL ) == KERN_SUCCESS)
    {
        /* queue limit is 1; loop drains any race */
    }
}

static void shm_rpc_cleanup(void)
{
    if (shm_hdr)
    {
        atomic_store_explicit( &shm_hdr->srv_dead, 1u, memory_order_release );
        for (uint32_t i = 0; i < WINE_RPC_MAX_SLOTS; i++)
        {
            if (slot_threads[i])
            {
                struct wine_rpc_slot *slot = shm_rpc_slot_ptr( shm_hdr, i );
                atomic_store_explicit( &slot->state, WINE_RPC_SLOT_CLOSED, memory_order_seq_cst );
                if (atomic_load_explicit( &slot->cli_sleeping, memory_order_seq_cst ))
                    os_sync_wake_by_address_any( &slot->state, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED );
            }
        }
        munmap( shm_hdr, WINE_RPC_SHM_TOTAL_SIZE );
        shm_hdr = NULL;
    }
    if (shm_fd != -1)
    {
        close( shm_fd );
        shm_fd = -1;
    }
    if (shm_name[0])
    {
        shm_unlink( shm_name );
        shm_name[0] = 0;
    }
    if (doorbell_pset != MACH_PORT_NULL)
    {
        mach_port_deallocate( mach_task_self(), doorbell_pset );
        doorbell_pset = MACH_PORT_NULL;
    }
    if (doorbell_port != MACH_PORT_NULL)
    {
        mach_port_deallocate( mach_task_self(), doorbell_port );
        mach_port_mod_refs( mach_task_self(), doorbell_port, MACH_PORT_RIGHT_RECEIVE, -1 );
        doorbell_port = MACH_PORT_NULL;
    }
    shm_rpc_ready = 0;
}

void shm_rpc_init(void)
{
    struct stat st;
    mach_port_t bootstrap_port = MACH_PORT_NULL;
    mach_port_limits_t limits = { .mpl_qlimit = 1 };
    void *mapped;

    if (!do_shm_rpc()) return;
    if (fstat( config_dir_fd, &st ) == -1) return;

    shm_rpc_shm_name( shm_name, st.st_ino );
    shm_unlink( shm_name );

    shm_fd = shm_open( shm_name, O_RDWR | O_CREAT | O_EXCL, 0600 );
    if (shm_fd == -1)
    {
        shm_name[0] = 0;
        return;
    }
    fcntl( shm_fd, F_SETFD, FD_CLOEXEC );

    if (ftruncate( shm_fd, WINE_RPC_SHM_TOTAL_SIZE ) == -1)
    {
        shm_rpc_cleanup();
        return;
    }

    mapped = mmap( NULL, WINE_RPC_SHM_TOTAL_SIZE, PROT_READ | PROT_WRITE, MAP_SHARED, shm_fd, 0 );
    if (mapped == MAP_FAILED)
    {
        shm_rpc_cleanup();
        return;
    }
    shm_hdr = (struct wine_rpc_shm_header *)mapped;
    memset( shm_hdr, 0, WINE_RPC_HEADER_SIZE );

    if (mach_port_allocate( mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &doorbell_port ) != KERN_SUCCESS ||
        mach_port_set_attributes( mach_task_self(), doorbell_port, MACH_PORT_LIMITS_INFO,
                                  (mach_port_info_t)&limits, MACH_PORT_LIMITS_INFO_COUNT ) != KERN_SUCCESS ||
        mach_port_insert_right( mach_task_self(), doorbell_port, doorbell_port,
                                MACH_MSG_TYPE_MAKE_SEND ) != KERN_SUCCESS ||
        mach_port_allocate( mach_task_self(), MACH_PORT_RIGHT_PORT_SET, &doorbell_pset ) != KERN_SUCCESS ||
        mach_port_move_member( mach_task_self(), doorbell_port, doorbell_pset ) != KERN_SUCCESS ||
        task_get_special_port( mach_task_self(), TASK_BOOTSTRAP_PORT, &bootstrap_port ) != KERN_SUCCESS)
    {
        if (bootstrap_port != MACH_PORT_NULL) mach_port_deallocate( mach_task_self(), bootstrap_port );
        shm_rpc_cleanup();
        return;
    }

    if (bootstrap_register2( bootstrap_port, (char *)shm_rpc_bootstrap_name( shm_name ),
                             doorbell_port, 0 ) != KERN_SUCCESS)
    {
        mach_port_deallocate( mach_task_self(), bootstrap_port );
        shm_rpc_cleanup();
        return;
    }
    mach_port_deallocate( mach_task_self(), bootstrap_port );

    for (uint32_t i = 0; i < WINE_RPC_MAX_SLOTS; i++)
        free_ring[i] = i;
    memset( word_live_count, 0, sizeof(word_live_count) );
    active_word_limit = 0;
    free_head = 0;
    free_tail = 0;
    free_count = WINE_RPC_MAX_SLOTS;

    atomic_store_explicit( &shm_hdr->version, WINE_RPC_SHM_VERSION, memory_order_relaxed );
    atomic_store_explicit( &shm_hdr->magic, WINE_RPC_SHM_MAGIC, memory_order_release );
    shm_rpc_ready = 1;
    atexit( shm_rpc_cleanup );
}

void shm_rpc_attach_thread( struct thread *thread )
{
    uint32_t tid_idx, slot_id;
    struct wine_rpc_slot *slot;

    if (!shm_rpc_ready || !thread || thread->shm_rpc_slot >= 0) return;
    if (!free_count) return;

    tid_idx = thread->id >> 2;
    if (tid_idx >= WINE_RPC_TID_TABLE_SIZE) return;

    slot_id = free_ring[free_head];
    free_head = (free_head + 1u) % WINE_RPC_MAX_SLOTS;
    free_count--;

    slot_threads[slot_id] = thread;
    thread->shm_rpc_slot = (int)slot_id;
    {
        uint32_t word = slot_id >> 6;
        word_live_count[word]++;
        if (word + 1u > active_word_limit)
            active_word_limit = word + 1u;
    }

    slot = shm_rpc_slot_ptr( shm_hdr, slot_id );
    atomic_store_explicit( &slot->cli_sleeping, 0u, memory_order_relaxed );
    slot->req_size = 0;
    slot->rep_size = 0;
    slot->max_reply_size = 0;
    slot->owner_tid = thread->id;
    atomic_store_explicit( &slot->state, WINE_RPC_SLOT_IDLE, memory_order_release );

    atomic_store_explicit( &shm_hdr->tid_to_slot[tid_idx], (uint16_t)(slot_id + 1u), memory_order_release );
}

void shm_rpc_detach_thread( struct thread *thread )
{
    uint32_t slot_id, tid_idx, word;
    uint64_t bit;
    struct wine_rpc_slot *slot;

    if (!shm_rpc_ready || !thread || thread->shm_rpc_slot < 0) return;

    slot_id = (uint32_t)thread->shm_rpc_slot;
    thread->shm_rpc_slot = -1;

    tid_idx = thread->id >> 2;
    if (tid_idx < WINE_RPC_TID_TABLE_SIZE)
        atomic_store_explicit( &shm_hdr->tid_to_slot[tid_idx], 0u, memory_order_release );

    word = slot_id >> 6;
    bit = 1ULL << (slot_id & 63u);
    atomic_fetch_and_explicit( &shm_hdr->pending_bitmap[word], ~bit, memory_order_acq_rel );

    slot = shm_rpc_slot_ptr( shm_hdr, slot_id );
    slot->owner_tid = 0;
    atomic_store_explicit( &slot->state, WINE_RPC_SLOT_CLOSED, memory_order_seq_cst );
    if (atomic_load_explicit( &slot->cli_sleeping, memory_order_seq_cst ))
        os_sync_wake_by_address_any( &slot->state, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_SHARED );

    slot_threads[slot_id] = NULL;
    if (word_live_count[word] > 0)
    {
        word_live_count[word]--;
        while (active_word_limit > 0 && word_live_count[active_word_limit - 1u] == 0)
            active_word_limit--;
    }
    free_ring[free_tail] = slot_id;
    free_tail = (free_tail + 1u) % WINE_RPC_MAX_SLOTS;
    free_count++;
}

int shm_rpc_is_shm_ptr( const void *ptr )
{
    const unsigned char *p, *base;
    if (!shm_hdr || !ptr) return 0;
    p = (const unsigned char *)ptr;
    base = (const unsigned char *)shm_hdr;
    return p >= base && p < base + WINE_RPC_SHM_TOTAL_SIZE;
}

void shm_rpc_enter_sleep(void)
{
    if (!shm_rpc_ready) return;
    atomic_store_explicit( &shm_hdr->srv_sleeping, 1u, memory_order_seq_cst );
}

void shm_rpc_leave_sleep(void)
{
    if (!shm_rpc_ready) return;
    atomic_store_explicit( &shm_hdr->srv_sleeping, 0u, memory_order_relaxed );
}

int shm_rpc_has_pending(void)
{
    uint32_t limit = active_word_limit;
    if (!shm_rpc_ready || !limit) return 0;
    for (uint32_t w = 0; w < limit; w++)
    {
        if (atomic_load_explicit( &shm_hdr->pending_bitmap[w], memory_order_seq_cst ))
            return 1;
    }
    return 0;
}

static inline int shm_rpc_has_pending_fast(void)
{
    uint32_t limit = active_word_limit;
    for (uint32_t w = 0; w < limit; w++)
    {
        if (atomic_load_explicit( &shm_hdr->pending_bitmap[w], memory_order_relaxed ))
            return 1;
    }
    return 0;
}

static int shm_rpc_drain_once( int max_requests )
{
    uint32_t limit = active_word_limit;
    int handled = 0;

    for (uint32_t w = 0; w < limit && handled < max_requests; w++)
    {
        uint64_t bits = atomic_load_explicit( &shm_hdr->pending_bitmap[w], memory_order_relaxed );
        if (!bits) continue;

        bits = atomic_exchange_explicit( &shm_hdr->pending_bitmap[w], 0ULL, memory_order_acq_rel );
        while (bits)
        {
            uint32_t bit_idx = (uint32_t)__builtin_ctzll( bits );
            uint32_t slot_id = (w << 6) | bit_idx;
            struct thread *thread;
            struct wine_rpc_slot *slot;
            bits &= bits - 1ULL;

            thread = slot_threads[slot_id];
            if (!thread || thread->shm_rpc_slot != (int)slot_id) continue;

            slot = shm_rpc_slot_ptr( shm_hdr, slot_id );
            if (atomic_load_explicit( &slot->state, memory_order_acquire ) != WINE_RPC_SLOT_REQ_READY)
                continue;

            handle_shm_request( thread, slot );
            handled++;
        }
    }
    return handled;
}

int shm_rpc_drain_and_spin(void)
{
    int total = 0;
    int n;

    if (!shm_rpc_ready || !active_word_limit) return 0;
    if (!shm_rpc_has_pending_fast()) return 0;

    set_current_time();
    n = shm_rpc_drain_once( SHM_RPC_MAX_BATCH );
    if (!n) return 0;
    total += n;

    /* Time-based adaptive spin while a burst is hot: keeps back-to-back RPCs at ~1 us
     * with zero syscalls, then drops immediately to kevent() when quiet for 50 us. */
    while (total < SHM_RPC_MAX_BATCH)
    {
        int found = 0;
        uint64_t deadline = clock_gettime_nsec_np( CLOCK_UPTIME_RAW ) + SHM_RPC_SERVER_SPIN_NS;
        for (;;)
        {
            for (int spin = 0; spin < 64; spin++)
            {
                if (shm_rpc_has_pending_fast())
                {
                    found = 1;
                    break;
                }
                shm_rpc_cpu_relax();
            }
            if (found) break;
            if (clock_gettime_nsec_np( CLOCK_UPTIME_RAW ) >= deadline) break;
        }
        if (!found) break;
        if ((total & 15) == 0)
            set_current_time();
        n = shm_rpc_drain_once( SHM_RPC_MAX_BATCH - total );
        if (!n) break;
        total += n;
    }
    return total > 0;
}

#endif /* __APPLE__ */
