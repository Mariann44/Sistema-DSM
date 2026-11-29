/*
 * =================================================
 *
 * Instituto Tecnologico de Costa Rica
 *
 * Campus Central Tecnologico Cartago
 *
 * Escuela de Ingenieria en Computacion
 *
 * IC-6600 Principios de Sistemas Operativos
 *
 * Prof. Ing. Esteban Arias Méndez, M.Sc.
 *
 * Proyecto #1 DSM
 *
 * Sebastián Guillén Guzmán: 2022123818
 * Valeria Mariann Marín Barquero: 2023396060
 *
 * II Semestre 30/11/26
 *
 * =================================================
 */

/* internal.h - tipos y estado global compartidos entre modulos de libdsm. */
#ifndef INTERNAL_H
#define INTERNAL_H
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <stdatomic.h>
#include <pthread.h>
#include <semaphore.h>
#include <time.h>
#include "dsm.h"
#include "protocol.h"

/* Limites fijos del prototipo. MAX_NODES_HARD es 64 porque el copyset del directorio es un mapa
 * de bits de 64 bits (bit i = nodo i). N_LOCKS es la cantidad de semaforos por tabla: varias
 * paginas comparten semaforo (p % N_LOCKS) para no reservar uno por cada pagina del espacio. */
#define MAX_NODES_HARD 64
#define MAX_WAITERS    256
#define N_LOCKS        1024
#define MAX_HOSTS      32
#define MAX_ALLOCS     4096
#define DF_ALLOCATED 0x02
#define DF_RESERVED  0x04  /* reservada por un ALLOC_REQUEST, a la espera de COMMIT o ABORT */

enum { LOG_ERROR = 0, LOG_WARN, LOG_INFO, LOG_DEBUG };
/* Estados de un nodo en la tabla de membresia (las transiciones estan en heartbeat.c). */
enum { N_UNUSED = 0, N_JOINING, N_ALIVE, N_SUSPECT, N_DOWN, N_LEFT };
/* Estados MSI de una pagina en este nodo. PR y PW son transitorios: la pagina ya se pidio al home
 * y se espera la respuesta (de lectura o de escritura). Si otro hilo falla sobre la misma pagina
 * en ese momento, espera el resultado en vez de pedirla otra vez. */
enum { PG_I = 0, PG_S, PG_M, PG_PR, PG_PW };
/* Tipo de espera de cada waiter_t; sirve para reconocer respuestas y para depurar. */
enum { W_PAGE = 1, W_INVAL, W_FETCH, W_JOIN, W_LOCK, W_STATS, W_PAGES, W_BARRIER, W_ALLOC, W_WB, W_FREE };

typedef struct {
    uint32_t page_size, node_mem_mb, max_global_mb;
    uint16_t max_nodes;
    uint64_t base_addr;
    char hosts[MAX_HOSTS][64]; int n_hosts;
    uint16_t port_base, port_range, slots_per_host;
    uint32_t cache_max_pages;
    uint16_t service_threads;
    uint32_t hb_interval_ms, suspect_after_ms, hb_timeout_ms;
    uint32_t join_timeout_ms, request_timeout_ms, max_retries;
    uint8_t http_enabled;
    char log_level[8]; int log_lvl;
    uint64_t config_hash;
} dsm_config_t;

/* Lo que este nodo sabe de cada pagina del espacio global, la tenga o no. Hay una entrada por
 * pagina en todos los nodos, por eso se mantiene chica. */
typedef struct { /* 20 bytes */
    uint8_t state, flags; uint16_t reserved;
    uint32_t version, waiter_idx, cache_seq, lru_next;  /* cache_seq: entrada vigente en la cola de la cache */
} local_page_t;

/* Entrada del directorio, solo significativa en el home de la pagina. copyset son los nodos con
 * copia S, owner es quien la tiene en M (NONE_OWNER si nadie) y version sube con cada escritura
 * concedida. flags guarda si la pagina esta asignada o reservada. */
typedef struct { /* 16 bytes, solo en el home */
    uint64_t copyset; uint32_t version; uint16_t owner; uint8_t flags, reserved;
} dir_entry_t;

