// SPDX-License-Identifier: GPL-2.0
/*
 * Realtek RTL8197F (RTL819x) CPU-port switch-NIC DMA engine.
 *
 * Ported from the Realtek vendor SDK rtl865xc_swNic.c (the REAL RTL8197F CPU
 * RX/TX engine).  Earlier revisions of this file mis-ported the single-level
 * rtl819x_swNic.c descriptor scheme (pkthdr.addr -> buffer); the RTL8197F
 * actually uses a TWO-level pkthdr-ring + mbuf-ring scheme, and leaving the
 * mbuf ring (CPURMDCR0) unset made the switch DMA received frames through a
 * garbage mbuf pointer and corrupt kernel memory the instant L2 forwarding was
 * enabled.  This version implements the correct scheme:
 *
 *   CPURPDCR0 -> rxPkthdrRing : u32[] of (phys(rtl_pktHdr) | own)
 *   CPURMDCR0 -> rxMbufRing   : u32[] of (phys(rtl_mBuf)   | own)
 *   CPUTPDCR0 -> txPkthdrRing : u32[] of (phys(rtl_pktHdr) | own)
 *   each rtl_pktHdr.ph_mbuf -> an rtl_mBuf ;  mbuf.m_data/m_extbuf -> a 2KB
 *   cluster (an sk_buff, streaming-DMA-mapped).
 *
 * The pkthdr pool, mbuf pool and the three descriptor rings are allocated with
 * dma_alloc_coherent (uncached on this non-coherent MIPS SoC); the driver
 * reaches those structs through their uncached virtual mapping while every
 * pointer field the ASIC follows holds the PHYSICAL/bus address.  Cluster data
 * uses the streaming DMA API (dma_map_single / dma_unmap_single).
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/types.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/skbuff.h>
#include <linux/netdevice.h>
#include <linux/etherdevice.h>
#include <linux/dma-mapping.h>
#include <linux/ip.h>
#include <linux/tcp.h>
#include <linux/crc32.h>	/* M7: software FCS verify (wedge detector) */
#include <asm/unaligned.h>
#include <asm/cpu-features.h>

#include "rtl819x_regs.h"
#include "rtl819x_swnic.h"

#ifndef SUCCESS
#define SUCCESS		0
#endif
#ifndef FAILED
#define FAILED		1
#endif

/*
 * M7 large-frame-corruption discriminator: `echo N > /sys/module/rtl819x/
 * parameters/rx_dump` dumps the next N received LARGE (>132 B) frames from
 * inside the RX path (tcpdump/AF_PACKET is blind on this driver). For each
 * frame it prints the descriptor view (ph_len vs mbuf m_len/m_next/m_data) and
 * hexdumps head+tail of the cluster through BOTH the cached kernel mapping and
 * the uncached KSEG1 alias of the same physical cluster, plus the first
 * cached-vs-uncached differing offset. Discriminates the three candidate
 * mechanisms of the wedge measured on the bench (large frames arrive with
 * correct ph_len but corrupt payload):
 *   - m_next != 0 or m_len < ph_len       -> HW split the frame across mbufs
 *     (gather engine latch; driver assumes single-mbuf like stock does)
 *   - cached == uncached, both stale      -> data never reached DRAM (NIC FIFO
 *     /bus-ordering latch; descriptor overtook the payload writes)
 *   - cached stale, uncached correct      -> CPU cache staleness (would indict
 *     the DMA API path; not expected - fresh boots are 100% clean)
 * Run with a known payload pattern (ping -p) so stale vs true data is obvious.
 */
int rtl819x_rx_dump;
module_param_named(rx_dump, rtl819x_rx_dump, int, 0644);
MODULE_PARM_DESC(rx_dump, "hexdump the next N large RX frames (cached vs uncached view)");

/* CPU-tag bring-up: print the source port of the next N received frames. */
static int pid_dump;
module_param(pid_dump, int, 0644);
MODULE_PARM_DESC(pid_dump, "log source port/vid/asic0 for the next N RX frames (CPU-tag bring-up instrument)");

/*
 * M7 FCS wedge signal: every large (>132 B) delivered frame gets its Ethernet
 * FCS software-verified (EXCLUDE_CRC is clear, so ph_len includes the 4 FCS
 * bytes and they are DMA'd into the cluster). The switch MAC already discards
 * genuinely bad-FCS frames at ingress, so a software mismatch here means the
 * DELIVERED bytes are not the received frame — exactly the wedge (validated
 * live: wedged = cached AND uncached views both stale, ~93% of large frames
 * corrupt, while small frames pass). The eth watchdog windows these counters
 * into the wedge detector (rtl819x-eth.c). CRC32 (Sarwate) over ~1 KB is a
 * few microseconds on this 1 GHz MIPS — only large CPU-terminating frames pay.
 * The frame is still delivered either way (the stack's checksums decide) —
 * these are counters, not a filter.
 */
u32 rtl819x_rx_fcs_ok;
u32 rtl819x_rx_fcs_fail;
/* T5-diag (DIR-846, 2026-11-29): expose the sampled-FCS counters read-only. */
module_param_named(rx_fcs_ok, rtl819x_rx_fcs_ok, uint, 0444);
module_param_named(rx_fcs_fail, rtl819x_rx_fcs_fail, uint, 0444);

/*
 * T5-diag (DIR-846, 2026-11-29) — pkthdr-ring / mbuf-ring DESYNC instrument.
 * Observed with rx_dump on a box wedged by a 300 Mbit/s UDP flood
 * (D-LINK_DIR-846/logs/2026-11-29_t5diag/04_diag_rxdump_wedge.txt):
 * ph_len[i] == m_len[i+1] for consecutive i (1050/1522 frames swapped their
 * lengths), i.e. the switch core consumed the two INDEPENDENT rings
 * (CPURPDCR0 pkthdr ring, CPURMDCR0 mbuf ring) one slot out of step, while this
 * driver pairs them by index. Hypothesis, not yet proven. These counters only
 * OBSERVE (no behaviour change): a frame is still delivered exactly as before.
 *   rx_len_mismatch : frames with ph_len != m_len (healthy box: expected 0)
 *   rx_mlen_zero    : frames whose mbuf m_len was never written (still 0)
 *   rx_skew_next    : mismatches where ph_len == m_len of the NEXT slot (+1 skew)
 *   rx_skew_prev    : mismatches where ph_len == m_len of the PREVIOUS frame (-1 skew)
 * T5-diag2 (review 2026-11-29_T5diag-pre-gravacao.md I-1/S-1/S-2): the first
 * RX_DESYNC_LOG mismatches are SNAPSHOTTED into a static buffer (no printk in
 * the irq-off RX lock: the console is a synchronous 38400-baud UART, ~70 ms per
 * line, which would itself starve the ring) together with the descriptor
 * pointers the hardware left behind (ph_mbuf / m_pkthdr), to see whether the
 * ASIC records the real pairing (the basis for a correct fix). Read them with
 * `cat /sys/module/rtl819x/parameters/rx_desync_log`; write anything to it to
 * clear and re-arm (e.g. after a level-3 recovery).
 */
u32 rtl819x_rx_len_mismatch;
u32 rtl819x_rx_mlen_zero;
u32 rtl819x_rx_skew_next;
module_param_named(rx_len_mismatch, rtl819x_rx_len_mismatch, uint, 0444);
module_param_named(rx_mlen_zero, rtl819x_rx_mlen_zero, uint, 0444);
u32 rtl819x_rx_skew_prev;
module_param_named(rx_skew_next, rtl819x_rx_skew_next, uint, 0444);
module_param_named(rx_skew_prev, rtl819x_rx_skew_prev, uint, 0444);
#define RX_DESYNC_LOG	8
struct rx_desync_rec {
	unsigned long jif;
	u32 seq, idx, ph_len, m_len, prev_m_len, next_m_len;
	u32 ph_mbuf, exp_mbuf, m_pkthdr, exp_ph;
	u32 rr0, rr1, mr0, mr1, rpdcr0, rmdcr0;
};
static struct rx_desync_rec rx_desync_rec[RX_DESYNC_LOG];
static int rx_desync_n;		/* records filled since last re-arm */
static u16 rx_prev_mlen;	/* m_len of the previously received frame */

