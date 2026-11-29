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

/* protocol.h - formato de mensajes entre nodos (Entregable 1, "Protocolo de mensajes"). */
#ifndef PROTOCOL_H
#define PROTOCOL_H
#include <stdint.h>
#include <string.h>
#include <arpa/inet.h>
#include <endian.h>

#define DSM_MAGIC 0x4453
#define DSM_PROTO_VERSION 1
#define MAX_PAYLOAD (1u << 20)
#define NODE_UNKNOWN 0xFFFF

/* Codigos de mensaje agrupados por modulo: 0x0X membresia, 0x1X paginas, 0x2X asignacion,
 * 0x3X locks y barreras, 0x4X consultas. */
enum msg_type {
    MSG_HELLO = 0x01, MSG_JOIN_REQUEST = 0x02, MSG_JOIN_ACK = 0x03,
    MSG_NODE_JOINED = 0x04, MSG_NODE_LEAVE = 0x05, MSG_HEARTBEAT = 0x06,
    MSG_PAGE_REQUEST = 0x10, MSG_PAGE_DATA = 0x11, MSG_PAGE_FETCH = 0x12,
    MSG_PAGE_FETCH_REPLY = 0x13, MSG_INVALIDATE = 0x14, MSG_INVALIDATE_ACK = 0x15,
    MSG_PAGE_WRITEBACK = 0x16, MSG_WRITEBACK_ACK = 0x17,
    MSG_ALLOC_REQUEST = 0x20, MSG_ALLOC_REPLY = 0x21, MSG_ALLOC_COMMIT = 0x22, MSG_ALLOC_ABORT = 0x23,
    MSG_FREE_REQUEST = 0x24, MSG_FREE_REPLY = 0x25, MSG_FREE_COMMIT = 0x26,
    MSG_LOCK_ACQUIRE = 0x30, MSG_LOCK_GRANT = 0x31, MSG_LOCK_RELEASE = 0x32,
    MSG_STATS_REQUEST = 0x40, MSG_STATS_REPLY = 0x41,
    MSG_PAGES_REQUEST = 0x42, MSG_PAGES_REPLY = 0x43,
    MSG_BARRIER_ENTER = 0x33, MSG_BARRIER_RELEASE = 0x34,
    MSG_ERROR = 0x7F
};
/* Banderas del encabezado. F_WRITE pide o concede escritura. F_HAS_COPY avisa que el que pide ya
 * tiene copia S, asi el home puede no reenviar los datos. F_HAS_DATA indica que despues del
 * encabezado viene la pagina. F_FETCH_INVAL pide al dueno que entregue la pagina y la invalide. */
#define F_WRITE       0x0001
#define F_HAS_COPY    0x0002
#define F_HAS_DATA    0x0004
#define F_FETCH_INVAL 0x0008

/* Encabezado fijo de 24 bytes antes de cada mensaje. Los enteros viajan en orden de red. Como TCP
 * es un flujo de bytes, payload_len es lo que permite saber donde termina cada mensaje. */
typedef struct {
    uint16_t magic; uint8_t version; uint8_t type;
    uint16_t src_node; uint16_t flags;
    uint32_t request_id; uint32_t page_id;
    int16_t status; uint16_t reserved; uint32_t payload_len;
} msg_header_t;
_Static_assert(sizeof(msg_header_t) == 24, "encabezado de 24 bytes");

/* Serializacion manual de enteros (orden de red) para payloads. */
static inline void put16(uint8_t *b, uint16_t v) { v = htons(v); memcpy(b, &v, 2); }
static inline void put32(uint8_t *b, uint32_t v) { v = htonl(v); memcpy(b, &v, 4); }
static inline void put64(uint8_t *b, uint64_t v) { v = htobe64(v); memcpy(b, &v, 8); }
static inline uint16_t get16(const uint8_t *b) { uint16_t v; memcpy(&v, b, 2); return ntohs(v); }
static inline uint32_t get32(const uint8_t *b) { uint32_t v; memcpy(&v, b, 4); return ntohl(v); }
static inline uint64_t get64(const uint8_t *b) { uint64_t v; memcpy(&v, b, 8); return be64toh(v); }

#define JOIN_REQ_LEN   28
/* node_wire_t (32 B): node_id u16, state u8, slot u8, ipv4 u32, data/hb/ctl/http_port u16 x4,
 * first_page u32, num_pages u32, free_pages u32, os_pid u32. (Entregable 1: 28 B; se usa el byte
 * reservado para el slot y se agrega os_pid al final.) */
#define NODE_WIRE_LEN  32
/* alloc_wire_t (32 B): alloc_id u64, size_bytes u64, dsm_pid u32, first_page u32, num_pages u32, reserved u32 */
#define ALLOC_WIRE_LEN 32
/* ALLOC_REQUEST (16 B): alloc_id u64, first_page u32, num_pages u32 (tramo que vive en el home destino).
 * ALLOC_REPLY con DSM_E_NOMEM (8 B): primera pagina ocupada u32, fin del tramo ocupado u32 (exclusivo).
 * ALLOC_ABORT (8 B): alloc_id u64. */
#define ALLOC_REQ_LEN  16
#define ALLOC_CONFLICT_LEN 8
#define ALLOC_ABORT_LEN 8
/* FREE_REQUEST (16 B): igual que ALLOC_REQUEST. FREE_COMMIT (8 B): alloc_id u64. */
#define FREE_REQ_LEN 16
#define FREE_COMMIT_LEN 8
#define HEARTBEAT_LEN  16  /* state u8, reserved u8[3], free_pages u32, timestamp_ms u64 */
#define PAGE_INFO_WIRE_LEN 16 /* page u32, state u8, allocated u8, owner u16, version u32, home u16, reserved u16 */
#endif