typedef struct {
    uint16_t node_id; uint8_t state, slot;
    uint32_t ipv4; /* orden de host */
    uint16_t data_port, hb_port, ctl_port, http_port;
    uint32_t first_page, num_pages, free_pages;
    uint32_t os_pid;      /* PID del proceso del SO que corre este nodo */
    int data_fd;
    int hb_fd;            /* conexion de salida hacia su HB_PORT (solo latidos); -1 si no hay */
    uint64_t last_hb_ms;  /* ultimo latido recibido de este nodo (CLOCK_MONOTONIC) */
    pthread_mutex_t send_lock;
} node_entry_t;

/* Un waiter_t es la forma de esperar una respuesta. El hilo que pide reserva uno, envia el mensaje
 * con su request_id y se duerme en el semaforo. El hilo de red, al recibir la respuesta con ese
 * request_id, copia los datos en reply_buf y hace sem_post. pending_acks permite esperar varias
 * respuestas con un solo waiter, por ejemplo un ACK por cada copia invalidada. */
typedef struct {
    sem_t sem; uint32_t request_id, page_id;
    uint16_t dst_node; uint8_t kind, in_use;
    int16_t status; uint16_t pending_acks;
    void *reply_buf; uint32_t reply_cap, reply_len;
} waiter_t;

typedef struct {
    _Atomic uint64_t read_faults, write_faults, pages_sent, pages_received,
        inv_sent, inv_received, bytes_sent, bytes_received, fault_us, msgs_sent;
} stats_t;

/* Una asignacion (dsm_alloc). Tabla replicada en todos los nodos, ordenada por first_page. */
typedef struct { /* 32 bytes */
    uint64_t alloc_id;    /* node_id en los 16 bits altos, contador local en los 48 bajos */
    uint64_t size_bytes;
    uint32_t dsm_pid;     /* (node_id << 16) | (pid & 0xFFFF) */
    uint32_t first_page, num_pages, reserved;
} alloc_entry_t;

typedef struct {
    uint32_t page_id;
    uint8_t state;
    uint8_t allocated;
    uint16_t owner;
    uint32_t version;
    uint16_t home;
} page_info_t;

/* Estado global del nodo. Hay una sola instancia (G) por proceso porque cada proceso es un nodo.
 * app es la vista que usa la aplicacion, con mprotect segun el estado MSI de cada pagina. sys es
 * la misma memoria vista siempre con lectura y escritura: el DSM copia paginas por ahi sin
 * provocar fallos. Como ambas vistas mapean el mismo memfd, lo escrito en una se ve en la otra. */
typedef struct {
    dsm_config_t cfg;
    int inited; volatile int running;
    uint16_t me; int slot, is_founder, listen_fd, hb_listen_fd;
    uint32_t my_ip;
    int memfd; uint8_t *app, *sys; size_t span; uint32_t max_pages;
    local_page_t *pages; dir_entry_t *dir;
    sem_t page_locks[N_LOCKS], dir_locks[N_LOCKS];
    node_entry_t nodes[MAX_NODES_HARD]; int n_nodes; pthread_mutex_t nodes_mx;
    waiter_t waiters[MAX_WAITERS]; pthread_mutex_t waiters_mx; _Atomic uint32_t next_rid;
    pthread_t listener_th, svc_th[32], hb_th, ctl_th; volatile int hb_running, ctl_running;
    int ctl_listen_fd;
    uint32_t slice_first, slice_num;
    pthread_mutex_t alloc_mx;                       /* reservas del home, slice_free y alloc_counter */
    uint32_t slice_free;                            /* paginas del slice propio sin asignar ni reservar */
    uint64_t alloc_counter;
    alloc_entry_t allocs[MAX_ALLOCS]; int n_allocs; pthread_rwlock_t allocs_rw;
    stats_t st;
} dsm_ctx_t;
extern dsm_ctx_t G;

#define LOG(lvl, ...) do { if ((lvl) <= G.cfg.log_lvl) { \
    fprintf(stderr, "[dsm n%u] ", (unsigned)G.me); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr);} } while (0)

static inline uint8_t *app_addr(uint32_t p) { return G.app + (size_t)p * G.cfg.page_size; }
static inline uint8_t *sys_addr(uint32_t p) { return G.sys + (size_t)p * G.cfg.page_size; }
/* plock protege el estado local de una pagina y dlock su entrada de directorio en el home. Con
 * plock tomado nunca se espera la respuesta de otro nodo; con dlock si (el home lo mantiene
 * mientras pide la pagina o invalida copias), por eso dlock solo se toma fuera del hilo de red. */
static inline sem_t *plock(uint32_t p) { return &G.page_locks[p % N_LOCKS]; }
static inline sem_t *dlock(uint32_t p) { return &G.dir_locks[p % N_LOCKS]; }
uint64_t now_ms(void);