/* On UP this SoC serialises the engine with irq-off spinlocks. */
static DEFINE_SPINLOCK(swnic_tx_lock);
static DEFINE_SPINLOCK(swnic_rx_lock);
#define SMP_LOCK_ETH_XMIT(f)	spin_lock_irqsave(&swnic_tx_lock, (f))
#define SMP_UNLOCK_ETH_XMIT(f)	spin_unlock_irqrestore(&swnic_tx_lock, (f))
#define SMP_LOCK_ETH_RECV(f)	spin_lock_irqsave(&swnic_rx_lock, (f))
#define SMP_UNLOCK_ETH_RECV(f)	spin_unlock_irqrestore(&swnic_rx_lock, (f))

/* T5-diag2: rx_desync_log sysfs view (read = dump snapshots, write = re-arm). */
static int rx_desync_log_get(char *buf, const struct kernel_param *kp)
{
	struct rx_desync_rec r[RX_DESYNC_LOG];	/* ~544 B on stack: no shared static between readers */
	unsigned long flags;
	int i, n, len = 0;

	spin_lock_irqsave(&swnic_rx_lock, flags);
	n = rx_desync_n;
	memcpy(r, rx_desync_rec, sizeof(r));
	spin_unlock_irqrestore(&swnic_rx_lock, flags);

	len += scnprintf(buf + len, PAGE_SIZE - len,
			 "records=%d mismatch=%u skew_next=%u skew_prev=%u mlen_zero=%u now=%lu\n",
			 n, rtl819x_rx_len_mismatch, rtl819x_rx_skew_next,
			 rtl819x_rx_skew_prev, rtl819x_rx_mlen_zero, jiffies);
	for (i = 0; i < n; i++)
		len += scnprintf(buf + len, PAGE_SIZE - len,
				 "#%u jif=%lu idx=%u ph_len=%u m_len=%u prev_m_len=%u next_m_len=%u ph_mbuf=%08x(exp %08x) m_pkthdr=%08x(exp %08x) rr=%08x/%08x mr=%08x/%08x RPDCR0=%08x RMDCR0=%08x\n",
				 r[i].seq, r[i].jif, r[i].idx, r[i].ph_len, r[i].m_len,
				 r[i].prev_m_len, r[i].next_m_len, r[i].ph_mbuf, r[i].exp_mbuf,
				 r[i].m_pkthdr, r[i].exp_ph, r[i].rr0, r[i].rr1, r[i].mr0,
				 r[i].mr1, r[i].rpdcr0, r[i].rmdcr0);
	return len;
}

static int rx_desync_log_set(const char *val, const struct kernel_param *kp)
{
	unsigned long flags;

	spin_lock_irqsave(&swnic_rx_lock, flags);
	rx_desync_n = 0;
	spin_unlock_irqrestore(&swnic_rx_lock, flags);
	return 0;
}

static const struct kernel_param_ops rx_desync_log_ops = {
	.set = rx_desync_log_set,
	.get = rx_desync_log_get,
};
module_param_cb(rx_desync_log, &rx_desync_log_ops, NULL, 0644);
MODULE_PARM_DESC(rx_desync_log, "T5-diag2: snapshots of the first pkthdr/mbuf length mismatches (write to re-arm)");

#define NEXT_IDX(N, RING_SIZE)	(((N) + 1 == (RING_SIZE)) ? 0 : (N) + 1)

/* net_device / DMA parent the engine allocates and maps against. */
static struct net_device *swnic_dev;
static struct device *swnic_dmadev;

uint32 size_of_cluster;

/* skb + streaming-DMA-handle bookkeeping, one entry per ring slot. */
struct ring_info {
	unsigned int	skb;	/* struct sk_buff * (as int) */
	dma_addr_t	dma;	/* streaming-DMA handle for skb->data */
};

static bool rx_cluster_shinfo_sane(struct sk_buff *skb, uint32 j);

/*
 * A coherent allocation: the driver-visible (uncached) virtual base, the
 * physical/bus base the ASIC uses, the original cookie for dma_free_coherent
 * and the byte size.
 */
struct coh {
	void	   *orig;	/* dma_alloc_coherent() return (for free) */
	dma_addr_t  phys;	/* bus/physical base */
	size_t	    sz;
};

/* Uncached access pointer (KSEG1) for a coherent block / element. */
#define COH_V(c)	((void *)(((uintptr_t)(c).orig) | UNCACHE_MASK))

static void *coh_alloc(struct coh *c, size_t sz)
{
	c->orig = dma_alloc_coherent(swnic_dmadev, sz, &c->phys, GFP_KERNEL);
	c->sz = sz;
	if (c->orig)
		memset(c->orig, 0, sz);
	return c->orig;
}

static void coh_free(struct coh *c)
{
	if (c->orig)
		dma_free_coherent(swnic_dmadev, c->sz, c->orig, c->phys);
	c->orig = NULL;
	c->phys = 0;
	c->sz = 0;
}

/* ---- ring 0 state (the eth driver only uses ring 0) --------------------- */
static struct coh rxPh, rxMb, rxRing, rxMring;	/* pkthdr pool, mbuf pool, two rings */
static struct coh txPh, txMb, txRing;
static uint32 rxCnt, txCnt;
static uint32 rxCurr;			/* next rx pkthdr the CPU will inspect */
static uint32 txCurr, txDoneIdx;	/* tx produce / reclaim indices */
static struct ring_info *rx_ri;		/* [rxCnt] */
static struct ring_info *tx_ri;		/* [txCnt] */
/*
 * T6d (audit 2026-11-29 I-1): true only between a SUCCESSFUL New_swNic_init() and the next
 * init/freeRings. If a re-init fails, err_out frees the pools; the poll (rx_timer forces it every
 * tick), xmit and rxPending would then dereference freed/NULL rings. Every entry point checks this
 * first and behaves as "ring empty / ring full". Written only with the engine stopped and napi
 * disabled (ndo_open, hang_work, ndo_stop), read by the poll/xmit paths.
 */
static bool swnic_ready;
/* T6d (audit W-2): RX frames dropped because no replacement cluster could be allocated (the
 * received cluster is re-armed in place instead of stalling the ring). Also counted in rx_dropped. */
u32 rtl819x_rx_oom_recycle;
module_param_named(rx_oom_recycle, rtl819x_rx_oom_recycle, uint, 0444);
/* T6d (audit I-1): RX clusters re-used (not freed + re-allocated) by a re-init. */
u32 rtl819x_rx_init_reuse;
module_param_named(rx_init_reuse, rtl819x_rx_init_reuse, uint, 0444);
/* T6e (T6d review I-1): A/B switch for the re-use, 0644, default 1 (= T6d). 0 = the T6c behaviour
 * (free + re-allocate every RX cluster at each re-init). Read once per init, with the engine stopped. */
static int rx_init_reuse_en = 1;
module_param(rx_init_reuse_en, int, 0644);
MODULE_PARM_DESC(rx_init_reuse_en, "T6e: 1 = a ring re-init re-uses the mapped RX clusters (T6d), 0 = free and re-allocate them (T6c)");
/* T6e (T6d review S-1): clusters NOT re-used because they failed the extra checks (freed + replaced). */
u32 rtl819x_rx_init_reuse_reject;
module_param_named(rx_init_reuse_reject, rtl819x_rx_init_reuse_reject, uint, 0444);
/*
 * T6e (audit W-3): hot-path console traces are OFF by default. The console is a synchronous 38400-baud
 * UART: each line costs ~25 ms with IRQs off (the port lock is irqsave), i.e. ~330 frames at 12.8 kpps,
 * more than the 256-slot ring. 1 = the old traces ("swnic rx#" first 40 frames, "isr#" every 2048
 * IRQs, "DP: poll#" heartbeat every 1024 polls, "PRESSURE" rate-limited). Runtime 0644; dmesg only
 * needs them for bring-up. The counters in /sys/module/rtl819x/parameters stay authoritative.
 */
int rtl819x_dp_trace;
module_param_named(dp_trace, rtl819x_dp_trace, int, 0644);
MODULE_PARM_DESC(dp_trace, "T6e: 1 = old hot-path console traces (rx#/isr#/poll#/PRESSURE), 0 = off (default)");

