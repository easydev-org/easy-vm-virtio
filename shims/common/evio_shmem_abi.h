/*
 * evio-shmem upper-layer window protocol ABI (v1, frozen 2026-12-27).
 *
 * Frozen in easy-hypervisor docs/evio-devices.md. The shared window (base/size from
 * evio-shmem config space) is laid out as:
 *
 *   [0, 128)                 WindowHeader
 *   [g2h_ring_off, ...)      guest->host descriptor ring (ring_entries * 64 bytes)
 *   [h2g_ring_off, ...)      host->guest descriptor ring (ring_entries * 64 bytes)
 *   [data_off, window_size)  data area (descriptor off is relative to data_off)
 *
 * All fields are little-endian. Ring counters are monotonic u32 (wrapping); the slot for a
 * counter value is idx % ring_entries. A ring is full when head - tail >= ring_entries.
 */
#ifndef EVIO_SHMEM_ABI_H
#define EVIO_SHMEM_ABI_H

#include <stdint.h>

#define EVIO_SHMEM_WIN_MAGIC   0x314D5345u /* "ESM1" */
#define EVIO_SHMEM_WIN_VERSION 1u
#define EVIO_SHMEM_HDR_LEN     128u
#define EVIO_SHMEM_DESC_LEN    64u

/* WindowHeader.flags */
#define EVIO_SHMEM_F_HOST_READY    (1u << 0)
#define EVIO_SHMEM_F_GUEST_READY   (1u << 1)
#define EVIO_SHMEM_F_FILE_BACKED   (1u << 2)

/* WindowDesc.flags */
#define EVIO_SHMEM_DESC_HOST_OWNED (1u << 0)
#define EVIO_SHMEM_DESC_DONE       (1u << 1)
#define EVIO_SHMEM_DESC_READONLY   (1u << 2)
#define EVIO_SHMEM_DESC_ZEROCOPY   (1u << 3)

/* WindowDesc.kind (payload category in the data area) */
#define EVIO_SHMEM_KIND_CONTROL 0u
#define EVIO_SHMEM_KIND_FILE    1u
#define EVIO_SHMEM_KIND_GPU_FB  2u
#define EVIO_SHMEM_KIND_EVRP    3u
#define EVIO_SHMEM_KIND_NET     4u

/* Protocol status codes (negative errno) */
#define EVIO_SHMEM_OK     0
#define EVIO_SHMEM_EINVAL (-22)
#define EVIO_SHMEM_ENOSYS (-38)
#define EVIO_SHMEM_EIO    (-5)
#define EVIO_SHMEM_ENOMEM (-12)
#define EVIO_SHMEM_EBUSY  (-16)
#define EVIO_SHMEM_ENOSPC (-28)
#define EVIO_SHMEM_ENOENT (-2)

/* 128-byte window header at offset 0. */
struct evio_shm_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t flags;
	uint32_t hdr_size;
	uint64_t window_size;
	uint64_t data_off;
	uint64_t data_len;
	uint64_t g2h_ring_off;
	uint64_t h2g_ring_off;
	uint32_t ring_entries;
	uint32_t desc_size;
	uint32_t g2h_head;
	uint32_t g2h_tail;
	uint32_t h2g_head;
	uint32_t h2g_tail;
	uint32_t g2h_credit;
	uint32_t h2g_credit;
	uint32_t max_chunk;
	uint32_t generation;
	uint8_t  reserved[32];
} __attribute__((packed));

/* 64-byte descriptor entry in either ring. */
struct evio_shm_desc {
	uint64_t off;       /* payload offset relative to hdr.data_off */
	uint32_t len;       /* payload length in bytes (1..=hdr.max_chunk) */
	uint32_t flags;     /* EVIO_SHMEM_DESC_* */
	uint32_t seq;       /* per-direction sequence number */
	uint32_t kind;      /* EVIO_SHMEM_KIND_* */
	int32_t  status;    /* EVIO_SHMEM_OK or negative errno */
	uint32_t pad0;      /* must be 0 */
	uint8_t  reserved[32];
} __attribute__((packed));

_Static_assert(sizeof(struct evio_shm_hdr) == EVIO_SHMEM_HDR_LEN, "evio_shm_hdr must be 128 bytes");
_Static_assert(sizeof(struct evio_shm_desc) == EVIO_SHMEM_DESC_LEN, "evio_shm_desc must be 64 bytes");