/* config.c */
int config_load(const char *path, dsm_config_t *c);
/* net.c */
int net_start(void); void net_stop(void);
int net_connect(uint32_t ipv4, uint16_t port, int timeout_ms);
void net_add_fd(int fd);
int send_msg_fd(int fd, pthread_mutex_t *mx, int type, int flags, uint32_t rid, uint32_t page,
                int status, const void *a, uint32_t alen, const void *b, uint32_t blen);
int send_msg_node(int node, int type, int flags, uint32_t rid, uint32_t page, int status,
                  const void *a, uint32_t alen, const void *b, uint32_t blen);
waiter_t *waiter_get(int kind, int dst, uint32_t page, void *buf, uint32_t cap, uint16_t acks);
void waiter_put(waiter_t *w);
void waiter_complete(const msg_header_t *h, const uint8_t *pl, uint32_t len);
void waiter_fail_node(int node);
int waiter_wait(waiter_t *w, uint32_t ms);
void stats_on_request(const msg_header_t *h);
void fill_local_stats(dsm_stats_t *o);
/* membership.c */
int membership_start(void); int membership_join(void);
int home_of(uint32_t page);
void membership_on_join_ack(int fd, const msg_header_t *h, const uint8_t *pl, uint32_t len);
void membership_on_node_joined(const uint8_t *pl, uint32_t len);
void membership_on_leave(int src); void membership_on_conn_closed(int fd);
void membership_serve_join(int fd, const msg_header_t *h, const uint8_t *pl);
void membership_broadcast(int type);
const char *node_state_name(int st);
/* sync.c */
void sync_on_acquire(const msg_header_t *h, const uint8_t *pl, uint32_t len);
void sync_on_release(const msg_header_t *h, const uint8_t *pl, uint32_t len);
void sync_on_barrier_enter(const msg_header_t *h, const uint8_t *pl, uint32_t len);
void sync_node_down(int node);
/* heartbeat.c */
int heartbeat_start(void); void heartbeat_stop(void);
/* ctl.c */
int ctl_start(void); void ctl_stop(void);
/* pager.c */
int pager_init(void); void pager_shutdown(void);
void pager_init_slice(uint32_t first, uint32_t num);
void pager_on_page_data(const msg_header_t *h, const uint8_t *pl, uint32_t len);
void pager_on_fetch(const msg_header_t *h);
void pager_on_invalidate(const msg_header_t *h);
void pager_serve_request(const msg_header_t *h);
void pager_serve_pages_request(const msg_header_t *h);
uint32_t pager_collect_pages(uint8_t *buf, uint32_t cap);
uint32_t pager_free_pages(void);
void pager_update_self_free(void);
/* tabla de asignaciones replicada (pager.c) */
static inline dsm_pid_t make_dsm_pid(uint16_t node, uint32_t os_pid) { return ((uint32_t)node << 16) | (os_pid & 0xFFFF); }
void alloc_wire(uint8_t *b, const alloc_entry_t *a);
void alloc_unwire(const uint8_t *b, alloc_entry_t *a);
int  alloc_table_add(const alloc_entry_t *a);
int  alloc_table_find(uint32_t page, alloc_entry_t *out);
int  alloc_table_snapshot(alloc_entry_t *out, int cap);
void alloc_table_remove_node(uint16_t node);
void pager_on_alloc_commit(const uint8_t *pl, uint32_t len);
void pager_serve_writeback(const msg_header_t *h, const uint8_t *pl, uint32_t len);
void pager_writeback_all(void);
uint64_t pager_flush(void);
uint32_t pager_reclaim(uint32_t first, uint32_t num);
void pager_wait_reclaim(void);
int alloc_table_remove(uint64_t alloc_id);
/* alloc.c: asignacion distribuida en dos fases (ALLOC_REQUEST/REPLY/COMMIT/ABORT) */
int  alloc_distributed(size_t size, void **out);
void alloc_on_request(const msg_header_t *h, const uint8_t *pl, uint32_t len);
void alloc_on_abort(const uint8_t *pl, uint32_t len);
void alloc_home_commit(uint64_t alloc_id);
void alloc_node_down(int node);
int  alloc_free(void *ptr);
void alloc_serve_free(const msg_header_t *h, const uint8_t *pl, uint32_t len);
void alloc_on_free_commit(const uint8_t *pl, uint32_t len);
#endif