/* T6e (T6d review I-2): lets the eth poll avoid waking the TX queue / re-arming the NIC IRQ while a
 * failed re-init left the engine down (rings freed). */
bool New_swNic_ready(void)
{
	return READ_ONCE(swnic_ready);
}

/*
 * T6e (T6d review S-1): a cluster is re-used only if it is exactly as alloc_rx_buf() left it: never
 * handed to the stack (len 0, data at the netdev_alloc_skb headroom), sole owner of the skb and of
 * its data, and a pristine shinfo. rx_cluster_shinfo_sane() alone looked at nr_frags/frag_list only.
 */
static bool rx_cluster_reusable(struct sk_buff *skb, uint32 j)
{
	if (!rx_cluster_shinfo_sane(skb, j))
		return false;
	return skb->len == 0 && skb->data_len == 0 &&
	       skb->data == skb->head + NET_SKB_PAD &&
	       refcount_read(&skb->users) == 1 &&
	       atomic_read(&skb_shinfo(skb)->dataref) == 1;
}

/* Element accessors: struct via uncached virt, phys via bus base. */
static inline struct rtl_pktHdr *RXPH(uint32 i)
{ return (struct rtl_pktHdr *)((u8 *)COH_V(rxPh) + i * sizeof(struct rtl_pktHdr)); }
static inline struct rtl_mBuf *RXMB(uint32 i)
{ return (struct rtl_mBuf *)((u8 *)COH_V(rxMb) + i * sizeof(struct rtl_mBuf)); }
static inline struct rtl_pktHdr *TXPH(uint32 i)
{ return (struct rtl_pktHdr *)((u8 *)COH_V(txPh) + i * sizeof(struct rtl_pktHdr)); }
static inline struct rtl_mBuf *TXMB(uint32 i)
{ return (struct rtl_mBuf *)((u8 *)COH_V(txMb) + i * sizeof(struct rtl_mBuf)); }
static inline volatile uint32 *RXR(void) { return (volatile uint32 *)COH_V(rxRing); }
static inline volatile uint32 *RXMR(void) { return (volatile uint32 *)COH_V(rxMring); }
static inline volatile uint32 *TXR(void) { return (volatile uint32 *)COH_V(txRing); }

static inline uint32 RXPH_P(uint32 i) { return (uint32)rxPh.phys + i * sizeof(struct rtl_pktHdr); }
static inline uint32 RXMB_P(uint32 i) { return (uint32)rxMb.phys + i * sizeof(struct rtl_mBuf); }
static inline uint32 TXPH_P(uint32 i) { return (uint32)txPh.phys + i * sizeof(struct rtl_pktHdr); }
static inline uint32 TXMB_P(uint32 i) { return (uint32)txMb.phys + i * sizeof(struct rtl_mBuf); }

void New_swNic_setDev(struct net_device *dev)
{
	swnic_dev = dev;
	swnic_dmadev = dev ? dev->dev.parent : NULL;
}

/*
 * Allocate one Rx cluster as an sk_buff and DMA-map it FROM_DEVICE.  Returns
 * the bus address (what the ASIC DMAs into) in *pdma and the sk_buff in *pskb.
 */
static unsigned char *alloc_rx_buf(void **pskb, u32 size, dma_addr_t *pdma)
{
	struct sk_buff *skb;
	dma_addr_t dma;

	skb = netdev_alloc_skb(swnic_dev, size);
	if (!skb) {
		*pskb = NULL;
		return NULL;
	}

	dma = dma_map_single(swnic_dmadev, skb->data, size, DMA_FROM_DEVICE);
	if (dma_mapping_error(swnic_dmadev, dma)) {
		dev_kfree_skb_any(skb);
		*pskb = NULL;
		return NULL;
	}

	*pskb = skb;
	if (pdma)
		*pdma = dma;
	return (unsigned char *)(uintptr_t)dma;
}

static void free_all_coherent(void)
{
	coh_free(&rxPh);
	coh_free(&rxMb);
	coh_free(&rxRing);
	coh_free(&rxMring);
	coh_free(&txPh);
	coh_free(&txMb);
	coh_free(&txRing);
	kfree(rx_ri);	rx_ri = NULL;
	kfree(tx_ri);	tx_ri = NULL;
}

