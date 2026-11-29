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

/* pager.c - doble mapeo (memfd), manejador de SIGSEGV, tabla de paginas local,
 * maquina de estados MSI y directorio del home. */
#include "internal.h"
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif
#define NONE_OWNER 0xFFFF

/* Permiso de la vista de aplicacion para cada estado: M lectura y escritura, S solo lectura y el
 * resto (I, PR, PW) sin acceso, para que cualquier acceso a esas paginas provoque SIGSEGV. */
static inline int prot_of(int st) { return st == PG_M ? (PROT_READ | PROT_WRITE) : st == PG_S ? PROT_READ : PROT_NONE; }

/* Diagnostico sin malloc/printf: el manejador no puede devolver un error a la aplicacion. */
static void fatal_fault(uint32_t p, int home, const char *cause) {
    char b[256];
    int n = snprintf(b, sizeof b, "[dsm n%u] FALLO FATAL: addr=%p page_id=%u home=%d causa=%s\n",
                     (unsigned)G.me, (void *)app_addr(p), p, home, cause);
    if (write(2, b, n) < 0) { }
    abort();
}

/* Cambia el estado local de una pagina junto con su permiso. */
static void local_set(uint32_t p, int st) {
    sem_wait(plock(p));
    mprotect(app_addr(p), G.cfg.page_size, prot_of(st));
    G.pages[p].state = st;
    sem_post(plock(p));
}

static void cache_note(uint32_t p);

/* ---------- home: operaciones del directorio (con dir_locks[p] tomado) ---------- */
/* Pide la pagina al nodo que la tiene en M. Con inval=1 ese nodo la pierde (pasa a I); con
 * inval=0 se queda con una copia S. Los datos se guardan en la vista de sistema del home, que es
 * la copia de referencia. */
static int fetch_from(uint32_t p, int owner, int inval) {
    if (owner == G.me) { local_set(p, inval ? PG_I : PG_S); return DSM_OK; }
    uint32_t ps = G.cfg.page_size; uint8_t *tmp = malloc(4 + ps); int rc = DSM_E_TIMEOUT;
    if (!tmp) return DSM_E_NOMEM;
    for (uint32_t t = 0; t < G.cfg.max_retries && rc == DSM_E_TIMEOUT; t++) {
        waiter_t *w = waiter_get(W_FETCH, owner, p, tmp, 4 + ps, 1);
        if (!w) { rc = DSM_E_NOMEM; break; }
        rc = send_msg_node(owner, MSG_PAGE_FETCH, inval ? F_FETCH_INVAL : 0, w->request_id, p, 0, NULL, 0, NULL, 0);
        if (rc == DSM_OK) {
            rc = waiter_wait(w, G.cfg.request_timeout_ms);
            if (rc == DSM_OK) { rc = w->status; if (rc == DSM_OK && w->reply_len != 4 + ps) rc = DSM_E_BAD_MSG; }
        }
        waiter_put(w);
    }
    if (rc == DSM_OK) memcpy(sys_addr(p), tmp + 4, ps);
    free(tmp);
    return rc;
}

/* Envia INVALIDATE a cada nodo de la mascara y espera un ACK por cada uno. La escritura no se
 * concede hasta que llegan todos: eso garantiza que nadie siga leyendo un valor viejo. */
static int invalidate_set(uint32_t p, uint64_t mask) {
    if (mask & (1ULL << G.me)) { local_set(p, PG_I); mask &= ~(1ULL << G.me); }
    int count = __builtin_popcountll(mask);
    if (!count) return DSM_OK;
    waiter_t *w = waiter_get(W_INVAL, NODE_UNKNOWN, p, NULL, 0, count);
    if (!w) return DSM_E_NOMEM;
    for (int i = 0; i < MAX_NODES_HARD; i++) {
        if (!(mask & (1ULL << i))) continue;
        atomic_fetch_add(&G.st.inv_sent, 1);
        if (send_msg_node(i, MSG_INVALIDATE, 0, w->request_id, p, 0, NULL, 0, NULL, 0) != DSM_OK) {
            msg_header_t fake = { .type = MSG_INVALIDATE_ACK, .request_id = w->request_id }; /* nodo caido: no hay quien invalidar */
            waiter_complete(&fake, NULL, 0);
        }
    }
    int rc = waiter_wait(w, G.cfg.request_timeout_ms * 2);
    if (rc == DSM_OK) rc = w->status;
    waiter_put(w);
    return rc;
}

/* Atiende una solicitud (lectura o escritura) de R sobre la pagina p. Logica del directorio:
 *   - Lectura: si alguien la tiene en M se le pide y queda en S; el solicitante entra al
 *     copyset y recibe los datos.
 *   - Escritura: se le quita al dueno anterior, se invalidan todas las copias S y el
 *     solicitante queda como unico dueno. Si ya tenia una copia valida no se le reenvian datos. */
