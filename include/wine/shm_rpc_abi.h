/*
 * macOS shared-memory + ulock + Mach doorbell fast-path RPC ABI
 * shared between wineserver (native arm64) and ntdll.so (x86_64/arm64).
 */

#ifndef __WINE_SHM_RPC_ABI_H
#define __WINE_SHM_RPC_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#ifdef __cplusplus
# include <atomic>
# define WINE_RPC_ATOMIC(T) std::atomic<T>
# define WINE_RPC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
#else
# include <stdatomic.h>
# define WINE_RPC_ATOMIC(T) _Atomic T
# define WINE_RPC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define WINE_RPC_SHM_MAGIC       0x57525043u /* 'WRPC' */
#define WINE_RPC_SHM_VERSION     2u
#define WINE_RPC_MAX_SLOTS       4096u
#define WINE_RPC_BITMAP_WORDS    (WINE_RPC_MAX_SLOTS / 64u)
#define WINE_RPC_TID_TABLE_SIZE  16000u
#define WINE_RPC_HEADER_SIZE     32768u
#define WINE_RPC_SLOT_SIZE       4096u
#define WINE_RPC_HDR_BYTES       64u
#define WINE_RPC_PAYLOAD_MAX     3936u
#define WINE_RPC_SHM_TOTAL_SIZE  ((size_t)WINE_RPC_HEADER_SIZE + (size_t)WINE_RPC_MAX_SLOTS * (size_t)WINE_RPC_SLOT_SIZE)

/* "/wine-" + up to 16 hex digits of inode + "-rpc" + NUL = 27 bytes (<= macOS PSHMNAMLEN=31). */
#define WINE_RPC_SHM_NAME_LEN    27u
WINE_RPC_STATIC_ASSERT( WINE_RPC_SHM_NAME_LEN == sizeof("/wine-0123456789abcdef-rpc"), "shm name len" );

static inline void shm_rpc_shm_name( char *name, unsigned long long ino )
{
    if (ino != (unsigned long)ino)
        snprintf( name, WINE_RPC_SHM_NAME_LEN, "/wine-%lx%08lx-rpc",
                  (unsigned long)(ino >> 32), (unsigned long)ino );
    else
        snprintf( name, WINE_RPC_SHM_NAME_LEN, "/wine-%lx-rpc", (unsigned long)ino );
}

static inline const char *shm_rpc_bootstrap_name( const char *shm_name )
{
    return shm_name + 1;
}

enum wine_rpc_slot_state
{
    WINE_RPC_SLOT_IDLE        = 0u,
    WINE_RPC_SLOT_REQ_READY   = 1u,
    WINE_RPC_SLOT_REPLY_READY = 2u,
    WINE_RPC_SLOT_CLOSED      = 3u,
    WINE_RPC_SLOT_WRITING     = 4u,
    WINE_RPC_SLOT_FALLBACK    = 5u,
};

enum wine_rpc_srv_status
{
    WINE_RPC_SRV_ALIVE    = 0u,
    WINE_RPC_SRV_DEAD     = 1u,
    WINE_RPC_SRV_FALLBACK = 2u,
};

static inline uint64_t shm_rpc_pack_state( uint32_t gen, uint32_t state )
{
    return ((uint64_t)gen << 32) | (uint64_t)state;
}

static inline uint32_t shm_rpc_state_of( uint64_t state_gen )
{
    return (uint32_t)(state_gen & 0xffffffffu);
}

static inline uint32_t shm_rpc_gen_of( uint64_t state_gen )
{
    return (uint32_t)(state_gen >> 32);
}

struct wine_rpc_shm_header
{
    /* Cache line 0 (128B on Apple Silicon): server sleep/lifecycle state only */
    WINE_RPC_ATOMIC(uint32_t) magic;
    WINE_RPC_ATOMIC(uint32_t) version;
    WINE_RPC_ATOMIC(uint32_t) srv_sleeping;
    WINE_RPC_ATOMIC(uint32_t) srv_dead;
    uint32_t                  pad0[28];
    /* Cache lines 1..4 (512B, 128B-aligned): pending slot bitmap, isolated from srv_sleeping */
    WINE_RPC_ATOMIC(uint64_t) pending_bitmap[WINE_RPC_BITMAP_WORDS];
    /* Cache line 5+: tid -> slot_id+1 lookup table */
    WINE_RPC_ATOMIC(uint16_t) tid_to_slot[WINE_RPC_TID_TABLE_SIZE];
    uint8_t                   tail_pad[128];
};

struct wine_rpc_slot
{
    WINE_RPC_ATOMIC(uint64_t) state_gen;
    WINE_RPC_ATOMIC(uint32_t) cli_sleeping;
    WINE_RPC_ATOMIC(uint32_t) owner_tid;
    uint32_t                  req_size;
    uint32_t                  rep_size;
    uint32_t                  max_reply_size;
    uint32_t                  reserved;
    unsigned char             req_buf[WINE_RPC_HDR_BYTES];
    unsigned char             rep_buf[WINE_RPC_HDR_BYTES];
    unsigned char             payload[WINE_RPC_PAYLOAD_MAX];
};

WINE_RPC_STATIC_ASSERT( offsetof(struct wine_rpc_shm_header, pending_bitmap) == 128, "pending_bitmap 128B aligned" );
WINE_RPC_STATIC_ASSERT( offsetof(struct wine_rpc_shm_header, tid_to_slot) == 640, "tid_to_slot offset" );
WINE_RPC_STATIC_ASSERT( sizeof(struct wine_rpc_shm_header) == WINE_RPC_HEADER_SIZE, "header size" );
WINE_RPC_STATIC_ASSERT( offsetof(struct wine_rpc_slot, req_buf) == 32, "req_buf offset" );
WINE_RPC_STATIC_ASSERT( offsetof(struct wine_rpc_slot, rep_buf) == 96, "rep_buf offset" );
WINE_RPC_STATIC_ASSERT( offsetof(struct wine_rpc_slot, payload) == 160, "payload offset" );
WINE_RPC_STATIC_ASSERT( sizeof(struct wine_rpc_slot) == WINE_RPC_SLOT_SIZE, "slot size" );

static inline struct wine_rpc_slot *shm_rpc_slot_ptr( struct wine_rpc_shm_header *hdr, uint32_t slot_id )
{
    return (struct wine_rpc_slot *)((unsigned char *)hdr + WINE_RPC_HEADER_SIZE +
                                    (size_t)slot_id * WINE_RPC_SLOT_SIZE);
}

static inline void shm_rpc_cpu_relax( void )
{
#if defined(__aarch64__)
    __asm__ volatile( "yield" ::: "memory" );
#elif defined(__x86_64__) || defined(__i386__)
    __asm__ volatile( "pause" ::: "memory" );
#endif
}

#endif /* __WINE_SHM_RPC_ABI_H */