int32 New_swNic_init(uint32 userNeedRxPkthdrRingCnt[NEW_NIC_MAX_RX_DESC_RING],
		     uint32 userNeedTxPkthdrRingCnt[NEW_NIC_MAX_TX_DESC_RING],
		     uint32 clusterSize)
{
	volatile uint32 *rr, *mr, *tr;
	uint32 j;
	/* T6f (T6e review S-1): read the A/B switch ONCE per init (it was read per slot). */
	const int reuse_en = READ_ONCE(rx_init_reuse_en);

	BUILD_BUG_ON(sizeof(struct rtl_pktHdr) != 32);
	BUILD_BUG_ON(sizeof(struct rtl_mBuf) != 32);

	/* No lock: New_swNic_init() runs from ndo_open before napi/timer start,
	 * so there is no concurrent receive; and the allocations below may sleep
	 * (dma_alloc_coherent/GFP_KERNEL), which must not happen under the
	 * irq-off Rx spinlock. */
	swnic_ready = false;	/* T6d I-1: rings unusable until this init succeeds */

	/* T6d I-1: a re-init keeps the pools, so the counts must not change under them. */
	if (rxPh.orig && (rxCnt != userNeedRxPkthdrRingCnt[0] ||
			  txCnt != userNeedTxPkthdrRingCnt[0] || size_of_cluster != clusterSize))
		return -EINVAL;

	size_of_cluster = clusterSize;
	rxCnt = userNeedRxPkthdrRingCnt[0];
	txCnt = userNeedTxPkthdrRingCnt[0];

	/* Allocate the pools + rings once (a re-open after New_swNic_freeRings()
	 * finds them NULL and re-allocates). */
	if (!rxPh.orig) {
		if (!coh_alloc(&rxPh, rxCnt * sizeof(struct rtl_pktHdr)) ||
		    !coh_alloc(&rxMb, rxCnt * sizeof(struct rtl_mBuf))    ||
		    !coh_alloc(&rxRing, rxCnt * sizeof(uint32))           ||
		    !coh_alloc(&rxMring, rxCnt * sizeof(uint32))          ||
		    !coh_alloc(&txPh, txCnt * sizeof(struct rtl_pktHdr))  ||
		    !coh_alloc(&txMb, txCnt * sizeof(struct rtl_mBuf))    ||
		    !coh_alloc(&txRing, txCnt * sizeof(uint32)))
			goto err_out;

		rx_ri = kcalloc(rxCnt, sizeof(*rx_ri), GFP_KERNEL);
		tx_ri = kcalloc(txCnt, sizeof(*tx_ri), GFP_KERNEL);
		if (!rx_ri || !tx_ri)
			goto err_out;
	}

	rr = RXR();
	mr = RXMR();
	tr = TXR();

	/* ---- TX ring: pkthdr<->mbuf linked, CPU-owned (free) ---------------- */
	for (j = 0; j < txCnt; j++) {
		struct rtl_pktHdr *ph = TXPH(j);
		struct rtl_mBuf *mb = TXMB(j);

		/* T6d (audit W-6): a re-init (recovery levels 1-3, and the level 3 queued by every
		 * open on the 846) used to zero tx_ri[j].skb below without unmapping/freeing it,
		 * leaking every frame still queued for TX. The engine is stopped here (rtl865x_down
		 * ran before), and TX DMA only READS the buffer, so freeing cannot corrupt memory.
		 * T6e (T6d review S-2): it can still put a few bytes of the freed (and re-used) page on
		 * the wire if a TX burst were in flight (audit I-3: no wait for DMA idle yet). Levels 2/3
		 * pulse SOFTRST/FULL_RST before this, so the window is level 1 only. */
		if (tx_ri[j].skb) {
			struct sk_buff *stale = (struct sk_buff *)(uintptr_t)tx_ri[j].skb;

			if (tx_ri[j].dma)
				dma_unmap_single(swnic_dmadev, tx_ri[j].dma, stale->len,
						 DMA_TO_DEVICE);
			dev_kfree_skb_any(stale);
		}

		ph->ph_mbuf = TXMB_P(j);
		ph->ph_len = 0;
		ph->ph_flags = PKTHDR_USED | PKT_OUTGOING;
		ph->ph_portlist = 0;
		mb->m_next = 0;
		mb->m_pkthdr = TXPH_P(j);
		mb->m_flags = MBUF_USED | MBUF_EXT | MBUF_PKTHDR | MBUF_EOR;
		mb->m_data = 0;
		mb->m_extbuf = 0;
		mb->m_extsize = 0;
		mb->skb = 0;

		tr[j] = TXPH_P(j) | DESC_RISC_OWNED;	/* CPU owns until it Tx's */
		tx_ri[j].skb = 0;
		tx_ri[j].dma = 0;
	}
	if (txCnt)
		tr[txCnt - 1] |= DESC_WRAP;
	txCurr = 0;
	txDoneIdx = 0;

	/* ---- RX ring: pkthdr<->mbuf<->cluster, switch-core owned ------------ */
	for (j = 0; j < rxCnt; j++) {
		struct rtl_pktHdr *ph = RXPH(j);
		struct rtl_mBuf *mb = RXMB(j);
		void *skb = NULL;
		dma_addr_t dma = 0;
		unsigned char *buf;

		/*
		 * T6d (audit I-1): a re-init RE-USES the cluster already in slot j instead of freeing
		 * it and allocating 256 fresh GFP_ATOMIC clusters. That allocation was the only way a
		 * recovery could fail half-way (and the caller then restarted DMA on freed rings).
		 * A cluster still in the ring was never handed to the stack and stays DMA-mapped
		 * FROM_DEVICE; the sync below re-invalidates its cache lines (the CPU never wrote
		 * them, this is belt-and-braces). Invariant kept: rx_ri[j] = cluster of mbuf j.
		 * A clobbered shinfo (rx_cluster_shinfo_sane) is not trusted: freed and replaced.
		 */
		if (rx_ri[j].skb && rx_ri[j].dma && reuse_en) {
			struct sk_buff *old = (struct sk_buff *)(uintptr_t)rx_ri[j].skb;

			if (rx_cluster_reusable(old, j)) {
				dma_sync_single_for_device(swnic_dmadev, rx_ri[j].dma,
							   size_of_cluster, DMA_FROM_DEVICE);
				skb = old;
				dma = rx_ri[j].dma;
				buf = (unsigned char *)(uintptr_t)dma;
				rtl819x_rx_init_reuse++;
				goto have_buf;
			}
			rtl819x_rx_init_reuse_reject++;	/* T6e S-1: falls through to free + re-allocate */
		}

		/* free any stale cluster from a prior init without free */
		if (rx_ri[j].skb) {
			struct sk_buff *stale =
				(struct sk_buff *)(uintptr_t)rx_ri[j].skb;

			if (rx_ri[j].dma)
				dma_unmap_single(swnic_dmadev, rx_ri[j].dma,
						 size_of_cluster, DMA_FROM_DEVICE);
			rx_cluster_shinfo_sane(stale, j);	/* idempotent: clears a clobbered shinfo */
			dev_kfree_skb_any(stale);
			rx_ri[j].skb = 0;
			rx_ri[j].dma = 0;
		}

		buf = alloc_rx_buf(&skb, clusterSize, &dma);
		if (!buf)
			goto err_out;
have_buf:

		ph->ph_mbuf = RXMB_P(j);
		ph->ph_len = 0;
		ph->ph_flags = PKTHDR_USED | PKT_INCOMING;
		ph->ph_portlist = 0;
		mb->m_next = 0;
		mb->m_pkthdr = RXPH_P(j);
		mb->m_flags = MBUF_USED | MBUF_EXT | MBUF_PKTHDR | MBUF_EOR;
		mb->m_len = 0;
		mb->m_data = (uint32)dma;
		mb->m_extbuf = (uint32)dma;
		mb->m_extsize = clusterSize;
		mb->skb = (uint32)(uintptr_t)skb;

		rx_ri[j].skb = (uintptr_t)skb;
		rx_ri[j].dma = dma;

		rr[j] = RXPH_P(j) | DESC_SWCORE_OWNED;	/* HW owns, waiting for pkt */
		mr[j] = RXMB_P(j) | DESC_SWCORE_OWNED;
	}
	if (rxCnt) {
		rr[rxCnt - 1] |= DESC_WRAP;
		mr[rxCnt - 1] |= DESC_WRAP;
	}
	rxCurr = 0;

	wmb();

	/* ---- program the CPU-interface ring registers (physical bases) ------ */
	REG32(CPUTPDCR0) = (uint32)txRing.phys;
	REG32(CPURPDCR0) = (uint32)rxRing.phys;
	/* Unused rx rings 1..5: point at ring 0 (valid memory) so a stray
	 * priority selection can never hit a null/stale pointer. The switch
	 * defaults to ring 0, so these are not normally advanced. */
	REG32(CPURPDCR1) = (uint32)rxRing.phys;
	REG32(CPURPDCR2) = (uint32)rxRing.phys;
	REG32(CPURPDCR3) = (uint32)rxRing.phys;
	REG32(CPURPDCR4) = (uint32)rxRing.phys;
	REG32(CPURPDCR5) = (uint32)rxRing.phys;
	REG32(CPURMDCR0) = (uint32)rxMring.phys;

	swnic_ready = true;
	return SUCCESS;

err_out:
	New_swNic_freeRings();
	return -EINVAL;
}

/*
 * Pull one received frame off Rx ring 0.  A descriptor whose ring-slot own bit
 * is CPU-owned (cleared by the switch) holds a frame: follow the pkthdr, hand
 * up its cluster sk_buff, refill the slot with a fresh mapped cluster and
 * re-arm both the pkthdr and mbuf descriptors for the switch.
 */

/*
 * T6 (DIR-846, 2026-11-29) — follow the HARDWARE pkthdr->mbuf link.
 * Proven on the box (docs/estudos/2026-11-29_wedge_sobrecarga.md §6.8): the switch core takes a free
 * pkthdr and a free mbuf from the two INDEPENDENT rings and writes the link both ways
 * (ph->ph_mbuf, mb->m_pkthdr). When a ring runs out under flood they pair ph[i] with mb[i±1]; the
 * port paired them by INDEX and delivered the wrong cluster with another frame's length (transient
 * swaps, and the persistent "overload wedge"). The vendor SDK (rtl865xc_swNic.c swNic_receive)
 * follows pPkthdr->ph_mbuf. With rx_follow_mbuf=1 this driver does the same, but only when the link
 * is fully consistent: ph_mbuf inside the mbuf pool and 32-B aligned, the mbuf's back-pointer
 * m_pkthdr == this pkthdr, and the mbuf ring slot CPU-owned. Otherwise it falls back to the index
 * (the old behaviour) and counts why. Invariant kept in BOTH modes: rx_ri[k] / mb[k]->skb is the
 * cluster of mbuf k, so the mode can be flipped at runtime at any moment (0644). Default 1 since T6c
 * (it was 0 = T5-diag2 behaviour in T6/T6b).
 *   rx_follow_remap    : frames delivered from mbuf != idx (the bug, now handled)
 *   rx_follow_badptr   : ph_mbuf outside the pool / misaligned        (fallback to idx)
 *   rx_follow_disagree : m_pkthdr of that mbuf does not point back      (fallback to idx)
 *   rx_follow_notowned : that mbuf ring slot is still switch-owned       (retry, then fallback)
 *   rx_follow_drop     : fallback impossible: mb[idx] is switch-owned too -> the frame is dropped
 *                        WITHOUT touching any mbuf (only the pkthdr is re-armed)
 * T6b (review 2026-11-29_T6-pre-gravacao.md I-1): in mode 1 mb[idx] may already have been
 * delivered and handed back to the switch by an earlier remap, so the index fallback is only taken
 * when mb[idx] is CPU-owned; otherwise the frame is dropped (never unmap/deliver a cluster the
 * switch may be filling). A "notowned" link is retried on the next poll (up to RX_FOLLOW_RETRY)
 * before falling back.
 * T6c (2026-11-29, after 38/38 floods without wedge in mode 1, study §6.9): DEFAULT = 1, plus the
 * review hardening: (S-1 of T6b) the index fallback also requires mb[idx]->m_pkthdr to point back
 * to this pkthdr, otherwise drop; (S-2 of T6) mode 0 never delivers mb[idx] while it is
 * switch-owned either (drop instead). Mode 0 stays selectable at runtime for A/B and rollback.
 */