static int home_serve(uint32_t p, uint16_t R, int write, int has_copy, int *has_data, int *grant_w, uint32_t *ver) {
    dir_entry_t *d = &G.dir[p]; uint64_t bit = 1ULL << R; int rc = DSM_OK;
    *has_data = 0; *grant_w = write;
    /* DF_RESERVED tambien vale: el COMMIT y la primera solicitud del que asigno pueden cruzarse */
    if (!(__atomic_load_n(&d->flags, __ATOMIC_ACQUIRE) & (DF_ALLOCATED | DF_RESERVED))) return DSM_E_INVAL;
    if (!write) {
        if (d->owner == R) { *grant_w = 1; goto out; } /* reintento tardio: ya es dueno */
        if (d->owner != NONE_OWNER) {
            if ((rc = fetch_from(p, d->owner, 0))) return rc;
            d->copyset |= 1ULL << d->owner; d->owner = NONE_OWNER;
        }
        d->copyset |= bit; *has_data = 1;
        if (R == G.me) local_set(p, PG_S);
    } else {
        uint16_t prev = d->owner;
        if (prev != NONE_OWNER && prev != R) { if ((rc = fetch_from(p, prev, 1))) return rc; d->owner = NONE_OWNER; }
        int had = (d->copyset & bit) != 0;
        if ((rc = invalidate_set(p, d->copyset & ~bit))) return rc;
        d->copyset = 0; d->owner = R; d->version++;
        if (R == G.me) local_set(p, PG_M);
        *has_data = !((has_copy && had) || prev == R);
    }
out:
    *ver = d->version;
    return DSM_OK;
}

/* PAGE_REQUEST en el home. Corre en un hilo de servicio porque puede tener que esperar el FETCH
 * o las invalidaciones de otros nodos. */
void pager_serve_request(const msg_header_t *h) {
    uint32_t p = h->page_id; uint16_t R = h->src_node;
    int has_data = 0, gw = 0, rc; uint32_t ver = 0; uint8_t vb[4];
    if (home_of(p) != G.me) { send_msg_node(R, MSG_PAGE_DATA, 0, h->request_id, p, DSM_E_INVAL, NULL, 0, NULL, 0); return; }
    sem_wait(dlock(p)); /* se mantiene hasta enviar PAGE_DATA: asi el orden en el socket es el del directorio */
    rc = home_serve(p, R, (h->flags & F_WRITE) != 0, (h->flags & F_HAS_COPY) != 0, &has_data, &gw, &ver);
    if (rc != DSM_OK) send_msg_node(R, MSG_PAGE_DATA, 0, h->request_id, p, rc, NULL, 0, NULL, 0);
    else {
        put32(vb, ver);
        send_msg_node(R, MSG_PAGE_DATA, (gw ? F_WRITE : 0) | (has_data ? F_HAS_DATA : 0), h->request_id, p, DSM_OK,
                      vb, 4, has_data ? sys_addr(p) : NULL, has_data ? G.cfg.page_size : 0);
        if (has_data) atomic_fetch_add(&G.st.pages_sent, 1);
    }

    sem_post(dlock(p));
}

uint32_t pager_collect_pages(uint8_t *buf, uint32_t cap) {
    uint32_t count = 0;
    uint32_t first = G.slice_first;
    uint32_t end = first + G.slice_num;
    if (cap < PAGE_INFO_WIRE_LEN) return 0;

    for (uint32_t p = first; p < end; p++) {
        uint16_t owner;
        uint32_t version;
        uint8_t allocated;
        sem_wait(dlock(p));
        allocated = (G.dir[p].flags & DF_ALLOCATED) != 0;
        owner = G.dir[p].owner;
        version = G.dir[p].version;
        sem_post(dlock(p));
        if (!allocated) continue;
        if (count > (cap - PAGE_INFO_WIRE_LEN) / PAGE_INFO_WIRE_LEN) break;

        uint8_t *out = buf + count * PAGE_INFO_WIRE_LEN;
        put32(out, p);
        out[4] = G.pages[p].state;
        out[5] = allocated;
        put16(out + 6, owner);
        put32(out + 8, version);
        put16(out + 12, G.me);
        put16(out + 14, 0);
        count++;
    }
    return count * PAGE_INFO_WIRE_LEN;
}

void pager_serve_pages_request(const msg_header_t *h) {
    uint8_t *payload = malloc(MAX_PAYLOAD);
    if (!payload) {
        send_msg_node(h->src_node, MSG_PAGES_REPLY, 0, h->request_id, 0, DSM_E_NOMEM, NULL, 0, NULL, 0);
        return;
    }
    uint32_t len = pager_collect_pages(payload, MAX_PAYLOAD);
    send_msg_node(h->src_node, MSG_PAGES_REPLY, 0, h->request_id, 0, DSM_OK, payload, len, NULL, 0);
    free(payload);
}