/*
 * Compute the canonical layout for a window_size-byte window with ring_entries descriptors per
 * ring and max_chunk (0 = min(data_len, 1 MiB)). Returns 0 and fills *hdr on success; -EINVAL if
 * the window is too small or ring_entries is 0.
 */
static inline int
evio_shm_hdr_init(struct evio_shm_hdr *h, uint64_t window_size, uint32_t ring_entries,
    uint32_t max_chunk, int file_backed)
{
	uint64_t ring_bytes = (uint64_t)ring_entries * EVIO_SHMEM_DESC_LEN;
	uint64_t data_off;

	if (h == 0 || ring_entries == 0)
		return EVIO_SHMEM_EINVAL;
	if (window_size < EVIO_SHMEM_HDR_LEN + 2 * ring_bytes)
		return EVIO_SHMEM_EINVAL;
	data_off = (EVIO_SHMEM_HDR_LEN + 2 * ring_bytes + 63) & ~(uint64_t)63;
	if (data_off >= window_size)
		return EVIO_SHMEM_EINVAL;
	for (unsigned i = 0; i < sizeof(*h); i++)
		((uint8_t *)h)[i] = 0;
	h->magic = EVIO_SHMEM_WIN_MAGIC;
	h->version = EVIO_SHMEM_WIN_VERSION;
	h->flags = file_backed ? EVIO_SHMEM_F_FILE_BACKED : 0;
	h->hdr_size = EVIO_SHMEM_HDR_LEN;
	h->window_size = window_size;
	h->data_off = data_off;
	h->data_len = window_size - data_off;
	h->g2h_ring_off = EVIO_SHMEM_HDR_LEN;
	h->h2g_ring_off = EVIO_SHMEM_HDR_LEN + ring_bytes;
	h->ring_entries = ring_entries;
	h->desc_size = EVIO_SHMEM_DESC_LEN;
	h->g2h_credit = h->data_len > 0xffffffffu ? 0xffffffffu : (uint32_t)h->data_len;
	h->h2g_credit = h->g2h_credit;
	if (max_chunk == 0 || max_chunk > h->data_len)
		h->max_chunk = h->data_len > (1u << 20) ? (1u << 20) : (uint32_t)h->data_len;
	else
		h->max_chunk = max_chunk;
	h->generation = 1;
	return EVIO_SHMEM_OK;
}

/* Validate a decoded header against the real window size. Returns EVIO_SHMEM_OK or -errno. */
static inline int
evio_shm_hdr_validate(const struct evio_shm_hdr *h, uint64_t window_size)
{
	uint64_t ring_bytes, g2h_end, h2g_end;

	if (h->magic != EVIO_SHMEM_WIN_MAGIC || h->version != EVIO_SHMEM_WIN_VERSION)
		return EVIO_SHMEM_ENOSYS;
	if (h->hdr_size != EVIO_SHMEM_HDR_LEN || h->desc_size != EVIO_SHMEM_DESC_LEN ||
	    h->ring_entries == 0 || h->window_size != window_size)
		return EVIO_SHMEM_EINVAL;
	ring_bytes = (uint64_t)h->ring_entries * EVIO_SHMEM_DESC_LEN;
	g2h_end = h->g2h_ring_off + ring_bytes;
	h2g_end = h->h2g_ring_off + ring_bytes;
	if (h->g2h_ring_off < EVIO_SHMEM_HDR_LEN || h->h2g_ring_off < g2h_end ||
	    h2g_end > h->data_off || h->data_off > h->window_size ||
	    h->data_off + h->data_len != h->window_size)
		return EVIO_SHMEM_EINVAL;
	return EVIO_SHMEM_OK;
}

/* Validate a descriptor against a header. Returns EVIO_SHMEM_OK or -errno. */
static inline int
evio_shm_desc_validate(const struct evio_shm_hdr *h, const struct evio_shm_desc *d)
{
	if (d->len == 0 || d->len > h->max_chunk)
		return EVIO_SHMEM_EINVAL;
	if (d->off > h->data_len || (uint64_t)d->len > h->data_len - d->off)
		return EVIO_SHMEM_ENOSPC;
	return EVIO_SHMEM_OK;
}

static inline uint32_t
evio_shm_ring_slot(uint32_t idx, uint32_t entries)
{
	return idx % entries;
}

static inline int
evio_shm_ring_full(uint32_t head, uint32_t tail, uint32_t entries)
{
	return (head - tail) >= entries;
}

#endif /* EVIO_SHMEM_ABI_H */