static int rx_follow_mbuf = 1;
module_param(rx_follow_mbuf, int, 0644);
MODULE_PARM_DESC(rx_follow_mbuf, "T6: 1 = pair RX pkthdr->mbuf by the hardware link (vendor behaviour), 0 = by ring index (old)");
u32 rtl819x_rx_follow_remap, rtl819x_rx_follow_badptr, rtl819x_rx_follow_disagree, rtl819x_rx_follow_notowned;
u32 rtl819x_rx_follow_drop;
module_param_named(rx_follow_drop, rtl819x_rx_follow_drop, uint, 0444);
#define RX_PICK_DROP	0xffffffffu	/* no mbuf may be touched: re-arm the pkthdr only */
#define RX_PICK_RETRY	0xfffffffeu	/* link not ready: leave the frame for the next poll */
#define RX_FOLLOW_RETRY	64
static int rx_follow_retries;
module_param_named(rx_follow_remap, rtl819x_rx_follow_remap, uint, 0444);
module_param_named(rx_follow_badptr, rtl819x_rx_follow_badptr, uint, 0444);
module_param_named(rx_follow_disagree, rtl819x_rx_follow_disagree, uint, 0444);
module_param_named(rx_follow_notowned, rtl819x_rx_follow_notowned, uint, 0444);

/* Mode-1 fallback to the ring index: only if mb[idx] is CPU-owned (T6b I-1) AND its back-pointer
 * names this pkthdr (T6c, T6b review S-1). Anything else -> drop without touching an mbuf. */
static inline uint32 rx_pick_fallback(struct rtl_pktHdr *ph, uint32 idx, volatile uint32 *mr)
{
	/* T6d (T6c review S-1): also require m_len == ph_len. The re-arm zeroes m_len, so an mbuf
	 * the switch did not fill for THIS frame (stale back-pointer equal to idx) fails here. */
	if ((mr[idx] & DESC_OWNED_BIT) == DESC_RISC_OWNED &&
	    READ_ONCE(RXMB(idx)->m_pkthdr) == RXPH_P(idx) &&
	    READ_ONCE(RXMB(idx)->m_len) == READ_ONCE(ph->ph_len))
		return idx;
	rtl819x_rx_follow_drop++;
	return RX_PICK_DROP;
}

static inline uint32 rx_pick_mbuf(struct rtl_pktHdr *ph, uint32 idx, volatile uint32 *mr)
{
	u32 off, k;

	if (!READ_ONCE(rx_follow_mbuf)) {
		/* T6c (T6 review S-2): mode 0 also never touches a switch-owned mbuf.
		 * T6d (T6c review S-2): same RETRY <= RX_FOLLOW_RETRY as mode 1 before the drop.
		 * (So since T6d rx_follow_notowned also grows in mode 0; after a revert to mode 0 on a
		 * skewed ring it grows by construction, like rx_follow_drop — T6d review S-4.) */
		if (unlikely((mr[idx] & DESC_OWNED_BIT) == DESC_SWCORE_OWNED))
			goto notowned;
		rx_follow_retries = 0;
		return idx;
	}
	off = READ_ONCE(ph->ph_mbuf) - RXMB_P(0);
	if (unlikely(off >= rxCnt * sizeof(struct rtl_mBuf) ||
		     (off % sizeof(struct rtl_mBuf)))) {
		rtl819x_rx_follow_badptr++;
		return rx_pick_fallback(ph, idx, mr);
	}
	k = off / sizeof(struct rtl_mBuf);
	if (likely(k == idx)) {
		if (unlikely((mr[idx] & DESC_OWNED_BIT) == DESC_SWCORE_OWNED))
			goto notowned;
		rx_follow_retries = 0;
		return idx;
	}
	if (unlikely(READ_ONCE(RXMB(k)->m_pkthdr) != RXPH_P(idx))) {
		rtl819x_rx_follow_disagree++;
		return rx_pick_fallback(ph, idx, mr);
	}
	if (unlikely((mr[k] & DESC_OWNED_BIT) == DESC_SWCORE_OWNED))
		goto notowned;
	rx_follow_retries = 0;
	rtl819x_rx_follow_remap++;
	return k;

notowned:
	rtl819x_rx_follow_notowned++;
	if (++rx_follow_retries <= RX_FOLLOW_RETRY)
		return RX_PICK_RETRY;
	rx_follow_retries = 0;
	rtl819x_rx_follow_drop++;
	return RX_PICK_DROP;		/* never touch an mbuf the switch still owns */
}

/* T6: ring occupancy, read-only (scan under the RX lock, ~512 uncached reads, only on read).
 * A healthy idle box has ~0 CPU-owned slots on both rings. In rx_follow_mbuf=1, a frame the switch
 * dropped AFTER taking an mbuf would leave that mbuf CPU-owned with no pkthdr pointing at it
 * (never re-armed): mbuf_cpu growing while pkthdr_cpu stays ~0 = mbuf-ring leak. Backstop: any
 * level-3 recovery re-initialises both rings (New_swNic_init). */
static int rx_ring_occ_get(char *buf, const struct kernel_param *kp)
{
	volatile uint32 *rr, *mr;
	unsigned long flags;
	u32 i, nr = 0, nm = 0, cur;

	if (!rxCnt || !rxRing.orig || !rxMring.orig)
		return scnprintf(buf, PAGE_SIZE, "rings not allocated\n");
	SMP_LOCK_ETH_RECV(flags);
	rr = RXR();
	mr = RXMR();
	for (i = 0; i < rxCnt; i++) {
		if ((rr[i] & DESC_OWNED_BIT) == DESC_RISC_OWNED)
			nr++;
		if ((mr[i] & DESC_OWNED_BIT) == DESC_RISC_OWNED)
			nm++;
	}
	cur = rxCurr;
	SMP_UNLOCK_ETH_RECV(flags);
	return scnprintf(buf, PAGE_SIZE,
			 "pkthdr_cpu=%u mbuf_cpu=%u rxCurr=%u follow=%d remap=%u badptr=%u disagree=%u notowned=%u drop=%u\n",
			 nr, nm, cur, rx_follow_mbuf, rtl819x_rx_follow_remap,
			 rtl819x_rx_follow_badptr, rtl819x_rx_follow_disagree,
			 rtl819x_rx_follow_notowned, rtl819x_rx_follow_drop);
}

static const struct kernel_param_ops rx_ring_occ_ops = {
	.get = rx_ring_occ_get,
};
module_param_cb(rx_ring_occ, &rx_ring_occ_ops, NULL, 0444);

/* True if the current Rx descriptor is CPU(RISC)-owned - i.e. a received frame
 * is waiting to be pulled. Lets the eth poll close the napi_complete re-arm
 * race: a frame landing just after receive() returned "empty" would otherwise
 * have its RX_DONE ack'd away and stall until the slow watchdog. Cheap, lockless
 * peek (single volatile read); a false negative just defers to the next IRQ. */
int32 New_swNic_rxPending(void)
{
	volatile uint32 *rr;

	if (unlikely(!READ_ONCE(swnic_ready)))	/* T6d I-1 */
		return 0;
	rr = RXR();
	return (rr[rxCurr] & DESC_OWNED_BIT) == DESC_RISC_OWNED;
}