/* ---------- nodo con copia: mensajes del hilo de red (hoja, nunca esperan a otro nodo) ---------- */
void pager_on_fetch(const msg_header_t *h) {
    uint32_t p = h->page_id; int inval = (h->flags & F_FETCH_INVAL) != 0; uint8_t vb[4];
    sem_wait(plock(p));
    mprotect(app_addr(p), G.cfg.page_size, inval ? PROT_NONE : PROT_READ); /* primero bloquea escrituras, luego copia */
    G.pages[p].state = inval ? PG_I : PG_S;
    put32(vb, G.pages[p].version);
    send_msg_node(h->src_node, MSG_PAGE_FETCH_REPLY, 0, h->request_id, p, DSM_OK, vb, 4, sys_addr(p), G.cfg.page_size);
    sem_post(plock(p));
    atomic_fetch_add(&G.st.pages_sent, 1);
}

/* INVALIDATE: si la tenemos en S se quita el permiso y pasa a I. Siempre se confirma con
 * INVALIDATE_ACK, aunque no haya habido nada que invalidar. */
void pager_on_invalidate(const msg_header_t *h) {
    uint32_t p = h->page_id;
    sem_wait(plock(p));
    int st = G.pages[p].state;
    if (st == PG_S) { mprotect(app_addr(p), G.cfg.page_size, PROT_NONE); G.pages[p].state = PG_I; }
    else if (st == PG_PW) mprotect(app_addr(p), G.cfg.page_size, PROT_NONE); /* copia S vieja; el home enviara datos */
    /* PR: la invalidacion es anterior a la concesion (FIFO en el socket del home). M: no deberia ocurrir. */
    sem_post(plock(p));
    atomic_fetch_add(&G.st.inv_received, 1);
    send_msg_node(h->src_node, MSG_INVALIDATE_ACK, 0, h->request_id, p, DSM_OK, NULL, 0, NULL, 0);
}

static int waiter_pending(uint32_t rid) {
    int r = 0;
    pthread_mutex_lock(&G.waiters_mx);
    for (int i = 0; i < MAX_WAITERS; i++) if (G.waiters[i].in_use && G.waiters[i].request_id == rid && G.waiters[i].kind == W_PAGE) r = 1;
    pthread_mutex_unlock(&G.waiters_mx);
    return r;
}

/* Respuesta a un PAGE_REQUEST nuestro: se copian los datos en la vista de sistema, se fija el
 * estado (M o S) y se abre el permiso. Recien entonces se despierta al hilo que fallo; al volver
 * del manejador el procesador repite la instruccion y esta vez funciona. */
void pager_on_page_data(const msg_header_t *h, const uint8_t *pl, uint32_t len) {
    uint32_t p = h->page_id, ps = G.cfg.page_size;
    if (!waiter_pending(h->request_id)) return; /* respuesta tardia: se descarta */
    sem_wait(plock(p));
    local_page_t *lp = &G.pages[p];
    if (h->status != DSM_OK) { mprotect(app_addr(p), ps, PROT_NONE); lp->state = PG_I; }
    else if (lp->state == PG_PR || lp->state == PG_PW) {
        if ((h->flags & F_HAS_DATA) && len >= 4 + ps) memcpy(sys_addr(p), pl + 4, ps);
        if (len >= 4) lp->version = get32(pl);
        lp->state = (h->flags & F_WRITE) ? PG_M : PG_S;
        mprotect(app_addr(p), ps, prot_of(lp->state));
        cache_note(p);
        if (h->flags & F_HAS_DATA) atomic_fetch_add(&G.st.pages_received, 1);
    }
    sem_post(plock(p));
    waiter_complete(h, NULL, 0); /* despierta al hilo que fallo */
}

/* ---------- cache de paginas remotas (CACHE_MAX_PAGES) y PAGE_WRITEBACK ----------
 * Cada pagina remota que llega (PAGE_DATA) entra al final de una cola FIFO. Cuando la cola supera
 * CACHE_MAX_PAGES, el hilo que acaba de resolver un fallo expulsa las mas antiguas:
 *   - una copia S se descarta sin red (el home la sigue teniendo en el copyset; una invalidacion
 *     futura sobre una pagina en I solo se confirma);
 *   - una pagina en M se devuelve a su home con PAGE_WRITEBACK, y el home vuelve a ser su dueno.
 * Mientras dura el writeback la pagina queda en PW, asi que un fallo sobre ella espera igual que
 * con una solicitud en curso. dsm_finalize usa el mismo writeback para todas sus paginas M remotas. */
#define WB_BATCH 32
typedef struct { uint32_t page, seq; } cache_ent_t;
static cache_ent_t *cring; static uint32_t c_cap, c_head, c_count, c_seq;
static pthread_mutex_t c_mx = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t n_evict_s, n_evict_m, n_wb_finalize, n_wb_received;

/* Con plock(p) tomado. */
static void cache_note(uint32_t p) {
    pthread_mutex_lock(&c_mx);
    uint32_t seq = ++c_seq;
    if (cring && c_count < c_cap) { cring[(c_head + c_count++) % c_cap] = (cache_ent_t){ p, seq }; G.pages[p].cache_seq = seq; }
    pthread_mutex_unlock(&c_mx);
}

