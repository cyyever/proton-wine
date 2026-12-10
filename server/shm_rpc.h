/*
 * macOS shared-memory + ulock + Mach doorbell fast-path RPC (server side)
 */

#ifndef __WINE_SERVER_SHM_RPC_H
#define __WINE_SERVER_SHM_RPC_H

#include "thread.h"

#ifdef __APPLE__
# include <mach/port.h>
# include "wine/shm_rpc_abi.h"

extern int do_shm_rpc(void);
extern void shm_rpc_init(void);
extern int shm_rpc_is_ready(void);
extern mach_port_t shm_rpc_get_doorbell_pset(void);
extern void shm_rpc_drain_doorbell(void);
extern void shm_rpc_attach_thread( struct thread *thread );
extern void shm_rpc_detach_thread( struct thread *thread );
extern int shm_rpc_is_shm_ptr( const void *ptr );
extern void shm_rpc_enter_sleep(void);
extern void shm_rpc_leave_sleep(void);
extern int shm_rpc_has_pending(void);
extern int shm_rpc_drain_and_spin(void);
extern void shm_rpc_disable_fallback(void);
extern void handle_shm_request( struct thread *thread, struct wine_rpc_slot *slot, uint32_t gen );
#else
static inline int do_shm_rpc(void) { return 0; }
static inline void shm_rpc_init(void) {}
static inline int shm_rpc_is_ready(void) { return 0; }
static inline void shm_rpc_attach_thread( struct thread *thread ) { (void)thread; }
static inline void shm_rpc_detach_thread( struct thread *thread ) { (void)thread; }
static inline int shm_rpc_is_shm_ptr( const void *ptr ) { (void)ptr; return 0; }
static inline void shm_rpc_enter_sleep(void) {}
static inline void shm_rpc_leave_sleep(void) {}
static inline int shm_rpc_has_pending(void) { return 0; }
static inline int shm_rpc_drain_and_spin(void) { return 0; }
static inline void shm_rpc_disable_fallback(void) {}
#endif

#endif /* __WINE_SERVER_SHM_RPC_H */