int32 New_swNic_receive(rtl_nicRx_info *info, int retryCount)
{
	unsigned long flags = 0;
	volatile uint32 *rr, *mr;
	int loops = 0;

	if (unlikely(!READ_ONCE(swnic_ready)))	/* T6d I-1: rings freed by a failed re-init */
		return RTL_NICRX_NULL;

	SMP_LOCK_ETH_RECV(flags);
	rr = RXR();
	mr = RXMR();

	for (;;) {
		struct rtl_pktHdr *ph;
		struct rtl_mBuf *mb;
		struct sk_buff *r_skb;
		void *nskb = NULL;
		dma_addr_t ndma = 0;
		unsigned char *nbuf;
		uint32 idx, slot, len, mbx;
		u32 t5_prev_mlen = 0;

		if (++loops > 256)	/* bound: never spin holding the Rx lock */
			break;

		idx = rxCurr;
		slot = rr[idx];
		if ((slot & DESC_OWNED_BIT) == DESC_SWCORE_OWNED) {
			/* switch core still owns it -> no frame */
			SMP_UNLOCK_ETH_RECV(flags);
			return RTL_NICRX_NULL;
		}

		rmb();	/* T6b S-1: descriptor fields only after the own bit */
		ph = RXPH(idx);
		mbx = rx_pick_mbuf(ph, idx, mr);	/* T6: idx unless rx_follow_mbuf (doc there) */
		if (unlikely(mbx == RX_PICK_RETRY)) {
			SMP_UNLOCK_ETH_RECV(flags);
			return RTL_NICRX_NULL;
		}
		if (unlikely(mbx == RX_PICK_DROP)) {
			/* T6b I-1: drop without touching any mbuf; re-arm the pkthdr only. */
			wmb();
			rr[idx] |= DESC_SWCORE_OWNED;
			rxCurr = NEXT_IDX(idx, rxCnt);
			continue;
		}
		mb = RXMB(mbx);
		len = ph->ph_len;	/* includes 4-byte FCS */

		{
			static int rxt;
			if (unlikely(rtl819x_dp_trace) && rxt < 40) {	/* T6e W-3 */
				rxt++;
				pr_err("swnic rx#%d idx=%u ph_len=%u port=%02x vid=%u reason=%04x mlen=%u\n",
				       rxt, idx, ph->ph_len, ph->ph_portlist,
				       ph->ph_vlanId & 0x0fff, ph->ph_reason, mb->m_len);
			}
		}

		/* T5-diag: observe pkthdr/mbuf pairing (doc at rtl819x_rx_len_mismatch). */
		{
			struct rtl_mBuf *nmb = RXMB(NEXT_IDX(idx, rxCnt));
			u32 mlen = mb->m_len;

			t5_prev_mlen = rx_prev_mlen;
			if (unlikely(!mlen)) {
				rtl819x_rx_mlen_zero++;
			} else if (unlikely(mlen != len)) {
				u32 nlen = nmb->m_len;

				rtl819x_rx_len_mismatch++;
				if (nlen == len)
					rtl819x_rx_skew_next++;
				if (t5_prev_mlen == len)
					rtl819x_rx_skew_prev++;
				if (rx_desync_n < RX_DESYNC_LOG) {	/* snapshot only: no printk here (I-1) */
					struct rx_desync_rec *r = &rx_desync_rec[rx_desync_n++];

					r->jif = jiffies;
					r->seq = rtl819x_rx_len_mismatch;
					r->idx = idx;
					r->ph_len = len;
					r->m_len = mlen;
					r->prev_m_len = t5_prev_mlen;
					r->next_m_len = nlen;
					r->ph_mbuf = ph->ph_mbuf;
					r->exp_mbuf = RXMB_P(idx);
					r->m_pkthdr = mb->m_pkthdr;
					r->exp_ph = RXPH_P(idx);
					r->rr0 = rr[idx];
					r->rr1 = rr[NEXT_IDX(idx, rxCnt)];
					r->mr0 = mr[idx];
					r->mr1 = mr[NEXT_IDX(idx, rxCnt)];
					r->rpdcr0 = REG32(CPURPDCR0);
					r->rmdcr0 = REG32(CPURMDCR0);
				}
			}
			rx_prev_mlen = mlen;
		}

		/* Belt-and-suspenders: never skb_put an implausible length. */
		if (len < 15 || len > size_of_cluster) {
			mb->m_len = 0;
			wmb();
			mr[mbx] |= DESC_SWCORE_OWNED;
			rr[idx] |= DESC_SWCORE_OWNED;
			rxCurr = NEXT_IDX(idx, rxCnt);
			continue;
		}

		r_skb = (struct sk_buff *)(uintptr_t)rx_ri[mbx].skb;
		if (!r_skb) {		/* should not happen */
			mb->m_len = 0;
			wmb();
			mr[mbx] |= DESC_SWCORE_OWNED;
			rr[idx] |= DESC_SWCORE_OWNED;
			rxCurr = NEXT_IDX(idx, rxCnt);
			continue;
		}

		/* Allocate the replacement cluster before releasing this one. */
		nbuf = alloc_rx_buf(&nskb, size_of_cluster, &ndma);
		if (!nbuf) {
			/*
			 * T6d (audit W-2): out of buffers. The old code left the frame and did not
			 * advance; rxPending() then saw the same CPU-owned slot and re-scheduled napi
			 * forever (ksoftirqd spinning on GFP_ATOMIC) while the switch ran the rings
			 * dry. Mainline pattern instead: drop THIS frame and re-arm the SAME cluster
			 * (still mapped; never unmapped, never seen by the stack), then advance.
			 */
			dma_sync_single_for_device(swnic_dmadev, rx_ri[mbx].dma,
						   size_of_cluster, DMA_FROM_DEVICE);
			rtl819x_rx_oom_recycle++;
			if (swnic_dev)
				swnic_dev->stats.rx_dropped++;
			mb->m_len = 0;
			wmb();
			mr[mbx] |= DESC_SWCORE_OWNED;
			rr[idx] |= DESC_SWCORE_OWNED;
			rxCurr = NEXT_IDX(idx, rxCnt);
			continue;
		}

		/* Hand the received cluster up. */
		dma_unmap_single(swnic_dmadev, rx_ri[mbx].dma,
				 size_of_cluster, DMA_FROM_DEVICE);
		info->input = (void *)r_skb;
		info->len = len - 4;
		info->pid = ph->ph_portlist & 0x7;
		info->vid = ph->ph_vlanId & 0x0fff;

		/* CPU-tag bring-up instrument. (Under the old Fork A model the trunk was
		 * the only ingress the SoC ever saw, so ph_portlist was a constant and
		 * info->pid meaningless.) With the vendor CPU-tag mode on at
		 * BOTH ends, the SoC MAC strips the 4-byte 0x8899 tag in hardware and
		 * ph_portlist carries the REAL source jack — so this printing 2 for the
		 * host and 4 for the WAN peer is the gate for that phase.
		 * ph_asic0 is dumped too: it carries srcExtPortNum(0..1)/extPortList(8..11),
		 * i.e. how the CPU (port 8) shows up once it is an extension port. */
		if (unlikely(pid_dump > 0)) {
			pid_dump--;
			/* ph_asic0 bitfields, vendor common/mbuf.h:87-94 (LE):
			 *   [1:0] srcExtPortNum  [2] l2Trans  [3] isOriginal
			 *   [4]   hwFwd          [11:8] extPortList  [14:12] queueId
			 * hwFwd  = "copy from HSA bit 200" -- the ASIC's own HARDWARE FORWARD
			 *          flag: 1 means the switch already forwarded this frame.
			 * isOrig = "DP included cpu port or more than one ext port" -- i.e.
			 *          the destination portlist contained the CPU, so what we are
			 *          holding is a COPY, not the only delivery.
			 * Together they separate "the ASIC gave up and punted to us" (hwFwd=0)
			 * from "the ASIC forwarded it and also copied us" (hwFwd=1,isOrig=1) --
			 * the latter would mean the datapath is offloading while the CPU still
			 * burns a full packet's work on every frame, which looks identical to
			 * "no offload" in a bytes-through-CPU metric. */
			pr_err("rtl819x pid: port=%u vid=%u hwFwd=%u isOrig=%u l2Tr=%u extPL=%u srcExt=%u asic0=%04x reason=%04x len=%u\n",
			       info->pid, info->vid,
			       (ph->ph_asic0 >> 4) & 1,	/* hwFwd */
			       (ph->ph_asic0 >> 3) & 1,	/* isOriginal */
			       (ph->ph_asic0 >> 2) & 1,	/* l2Trans */
			       (ph->ph_asic0 >> 8) & 0xf,	/* extPortList */
			       ph->ph_asic0 & 3,		/* srcExtPortNum */
			       ph->ph_asic0, ph->ph_reason, len);
		}
		pr_err_once("rtl819x DP: first RX frame (len=%d)\n", info->len);

		/* M7 FCS wedge signal (doc above): verify the hardware-provided FCS
		 * against the delivered bytes the stack will actually consume.
		 * M7.3 line-rate: SAMPLE 1-in-8 large frames instead of every one.
		 * The full-rate check taxed the very CPU punt path it guards
		 * (~5-10 us Sarwate CRC per 1500 B frame ~= up to ~13% of the 1 GHz
		 * 24Kc at the ~13 kpps software-forwarding rate) — pure fast-path
		 * overhead on the pre-offload/trapped packets whose survival decides
		 * whether a flow lives long enough to reach hardware (rtl819x-eth.c
		 * watchdog note). Detector power is preserved: a wedged fabric
		 * corrupts ~93% of large frames, so a 1/8 sample still accrues the
		 * >=4-fails/4:1-majority gate within one 2.5 s window under any real
		 * traffic; arming (>=2 good sampled larges in one window) just needs
		 * ~16 large frames in 2.5 s — any SSH/bulk burst provides that. */
		if (len > 132) {
			static u32 fcs_sample;

			if (!(fcs_sample++ & 0x7)) {
				u8 *d = ((struct sk_buff *)r_skb)->data;
				u32 want = get_unaligned_le32(d + len - 4);
				u32 got = ~crc32_le(~0u, d, len - 4);

				if (got == want)
					rtl819x_rx_fcs_ok++;
				else
					rtl819x_rx_fcs_fail++;
			}
		}

		/* M7 wedge discriminator (see rx_dump doc at the top of this file). */
		if (unlikely(rtl819x_rx_dump > 0) && len > 132) {
			u8 *cv = ((struct sk_buff *)r_skb)->data;
			volatile u8 *uv = (volatile u8 *)
				(0xA0000000u | ((u32)rx_ri[mbx].dma & 0x1FFFFFFFu));
			int i, diff = -1;

			rtl819x_rx_dump--;
			for (i = 0; i < (int)len; i++)
				if (cv[i] != uv[i]) { diff = i; break; }
			pr_err("rxdump idx=%u ph_len=%u ph_reason=%04x m_len=%u m_next=%08x m_data=%08x dma=%08x cache-vs-uncache-diff@%d\n",
			       idx, len, ph->ph_reason, mb->m_len, mb->m_next,
			       mb->m_data, (u32)rx_ri[mbx].dma, diff);
			print_hex_dump(KERN_ERR, "rxd-head-c: ", DUMP_PREFIX_OFFSET,
				       16, 1, cv, 48, false);
			print_hex_dump(KERN_ERR, "rxd-head-u: ", DUMP_PREFIX_OFFSET,
				       16, 1, (void *)(uintptr_t)uv, 48, false);
			print_hex_dump(KERN_ERR, "rxd-tail-c: ", DUMP_PREFIX_OFFSET,
				       16, 1, cv + len - 16, 16, false);
			/* T5-diag: ring pairing around idx (own bit = bit 0). */
			{
				uint32 p = (idx + rxCnt - 1) % rxCnt, n = NEXT_IDX(idx, rxCnt),
				       n2 = NEXT_IDX(n, rxCnt);

				/* m_len[-1] = the previous frame's m_len saved before it was zeroed (S-2) */
				pr_err("rxd-ring idx=%u ph_mbuf=%08x(exp %08x) m_pkthdr=%08x(exp %08x) m_len[-1,0,+1,+2]=%u,%u,%u,%u rr[-1..+2]=%08x %08x %08x %08x mr[-1..+2]=%08x %08x %08x %08x RPDCR0=%08x RMDCR0=%08x\n",
				       idx, ph->ph_mbuf, RXMB_P(idx), mb->m_pkthdr, RXPH_P(idx),
				       t5_prev_mlen, mb->m_len, RXMB(n)->m_len, RXMB(n2)->m_len,
				       rr[p], rr[idx], rr[n], rr[n2], mr[p], mr[idx], mr[n], mr[n2],
				       REG32(CPURPDCR0), REG32(CPURMDCR0));
			}
		}

		/* Install the fresh cluster into the mbuf + bookkeeping. */
		rx_ri[mbx].skb = (uintptr_t)nskb;
		rx_ri[mbx].dma = ndma;
		mb->m_data = (uint32)ndma;
		mb->m_extbuf = (uint32)ndma;
		mb->m_len = 0;
		mb->m_extsize = size_of_cluster;
		mb->skb = (uint32)(uintptr_t)nskb;

		/* Re-arm mbuf first, then pkthdr, then advance. */
		wmb();
		mr[mbx] |= DESC_SWCORE_OWNED;
		rr[idx] |= DESC_SWCORE_OWNED;
		rxCurr = NEXT_IDX(idx, rxCnt);

		{
			u32 isr = REG32(CPUIISR);
			if (unlikely(isr & PKTHDR_DESC_RUNOUT_IP_ALL))
				rtl819x_rx_pkthdr_runout++;
			if (unlikely(isr & MBUF_DESC_RUNOUT_IP_ALL))
				rtl819x_rx_mbuf_runout++;
		}
		REG32(CPUIISR) = (MBUF_DESC_RUNOUT_IP_ALL | PKTHDR_DESC_RUNOUT_IP_ALL);
		SMP_UNLOCK_ETH_RECV(flags);
		return RTL_NICRX_OK;
	}

	SMP_UNLOCK_ETH_RECV(flags);
	return RTL_NICRX_NULL;
}