static int node_usable(int n) {
    pthread_mutex_lock(&G.nodes_mx);
    int st = (n >= 0 && n < G.n_nodes) ? G.nodes[n].state : N_UNUSED;
    pthread_mutex_unlock(&G.nodes_mx);
    return st == N_ALIVE || st == N_SUSPECT;
}

/* Devuelve a su home las paginas de pg[] (ya en PW y con PROT_NONE). Agrupa por home y espera un
 * WRITEBACK_ACK por pagina. Al terminar, las paginas que siguen en PW pasan a I. */
static int writeback_pages(const uint32_t *pg, int n) {
    int done = 0, lost = 0;
    uint8_t sent[WB_BATCH] = { 0 };
    for (int i = 0; i < n; i++) {
        if (sent[i]) continue;
        int home = home_of(pg[i]), k = 0;
        for (int j = i; j < n; j++) if (!sent[j] && home_of(pg[j]) == home) k++;
        waiter_t *w = node_usable(home) ? waiter_get(W_WB, home, pg[i], NULL, 0, k) : NULL;
        for (int j = i; j < n; j++) {
            if (sent[j] || home_of(pg[j]) != home) continue;
            sent[j] = 1;
            if (!w) { lost++; continue; }
            if (send_msg_node(home, MSG_PAGE_WRITEBACK, F_HAS_DATA, w->request_id, pg[j], DSM_OK,
                              NULL, 0, sys_addr(pg[j]), G.cfg.page_size) != DSM_OK) {
                msg_header_t fake = { .type = MSG_WRITEBACK_ACK, .request_id = w->request_id, .status = DSM_E_NODE_DOWN };
                waiter_complete(&fake, NULL, 0);
            }
        }
        if (w) {
            int rc = waiter_wait(w, G.cfg.request_timeout_ms * 2);
            if (rc == DSM_OK) rc = w->status;
            waiter_put(w);
            if (rc == DSM_OK) done += k;
            else { lost += k; LOG(LOG_DEBUG, "writeback de %d páginas al nodo %d: %s", k, home, dsm_strerror(rc)); }
        }
    }
    for (int i = 0; i < n; i++) {
        sem_wait(plock(pg[i]));
        if (G.pages[pg[i]].state == PG_PW) G.pages[pg[i]].state = PG_I;
        sem_post(plock(pg[i]));
    }
    if (lost) LOG(LOG_WARN, "%d páginas modificadas no se pudieron devolver a su home", lost);
    return done;
}

/* Marca p para writeback si es una pagina remota en M. Devuelve 1 si la marco. */
static int take_for_writeback(uint32_t p) {
    local_page_t *lp = &G.pages[p];
    if (lp->state != PG_M || home_of(p) == G.me) return 0;
    mprotect(app_addr(p), G.cfg.page_size, PROT_NONE);   /* primero bloquea escrituras */
    lp->state = PG_PW;
    return 1;
}

/* Reemplazo FIFO de la cache de paginas remotas. Una copia S se descarta sin avisar (el home
 * tiene los datos); una pagina en M primero se devuelve al home con PAGE_WRITEBACK, en lotes de
 * WB_BATCH. cache_seq detecta entradas viejas del anillo: si la pagina se fue y volvio, solo
 * cuenta la entrada mas reciente. */
static void cache_evict(void) {
    uint32_t wb[WB_BATCH]; int nwb = 0;
    for (int k = 0; k < 4 * WB_BATCH; k++) {
        pthread_mutex_lock(&c_mx);
        if (c_count <= G.cfg.cache_max_pages) { pthread_mutex_unlock(&c_mx); break; }
        cache_ent_t e = cring[c_head]; c_head = (c_head + 1) % c_cap; c_count--;
        pthread_mutex_unlock(&c_mx);
        uint32_t p = e.page;
        sem_wait(plock(p));
        local_page_t *lp = &G.pages[p];
        if (lp->cache_seq == e.seq && home_of(p) != G.me) {   /* entrada vigente (no reemplazada por otra llegada) */
            if (lp->state == PG_S) { mprotect(app_addr(p), G.cfg.page_size, PROT_NONE); lp->state = PG_I; atomic_fetch_add(&n_evict_s, 1); }
            else if (take_for_writeback(p)) { wb[nwb++] = p; atomic_fetch_add(&n_evict_m, 1); }
        }
        sem_post(plock(p));
        if (nwb == WB_BATCH) { writeback_pages(wb, nwb); nwb = 0; }
    }
    if (nwb) writeback_pages(wb, nwb);
}