static int32 _New_swNic_send(void *skb, void *output, uint32 len,
			     rtl_nicTx_info *nicTx)
{
	volatile uint32 *tr = TXR();
	struct rtl_pktHdr *ph;
	struct rtl_mBuf *mb;
	uint32 idx = txCurr, next;

	if (unlikely(!swnic_ready))		/* T6d I-1 */
		return FAILED;
	next = NEXT_IDX(idx, txCnt);
	if (next == txDoneIdx)
		return FAILED;			/* ring full */
	if ((tr[idx] & DESC_OWNED_BIT) != DESC_RISC_OWNED)
		return FAILED;			/* slot not reclaimed yet */

	ph = TXPH(idx);
	mb = TXMB(idx);

	/* Pad small packets; hardware appends the CRC. */
	if (len < 60)
		len = 64;
	else
		len += 4;

	mb->m_data = (uint32)(uintptr_t)output;
	mb->m_extbuf = (uint32)(uintptr_t)output;
	mb->m_len = len;
	mb->m_extsize = len;
	mb->m_next = 0;
	/* Bug #13: the 8197F mbuf own bit is 0x80, NOT the legacy 0x02 — without
	 * it the OUTGOING (direct-TX) descriptor path rejects the buffer and
	 * wedges ALL TX (the prior 0x8800 attempt wedged exactly here, m_flags
	 * was still 0x1E). TX-only: the RX pre-seed keeps legacy MBUF_USED. */
	mb->m_flags = MBUF_USED_8197F | MBUF_EXT | MBUF_PKTHDR | MBUF_EOR;
	mb->skb = (uint32)(uintptr_t)skb;

	/*
	 * Bug #13 clean-slate: zero every HW-interpreted pkthdr field before the
	 * writes below. Offsets +4..+23 = ph_asic0..ph_ptpbits; TX pkthdrs are
	 * ring-recycled, so stale bits (ph_reason, ph_asic1 linkID/tag fields,
	 * ph_flags2, ph_ipbits, ...) would otherwise ride into the OUTGOING
	 * descriptor. Preserves ph_mbuf (+0) and the sw scratch words (+24..).
	 */
	memset((u8 *)ph + 4, 0, 20);
	ph->ph_len = len;
	ph->ph_vlanId = nicTx->vid & 0x0fff;
	ph->ph_portlist = nicTx->portlist & 0x3f;
	/*
	 * Bug #13 (box-originated cold UNICAST never egressed the RGMII trunk):
	 * vendor direct-TX recipe — ph_flags = PKTHDR_USED|PKT_OUTGOING = 0x8800
	 * in the 8197F bit positions (PKTHDR_USED_8197F = 0x8000, NOT the legacy
	 * 0x0200 this port half-carried). 0x8800 makes the switch egress
	 * ph_portlist VERBATIM with no L2 lookup, so a unicast DA on a cold FDB
	 * can no longer be dropped inside the switch (broadcast/ARP already got
	 * out via VLAN-membership flooding; unicast did not). Requires the mbuf
	 * 0x80 own bit above (m_flags 0x9C) or the OUTGOING path rejects the
	 * buffer and wedges ALL TX. nicTx->flags is OR'd on top so a future
	 * HWLOOKUP request still passes through (it is 0 on the xmit path today).
	 */
	ph->ph_flags = PKTHDR_USED_8197F | PKT_OUTGOING | nicTx->flags;
	/*
	 * ph_srcExtPortNum = CPU (3) for EVERY CPU-injected frame, not just the
	 * HWLOOKUP path. With srcExtPort left at 0 the switch reads the source as
	 * physical port 0 and SOURCE-PORT-FILTERS it out of the egress portmask —
	 * and port 0 IS the single RGMII trunk to the RTL8367S. So a direct-portlist
	 * CPU frame egressed to ports 0-5 gets the trunk stripped, and
	 * box-initiated traffic (ARP, unicast on a cold FDB) never reaches the wire
	 * while host-initiated traffic (real ingress on port 0 -> flood to CPU) does.
	 * Marking the source as the CPU stops the trunk being filtered. (Same value
	 * the HWLOOKUP branch already used; see rtl865x_asichal.c PORT0_ROUTER_MODE
	 * note re: source-port filtering blocking egress back out the trunk.)
	 */
	ph->ph_asic0 = (3 << 0);	/* ph_srcExtPortNum = CPU */
	if (nicTx->flags & PKTHDR_HWLOOKUP) {
		/* CPU-injected frame, let the switch L2-bridge it (translation of
		 * the old tx_hwlkup|tx_bridge|tx_extspa=CPU descriptor bits). */
		ph->ph_flags |= PKTHDR_BRIDGING;
	}

	tx_ri[idx].skb = (uintptr_t)skb;
	tx_ri[idx].dma = (dma_addr_t)(uintptr_t)output;

	/* Publish descriptor contents, then hand the slot to the switch core. */
	wmb();
	tr[idx] |= DESC_SWCORE_OWNED;
	txCurr = next;

	/* Ring the Tx doorbell (8197F: clear bit29 first, per vendor). */
	REG32(CPUICR) = REG32(CPUICR) & ~(1u << 29);
	REG32(CPUICR) |= TXFD;
	return SUCCESS;
}

uint32 New_swNic_txFree(void)
{
	uint32 curr, done;

	if (unlikely(!READ_ONCE(swnic_ready) || !txCnt))
		return 0;
	curr = READ_ONCE(txCurr);
	done = READ_ONCE(txDoneIdx);
	/* Ring holds at most txCnt - 1 descriptors (NEXT_IDX(curr) == done means full). */
	if (done > curr)
		return done - curr - 1;
	return txCnt - (curr - done) - 1;
}

int32 New_swNic_send(void *skb, void *output, uint32 len, rtl_nicTx_info *nicTx)
{
	int ret;
	unsigned long flags = 0;

	SMP_LOCK_ETH_XMIT(flags);
	ret = _New_swNic_send(skb, output, len, nicTx);
	SMP_UNLOCK_ETH_XMIT(flags);
	return ret;
}

/*
 * Reclaim completed Tx descriptors: a slot the switch core has transmitted is
 * handed back CPU-owned (own bit cleared).  Walk from txDoneIdx toward txCurr,
 * freeing the stashed sk_buffs, stopping at the first still-pending slot.
 */
int32 New_swNic_txDone(int idx)
{
	unsigned long flags = 0;
	volatile uint32 *tr;
	int loops = 0;

	if (unlikely(!READ_ONCE(swnic_ready)))	/* T6d I-1 */
		return 0;

	SMP_LOCK_ETH_XMIT(flags);
	tr = TXR();

	while (txDoneIdx != txCurr) {
		struct sk_buff *skb;

		if (++loops > (int)txCnt) {
			pr_err_ratelimited("swnic txDone: loop bound (cnt=%u) hit\n",
					   txCnt);
			break;
		}

		/* still switch-owned -> not yet transmitted, stop here */
		if ((tr[txDoneIdx] & DESC_OWNED_BIT) != DESC_RISC_OWNED)
			break;

		skb = (struct sk_buff *)(uintptr_t)tx_ri[txDoneIdx].skb;
		if (skb) {
			if (tx_ri[txDoneIdx].dma)
				dma_unmap_single(swnic_dmadev, tx_ri[txDoneIdx].dma,
						 skb->len, DMA_TO_DEVICE);
			SMP_UNLOCK_ETH_XMIT(flags);
			dev_kfree_skb_any(skb);
			SMP_LOCK_ETH_XMIT(flags);
			tx_ri[txDoneIdx].skb = 0;
			tx_ri[txDoneIdx].dma = 0;
			TXMB(txDoneIdx)->skb = 0;
		}

		txDoneIdx = NEXT_IDX(txDoneIdx, txCnt);
	}

	SMP_UNLOCK_ETH_XMIT(flags);
	return 0;
}

/*
 * A cluster still sitting in the Rx ring was never handed to the stack, so
 * its skb_shared_info MUST still be the pristine one __build_skb() wrote:
 * nr_frags == 0, frag_list == NULL. Forensics on a ramoops-only boot crash
 * (four captured occurrences, decoded byte-for-byte against this exact
 * build's own vmlinux) showed it can instead hold ASCII kernel-log text —
 * e.g. "P: f" from the "rtl819x DP: first RX frame" pr_err_once() above,
 * "nic " from the "swnic rx#%d ..." trace line — meaning something copies
 * log text over the tail of a live cluster's page-frag. Freeing such an skb
 * walks frags[] and put_page()s a text word as a struct page, crashing deep
 * in skb_release_data() on what looks like unrelated heap corruption. Until
 * the actual writer is found, refuse to free a clobbered shinfo as if it
 * were real — clear it and log the region so the writer can be identified
 * from the surrounding boot log next time this fires.
 */
static bool rx_cluster_shinfo_sane(struct sk_buff *skb, uint32 j)
{
	struct skb_shared_info *si = skb_shinfo(skb);

	if (likely(!si->nr_frags && !si->frag_list))
		return true;

	pr_err("swnic: rx_ri[%u] cluster shinfo clobbered: skb=%p head=%p end=%p nr_frags=%u frag_list=%p\n",
	       j, skb, skb->head, skb_end_pointer(skb), si->nr_frags, si->frag_list);
	print_hex_dump(KERN_ERR, "swnic clobber: ", DUMP_PREFIX_OFFSET,
		       16, 1, si, 128, true);
	si->nr_frags = 0;
	si->frag_list = NULL;
	return false;
}

/* Free the Rx cluster sk_buffs (leave the coherent pools/rings intact). */
void New_swNic_freeRxBuf(void)
{
	uint32 j;

	txCurr = txDoneIdx = 0;

	if (rx_ri) {
		for (j = 0; j < rxCnt; j++) {
			struct sk_buff *skb =
				(struct sk_buff *)(uintptr_t)rx_ri[j].skb;
			if (skb) {
				if (rx_ri[j].dma)
					dma_unmap_single(swnic_dmadev, rx_ri[j].dma,
							 size_of_cluster,
							 DMA_FROM_DEVICE);
				rx_cluster_shinfo_sane(skb, j);
				dev_kfree_skb_any(skb);
				rx_ri[j].skb = 0;
				rx_ri[j].dma = 0;
			}
		}
	}
	rxCurr = 0;
}

/* Tear the rings down entirely (driver remove / open-failure unwind). */
void New_swNic_freeRings(void)
{
	uint32 j;

	swnic_ready = false;	/* T6d I-1 */
	New_swNic_freeRxBuf();

	if (tx_ri) {
		for (j = 0; j < txCnt; j++) {
			struct sk_buff *skb =
				(struct sk_buff *)(uintptr_t)tx_ri[j].skb;
			if (skb) {
				if (tx_ri[j].dma)
					dma_unmap_single(swnic_dmadev, tx_ri[j].dma,
							 skb->len, DMA_TO_DEVICE);
				dev_kfree_skb_any(skb);
				tx_ri[j].skb = 0;
				tx_ri[j].dma = 0;
			}
		}
	}

	free_all_coherent();
}