/* dsm_flush / dsm_finalize: todas las paginas remotas en M vuelven a su home. Devuelve cuantas volvieron. */
uint64_t pager_flush(void) {
    uint32_t wb[WB_BATCH]; int nwb = 0; uint64_t total = 0;
    for (uint32_t p = 0; p < G.max_pages; p++) {
        if (G.pages[p].state != PG_M) continue;
        sem_wait(plock(p));
        int t = take_for_writeback(p);
        sem_post(plock(p));
        if (t) wb[nwb++] = p;
        if (nwb == WB_BATCH) { total += writeback_pages(wb, nwb); nwb = 0; }
    }
    if (nwb) total += writeback_pages(wb, nwb);
    n_wb_finalize += total;
    return total;
}

/* dsm_finalize: ultimo writeback (normalmente vacio si la aplicacion llamo a dsm_flush) y resumen de la cache. */
void pager_writeback_all(void) {
    pager_flush();
    LOG(LOG_INFO, "caché: %llu copias S descartadas, %llu páginas M devueltas por reemplazo, %llu devueltas al salir, %llu recibidas como home",
        (unsigned long long)n_evict_s, (unsigned long long)n_evict_m, (unsigned long long)n_wb_finalize, (unsigned long long)n_wb_received);
}

/* PAGE_WRITEBACK en el home (hilo de servicio: toma dlock, que puede estar ocupado esperando red). */
void pager_serve_writeback(const msg_header_t *h, const uint8_t *pl, uint32_t len) {
    uint32_t p = h->page_id; uint16_t X = h->src_node; int rc = DSM_OK;
    if (p >= G.max_pages || home_of(p) != G.me) rc = DSM_E_INVAL;
    else {
        sem_wait(dlock(p));
        dir_entry_t *d = &G.dir[p];
        if (h->flags & F_HAS_DATA) {
            /* Si el dueno ya cambio (el home la pidio con FETCH mientras tanto), el writeback es viejo y se ignora. */
            if (len >= G.cfg.page_size && d->owner == X) {
                memcpy(sys_addr(p), pl, G.cfg.page_size);
                d->owner = G.me; d->copyset = 0;
                local_set(p, PG_M);
                atomic_fetch_add(&n_wb_received, 1);
            }
        } else d->copyset &= ~(1ULL << X);
        sem_post(dlock(p));
    }
    send_msg_node(X, MSG_WRITEBACK_ACK, 0, h->request_id, p, rc, NULL, 0, NULL, 0);
}

/* ---------- lado que falla ---------- */
/* Envia PAGE_REQUEST al home y espera PAGE_DATA. Si se agota el plazo se reintenta con un
 * request_id nuevo, hasta MAX_RETRIES veces; si despues llega la respuesta vieja, se descarta. */
static int remote_request(uint32_t p, int home, int write, int has_copy) {
    int rc = DSM_E_TIMEOUT;
    for (uint32_t t = 0; t < G.cfg.max_retries && rc == DSM_E_TIMEOUT; t++) {
        waiter_t *w = waiter_get(W_PAGE, home, p, NULL, 0, 1);
        if (!w) return DSM_E_NOMEM;
        rc = send_msg_node(home, MSG_PAGE_REQUEST, (write ? F_WRITE : 0) | (has_copy ? F_HAS_COPY : 0), w->request_id, p, 0, NULL, 0, NULL, 0);
        if (rc == DSM_OK) { rc = waiter_wait(w, G.cfg.request_timeout_ms); if (rc == DSM_OK) rc = w->status; }
        waiter_put(w); /* cada reintento usa un request_id nuevo */
    }
    return rc;
}

/* Resuelve un fallo de pagina en el hilo de la aplicacion que fallo. El ciclo se repite hasta
 * que la pagina tiene el permiso necesario: puede dar varias vueltas si otro hilo la estaba
 * pidiendo o si llego una invalidacion en medio. Al final, si la cache de paginas remotas paso
 * su limite, este mismo hilo expulsa las mas viejas. */
static void fault_page(uint32_t p, int write) {
    struct timespec t0, t1; clock_gettime(CLOCK_MONOTONIC, &t0);
    uint64_t deadline = now_ms() + (uint64_t)G.cfg.request_timeout_ms * G.cfg.max_retries;
    atomic_fetch_add(write ? &G.st.write_faults : &G.st.read_faults, 1);
    for (;;) {
        sem_wait(plock(p));
        int st = G.pages[p].state;
        if (st == PG_M || (st == PG_S && !write)) { sem_post(plock(p)); break; }
        int home = home_of(p);
        if (home < 0) { sem_post(plock(p)); fatal_fault(p, home, "pagina fuera del espacio global"); }
        if (home == G.me) { /* el solicitante es el propio home: mismo procedimiento sin red */
            sem_post(plock(p));
            int hd, gw, rc; uint32_t ver;
            sem_wait(dlock(p)); rc = home_serve(p, G.me, write, 0, &hd, &gw, &ver); sem_post(dlock(p));
            if (rc) fatal_fault(p, home, rc == DSM_E_INVAL ? "pagina no asignada" : "error en el directorio local");
            continue;
        }
        if (st == PG_PR || st == PG_PW) { /* otro hilo ya la pidio: esperar el resultado */
            sem_post(plock(p));
            if (now_ms() > deadline) fatal_fault(p, home, "timeout esperando otra solicitud en curso");
            usleep(100); continue;
        }
        int has_copy = (st == PG_S);
        G.pages[p].state = write ? PG_PW : PG_PR;
        sem_post(plock(p));
        int rc = remote_request(p, home, write, has_copy);
        if (rc) fatal_fault(p, home, rc == DSM_E_NODE_DOWN ? "nodo home caido" : rc == DSM_E_INVAL ? "pagina no asignada" :
                                      rc == DSM_E_TIMEOUT ? "timeout (MAX_RETRIES agotados)" : "error de red");
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    atomic_fetch_add(&G.st.fault_us, (t1.tv_sec - t0.tv_sec) * 1000000ULL + (t1.tv_nsec - t0.tv_nsec) / 1000);
    if (__atomic_load_n(&c_count, __ATOMIC_RELAXED) > G.cfg.cache_max_pages) cache_evict();
}

/* Manejador de SIGSEGV. Si la direccion no es del espacio DSM es un error real de la aplicacion:
 * se restaura el manejador por defecto y al volver la instruccion falla otra vez y el proceso
 * termina como siempre. Si es del DSM se calcula la pagina y, en x86-64, el bit 1 del codigo de
 * error (REG_ERR) dice si el acceso fue una escritura. */
static void segv_handler(int sig, siginfo_t *si, void *uc) {
    (void)sig;
    uintptr_t a = (uintptr_t)si->si_addr, base = (uintptr_t)G.app;
    if (a < base || a >= base + G.span) { signal(SIGSEGV, SIG_DFL); return; } /* error real de la aplicacion */
    uint32_t p = (a - base) / G.cfg.page_size; int write;
#if defined(__x86_64__)
    write = (((ucontext_t *)uc)->uc_mcontext.gregs[REG_ERR] & 2) != 0;
#else
    (void)uc; write = (G.pages[p].state == PG_S); /* sin decodificar el contexto: lee y luego escala a escritura */
#endif
    fault_page(p, write);
}

/* ---------- inicializacion ---------- */
/* Doble mapeo: un solo archivo en memoria (memfd) mapeado dos veces. La vista de aplicacion va
 * en GLOBAL_BASE_ADDR, igual en todos los nodos para que un puntero valga lo mismo en todos, y
 * arranca sin permisos. La vista de sistema siempre tiene lectura y escritura y es por donde el
 * DSM copia paginas. MAP_FIXED_NOREPLACE hace que falle si esa direccion ya esta ocupada, en
 * vez de pisar otro mapeo. */
int pager_init(void) {
    dsm_config_t *c = &G.cfg;
    G.span = (size_t)c->max_global_mb << 20; G.max_pages = G.span / c->page_size;
    G.memfd = memfd_create("dsm", 0);
    if (G.memfd < 0 || ftruncate(G.memfd, G.span) < 0) return DSM_E_MMAP;
    G.sys = mmap(NULL, G.span, PROT_READ | PROT_WRITE, MAP_SHARED, G.memfd, 0);
    G.app = mmap((void *)c->base_addr, G.span, PROT_NONE, MAP_SHARED | MAP_FIXED_NOREPLACE, G.memfd, 0);
    if (G.sys == MAP_FAILED || G.app == MAP_FAILED) return DSM_E_MMAP;
    if ((uint64_t)G.app != c->base_addr) { munmap(G.app, G.span); G.app = MAP_FAILED; LOG(LOG_ERROR, "GLOBAL_BASE_ADDR ocupada"); return DSM_E_MMAP; }
    G.pages = calloc(G.max_pages, sizeof(local_page_t)); G.dir = calloc(G.max_pages, sizeof(dir_entry_t));
    if (!G.pages || !G.dir) return DSM_E_NOMEM;
    for (uint32_t i = 0; i < N_LOCKS; i++) { sem_init(&G.page_locks[i], 0, 1); sem_init(&G.dir_locks[i], 0, 1); }
    c_cap = c->cache_max_pages * 2 + 1024; c_head = c_count = c_seq = 0;
    cring = calloc(c_cap, sizeof *cring);
    if (!cring) return DSM_E_NOMEM;
    struct sigaction sa; memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = segv_handler; sa.sa_flags = SA_SIGINFO; sigemptyset(&sa.sa_mask);
    return sigaction(SIGSEGV, &sa, NULL) == 0 ? DSM_OK : DSM_E_MMAP;
}

/* Las paginas del slice propio arrancan en M con este nodo como dueno: el home tiene la copia
 * inicial y la aplicacion local las usa sin fallos. */
void pager_init_slice(uint32_t first, uint32_t num) {
    pthread_mutex_lock(&G.alloc_mx);
    G.slice_first = first; G.slice_num = num; G.slice_free = num - (first == 0 ? 1 : 0);
    pthread_mutex_unlock(&G.alloc_mx);
    for (uint32_t p = first; p < first + num; p++) { G.pages[p].state = PG_M; G.dir[p].owner = G.me; G.dir[p].copyset = 0; }
    if (first == 0) { /* pagina 0 = raiz: se registra como la asignacion 0 del fundador */
        __atomic_fetch_or(&G.dir[0].flags, DF_ALLOCATED, __ATOMIC_RELEASE);
        alloc_entry_t root = { .alloc_id = (uint64_t)G.me << 48, .size_bytes = G.cfg.page_size,
                               .dsm_pid = make_dsm_pid(G.me, (uint32_t)getpid()), .first_page = 0, .num_pages = 1 };
        alloc_table_add(&root);
    }
    mprotect(app_addr(first), (size_t)num * G.cfg.page_size, PROT_READ | PROT_WRITE);
    pager_update_self_free();
}

void pager_shutdown(void) {
    munmap(G.app, G.span); munmap(G.sys, G.span); close(G.memfd);
    free(G.pages); free(G.dir); G.pages = NULL; G.dir = NULL;
    free(cring); cring = NULL;
}

/* ---------- paginas libres del slice propio ---------- */
uint32_t pager_free_pages(void) {
    pthread_mutex_lock(&G.alloc_mx);
    uint32_t f = G.slice_free;
    pthread_mutex_unlock(&G.alloc_mx);
    return f;
}

/* Mantiene al dia la fila propia de la tabla de nodos */
void pager_update_self_free(void) {
    uint32_t f = pager_free_pages();          /* alloc_mx y nodes_mx nunca se toman anidados */
    pthread_mutex_lock(&G.nodes_mx);
    if (G.me < MAX_NODES_HARD) G.nodes[G.me].free_pages = f;
    pthread_mutex_unlock(&G.nodes_mx);
}

/* ---------- tabla de asignaciones replicada (orden por first_page) ---------- */
void alloc_wire(uint8_t *b, const alloc_entry_t *a) {
    put64(b, a->alloc_id); put64(b + 8, a->size_bytes); put32(b + 16, a->dsm_pid);
    put32(b + 20, a->first_page); put32(b + 24, a->num_pages); put32(b + 28, 0);
}
void alloc_unwire(const uint8_t *b, alloc_entry_t *a) {
    a->alloc_id = get64(b); a->size_bytes = get64(b + 8); a->dsm_pid = get32(b + 16);
    a->first_page = get32(b + 20); a->num_pages = get32(b + 24); a->reserved = 0;
}

/* Inserta en orden; si el alloc_id ya existe (JOIN_ACK + ALLOC_COMMIT repetido) no hace nada. */
int alloc_table_add(const alloc_entry_t *a) {
    int rc = DSM_OK;
    pthread_rwlock_wrlock(&G.allocs_rw);
    for (int i = 0; i < G.n_allocs; i++) if (G.allocs[i].alloc_id == a->alloc_id) goto out;
    if (G.n_allocs >= MAX_ALLOCS) { rc = DSM_E_NOMEM; goto out; }
    int pos = G.n_allocs;
    while (pos > 0 && G.allocs[pos - 1].first_page > a->first_page) { G.allocs[pos] = G.allocs[pos - 1]; pos--; }
    G.allocs[pos] = *a; G.n_allocs++;
out:
    pthread_rwlock_unlock(&G.allocs_rw);
    return rc;
}

/* Busqueda binaria de la asignacion que contiene la pagina. 1 si la encontro. */
int alloc_table_find(uint32_t page, alloc_entry_t *out) {
    int found = 0, lo = 0, hi;
    pthread_rwlock_rdlock(&G.allocs_rw);
    hi = G.n_allocs - 1;
    while (lo <= hi) {
        int mid = (lo + hi) / 2; const alloc_entry_t *a = &G.allocs[mid];
        if (page < a->first_page) hi = mid - 1;
        else if (page >= a->first_page + a->num_pages) lo = mid + 1;
        else { *out = *a; found = 1; break; }
    }
    pthread_rwlock_unlock(&G.allocs_rw);
    return found;
}

int alloc_table_snapshot(alloc_entry_t *out, int cap) {
    pthread_rwlock_rdlock(&G.allocs_rw);
    int n = G.n_allocs < cap ? G.n_allocs : cap;
    memcpy(out, G.allocs, (size_t)n * sizeof *out);
    pthread_rwlock_unlock(&G.allocs_rw);
    return n;
}

/* ALLOC_COMMIT (hoja): registra la asignacion difundida por el nodo que asigno. Si este nodo es
 * home de algun tramo, ademas convierte su reserva en asignacion (alloc.c). */
void pager_on_alloc_commit(const uint8_t *pl, uint32_t len) {
    if (len < ALLOC_WIRE_LEN) return;
    alloc_entry_t a; alloc_unwire(pl, &a);
    if (alloc_table_add(&a) != DSM_OK) LOG(LOG_WARN, "tabla de asignaciones llena (MAX_ALLOCS)");
    alloc_home_commit(a.alloc_id);
}

/* ---------- liberacion (dsm_free y salida de un nodo) ----------
 * El home recupera [first, first + num) de su slice: revoca la copia M del dueno (FETCH con
 * invalidacion, sin usar los datos), invalida las copias S, vuelve a ser el dueno, pone la pagina
 * en cero y la marca libre. Puede esperar a la red: solo se llama desde un hilo de servicio, un
 * hilo de la aplicacion o un hilo propio, nunca desde el hilo de red. Devuelve las paginas liberadas. */
uint32_t pager_reclaim(uint32_t first, uint32_t num) {
    uint32_t freed = 0;
    for (uint32_t p = first; p < first + num; p++) {
        if (p == 0 || p < G.slice_first || p >= G.slice_first + G.slice_num) continue;   /* la raiz no se libera */
        sem_wait(dlock(p));
        dir_entry_t *d = &G.dir[p];
        if (__atomic_load_n(&d->flags, __ATOMIC_ACQUIRE) & DF_ALLOCATED) {
            if (d->owner != G.me && d->owner != NONE_OWNER && node_usable(d->owner)) fetch_from(p, d->owner, 1);
            invalidate_set(p, d->copyset | (1ULL << G.me));
            d->owner = G.me; d->copyset = 0; d->version++;
            memset(sys_addr(p), 0, G.cfg.page_size);
            local_set(p, PG_M);
            pthread_mutex_lock(&G.alloc_mx);          /* el bit y el contador cambian juntos para home_reserve */
            __atomic_fetch_and(&d->flags, (uint8_t)~DF_ALLOCATED, __ATOMIC_RELEASE);
            G.slice_free++;
            pthread_mutex_unlock(&G.alloc_mx);
            freed++;
        }
        sem_post(dlock(p));
    }
    if (freed) pager_update_self_free();
    return freed;
}

/* Quita una asignacion de la tabla replicada. 1 si estaba. */
int alloc_table_remove(uint64_t alloc_id) {
    int found = 0;
    pthread_rwlock_wrlock(&G.allocs_rw);
    for (int i = 0; i < G.n_allocs; i++)
        if (G.allocs[i].alloc_id == alloc_id) {
            memmove(&G.allocs[i], &G.allocs[i + 1], (size_t)(G.n_allocs - i - 1) * sizeof G.allocs[0]);
            G.n_allocs--; found = 1; break;
        }
    pthread_rwlock_unlock(&G.allocs_rw);
    return found;
}

/* NODE_LEAVE: las asignaciones del nodo que sale se quitan de la tabla y, en un hilo aparte (el
 * hilo de red no puede esperar), el home recupera las paginas que caen en su slice. */
typedef struct { uint32_t first, num; } reclaim_rng_t;
typedef struct { int n, node; reclaim_rng_t r[]; } reclaim_job_t;
static _Atomic int reclaim_active;   /* dsm_finalize espera a que terminen antes de liberar las tablas */
static void *reclaim_main(void *arg) {
    reclaim_job_t *j = arg; uint32_t total = 0;
    for (int i = 0; i < j->n; i++) total += pager_reclaim(j->r[i].first, j->r[i].num);
    if (total) LOG(LOG_INFO, "%u páginas del nodo %d recuperadas", total, j->node);
    free(j);
    atomic_fetch_sub(&reclaim_active, 1);
    return NULL;
}
void pager_wait_reclaim(void) {
    for (int t = 0; t < 1000 && atomic_load(&reclaim_active) > 0; t++) usleep(10000);
}
void alloc_table_remove_node(uint16_t node) {
    reclaim_job_t *j = malloc(sizeof *j + sizeof(reclaim_rng_t) * MAX_ALLOCS);
    pthread_rwlock_wrlock(&G.allocs_rw);
    int k = 0, n = 0;
    uint32_t sf = G.slice_first, se = G.slice_first + G.slice_num;
    for (int i = 0; i < G.n_allocs; i++) {
        alloc_entry_t *a = &G.allocs[i];
        if ((uint16_t)(a->alloc_id >> 48) != node) { G.allocs[k++] = *a; continue; }
        uint32_t f = a->first_page > sf ? a->first_page : sf, e = a->first_page + a->num_pages < se ? a->first_page + a->num_pages : se;
        if (j && e > f) j->r[n++] = (reclaim_rng_t){ f, e - f };
    }
    G.n_allocs = k;
    pthread_rwlock_unlock(&G.allocs_rw);
    if (!j) return;
    if (!n) { free(j); return; }
    j->n = n; j->node = node;
    pthread_t th; pthread_attr_t at; pthread_attr_init(&at); pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    atomic_fetch_add(&reclaim_active, 1);
    if (pthread_create(&th, &at, reclaim_main, j)) { free(j); atomic_fetch_sub(&reclaim_active, 1); }
    pthread_attr_destroy(&at);
}
