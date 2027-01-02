// SPDX-License-Identifier: GPL-2.0-only
/*
 * nnp_coord_tun.c — Coordinator-Owned NNP-TUN Policy, Admission, Lifecycle,
 * Firmware-Reload Replay, and RX Classification Subsystem.
 *
 * Layering contract (HAL + Coord):
 *   - Layer 1 (HAL, `nnp_drv_core.c`): Pure-L1 SDT0/SDT15/SDT16 register &
 *     shadow operations (no sk_buff, no RCU, no Linux UAPI).
 *   - Layer 2 (Coord, this file + `nnp_coord.c`): Single source of truth for
 *     TUN v2 policy, FakeIP/bypass/LAN-ACL/MAC-ACL/direct_ht snapshots,
 *     hardware reload replay, policy epoch & conflict flow eviction.
 *   - Layer 3 (Adapters, `nnp_ctl_cdev.c` / `nnp_kmod.c` / `nnp_flow_offload.c`):
 *     Thin UAPI dispatch and datapath hooks with zero policy state.
 *
 * Lock order: `vpriv->base.datapath_lock` -> HAL (`np_ind_lock`) ->
 * `coord->snap_lock`. `direct_ht_lock` is an independent leaf spinlock.
 * All structs > 128B are heap-allocated to enforce `< 512B` stack frames.
 */
#include <linux/etherdevice.h>
#include <linux/if_vlan.h>
#include <linux/in.h>
#include <linux/in6.h>
#include <linux/ip.h>
#include <linux/ipv6.h>
#include <linux/jhash.h>
#include <linux/jiffies.h>
#include <linux/netdevice.h>
#include <linux/page_frag_cache.h>
#include <linux/rcupdate.h>
#include <linux/seq_file.h>
#include <linux/skbuff.h>
#include <linux/slab.h>
#include <linux/sort.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/tcp.h>
#include <net/xdp.h>
#include <linux/uaccess.h>
#include <linux/udp.h>
#include <linux/unaligned.h>
#include <linux/vmalloc.h>
#include <linux/workqueue.h>
#include <net/ip.h>

#include "nnp_kmod.h"
#include "nnp_coord.h"
#include "nnp_uapi.h"

#define NNP_TUN_DIRECT_BUCKETS		1024U
#define NNP_TUN_DIRECT_WAYS		4U
#define NNP_TUN_DIRECT_SLOTS		(NNP_TUN_DIRECT_BUCKETS * NNP_TUN_DIRECT_WAYS)
#define NNP_TUN_DIRECT_DEF_TTL_SEC	600U
#define NNP_TUN_DIRECT_GC_INTERVAL_MS	30000U
#define NNP_TUN_DPORT_WORDS		4096U

/* Compile-time binary ABI compatibility guards (`0x0a` 608B & `0x0e` 216B) */
static_assert(sizeof(struct zte_npu_tun_op_req) == 608U,
	      "zte_npu_tun_op_req ABI size mismatch");
static_assert(sizeof(struct zte_npu_ip4_range) == 8U,
	      "zte_npu_ip4_range ABI size mismatch");
static_assert(sizeof(struct zte_npu_ip6_range) == 32U,
	      "zte_npu_ip6_range ABI size mismatch");
static_assert(sizeof(struct zte_npu_direct_ip_item) == 20U,
	      "zte_npu_direct_ip_item ABI size mismatch");
static_assert(offsetof(struct zte_npu_direct_ip_item, addr) == 4U,
	      "zte_npu_direct_ip_item.addr ABI offset mismatch");
static_assert(sizeof(struct zte_npu_tun_v2_req) == 216U,
	      "zte_npu_tun_v2_req ABI size mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, fakeip4_net) == 48U,
	      "zte_npu_tun_v2_req.fakeip4_net ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, fakeip6_hi) == 56U,
	      "zte_npu_tun_v2_req.fakeip6_hi ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, bypass_v4_ptr) == 96U,
	      "zte_npu_tun_v2_req.bypass_v4_ptr ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, port_bitmap_ptr) == 136U,
	      "zte_npu_tun_v2_req.port_bitmap_ptr ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, direct_batch_ptr) == 144U,
	      "zte_npu_tun_v2_req.direct_batch_ptr ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, status_flags) == 152U,
	      "zte_npu_tun_v2_req.status_flags ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, rx_fakeip_hits) == 160U,
	      "zte_npu_tun_v2_req.rx_fakeip_hits ABI offset mismatch");
static_assert(offsetof(struct zte_npu_tun_v2_req, tx_dl_sqm_punts) == 208U,
	      "zte_npu_tun_v2_req.tx_dl_sqm_punts ABI offset mismatch");
static_assert((u32)_IOWR('N', 0x0e, struct zte_npu_tun_v2_req) == 0xc0d84e0eU,
	      "legacy 'N' TUN_CFG_V2 ioctl number mismatch");
static_assert((u32)NNP_IOC_TUN_CFG_V2 == 0xc0d8560eU,
	      "NNP_IOC_TUN_CFG_V2 ioctl number mismatch");

struct nnp_tun_ip6_range_host {
	u64 s_hi;
	u64 s_lo;
	u64 e_hi;
	u64 e_lo;
};

struct nnp_tun_direct_slot {
	u32 seq;
	u8  family;
	u8  valid;
	u16 pad;
	u32 addr4;
	u32 addr6[4];
	unsigned long expire_jiffies;
};

struct nnp_tun_v2_cfg {
	bool active;
	bool route_fib;
	bool dl_direct;
	bool ppu_dport;
	bool acl_allowlist;
	bool lan_mac_acl;
	bool has_fakeip4;
	bool has_fakeip6;
	u32  flags;
	u32  route_fwmark;
	char tun_name[IFNAMSIZ];
	char lan_name[IFNAMSIZ];
	__be32 fakeip4_net;
	__be32 fakeip4_mask;
	u8   fakeip4_plen;
	u8   fakeip6_plen;
	u64  fakeip6_hi;
	u64  fakeip6_lo;
	u64  fakeip6_mask_hi;
	u64  fakeip6_mask_lo;

	struct zte_npu_ip4_range *bypass_v4;
	u32 bypass_v4_count;
	struct nnp_tun_ip6_range_host *bypass_v6;
	u32 bypass_v6_count;
	struct zte_npu_ip4_range *lan_acl_v4;
	u32 lan_acl_v4_count;
	struct nnp_tun_ip6_range_host *lan_acl_v6;
	u32 lan_acl_v6_count;
	u8 (*lan_macs)[ETH_ALEN];
	u16 lan_mac_count;
};

struct nnp_tun_v2_stats {
	atomic64_t rx_fakeip_sw_hits;
	atomic64_t rx_route_hits;
	atomic64_t rx_xdp_xmits;
	atomic64_t rx_xdp_drops;
	atomic64_t rx_xdp_csum_valid;
	atomic64_t rx_dport_bypasses;
	atomic64_t rx_cn_acl_bypasses;
	atomic64_t rx_direct_ht_hits;
	atomic64_t tx_dl_direct_pkts;
	atomic64_t tx_dl_sqm_punts;
};

struct nnp_coord_tun_state {
	struct nnp_kmod_priv *vpriv;

	/* Policy state protected by `vpriv->base.datapath_lock` for writers */
	bool enabled;
	bool active;
	bool dport_armed;
	u32  dport_count;
	u32 *saved_dport_bm; /* 16 KiB replay mirror for FW reload */
	struct nnp_tun_v2_cfg __rcu *cfg;

	/* Lockless-reader direct IP hash table (leaf spinlock for writers) */
	spinlock_t direct_ht_lock;
	struct nnp_tun_direct_slot *direct_ht;
	u32 direct_entries;
	struct delayed_work direct_gc_work;
	bool stopping;

	struct nnp_tun_v2_stats stats;
};

/* =========================================================================
 * Helper: Whitelist, Range Sorting & O(log N) Binary Search
 * ========================================================================= */
static bool nnp_tun_name_whitelisted(const char *name)
{
	static const char *const prefixes[] = {
		"prism", "utun", "Meta", "mihomo", "clash", "sing",
	};
	size_t i, len;

	if (!name || !name[0])
		return false;
	len = strnlen(name, IFNAMSIZ);
	if (len == 0 || len >= IFNAMSIZ)
		return false;
	for (i = 0; i < len; ++i) {
		unsigned char c = (unsigned char)name[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '-' || c == '_'))
			return false;
	}
	for (i = 0; i < ARRAY_SIZE(prefixes); ++i) {
		if (!strncmp(name, prefixes[i], strlen(prefixes[i])))
			return true;
	}
	return false;
}

static int nnp_tun_cmp_v4_range(const void *a, const void *b)
{
	const struct zte_npu_ip4_range *ra = a;
	const struct zte_npu_ip4_range *rb = b;

	if (ra->start_host < rb->start_host)
		return -1;
	if (ra->start_host > rb->start_host)
		return 1;
	if (ra->end_host < rb->end_host)
		return -1;
	if (ra->end_host > rb->end_host)
		return 1;
	return 0;
}

static inline int nnp_tun_u128_cmp(u64 ahi, u64 alo, u64 bhi, u64 blo)
{
	if (ahi < bhi)
		return -1;
	if (ahi > bhi)
		return 1;
	if (alo < blo)
		return -1;
	if (alo > blo)
		return 1;
	return 0;
}

static int nnp_tun_cmp_v6_range(const void *a, const void *b)
{
	const struct nnp_tun_ip6_range_host *ra = a;
	const struct nnp_tun_ip6_range_host *rb = b;
	int c = nnp_tun_u128_cmp(ra->s_hi, ra->s_lo, rb->s_hi, rb->s_lo);

	if (c != 0)
		return c;
	return nnp_tun_u128_cmp(ra->e_hi, ra->e_lo, rb->e_hi, rb->e_lo);
}

static bool nnp_tun_match_v4_ranges(const struct zte_npu_ip4_range *arr,
				    u32 count, u32 ip_host)
{
	u32 lo = 0U, hi = count;

	if (!arr || count == 0U)
		return false;
	while (lo < hi) {
		u32 mid = lo + ((hi - lo) >> 1);
		const struct zte_npu_ip4_range *r = &arr[mid];

		if (ip_host < r->start_host) {
			hi = mid;
		} else if (ip_host > r->end_host) {
			lo = mid + 1U;
		} else {
			return true;
		}
	}
	return false;
}

static bool nnp_tun_match_v6_ranges(const struct nnp_tun_ip6_range_host *arr,
				    u32 count, u64 hi_h, u64 lo_h)
{
	u32 lo = 0U, hi = count;

	if (!arr || count == 0U)
		return false;
	while (lo < hi) {
		u32 mid = lo + ((hi - lo) >> 1);
		const struct nnp_tun_ip6_range_host *r = &arr[mid];

		if (nnp_tun_u128_cmp(hi_h, lo_h, r->s_hi, r->s_lo) < 0) {
			hi = mid;
		} else if (nnp_tun_u128_cmp(hi_h, lo_h, r->e_hi, r->e_lo) > 0) {
			lo = mid + 1U;
		} else {
			return true;
		}
	}
	return false;
}

static bool nnp_tun_match_lan_mac(const u8 (*macs)[ETH_ALEN], u16 count,
				  const u8 *smac)
{
	u16 i;

	if (!macs || count == 0U || !smac)
		return false;
	for (i = 0U; i < count; ++i) {
		if (ether_addr_equal(macs[i], smac))
			return true;
	}
	return false;
}

static void nnp_tun_cfg_destroy(struct nnp_tun_v2_cfg *cfg)
{
	if (!cfg)
		return;
	kvfree(cfg->bypass_v4);
	kvfree(cfg->bypass_v6);
	kvfree(cfg->lan_acl_v4);
	kvfree(cfg->lan_acl_v6);
	kvfree(cfg->lan_macs);
	kfree(cfg);
}

static int nnp_tun_copy_v4_ranges(u64 uptr, u32 count,
				  struct zte_npu_ip4_range **out_arr,
				  u32 *out_cnt)
{
	struct zte_npu_ip4_range *arr;
	u32 i, out_n = 0U;

	*out_arr = NULL;
	*out_cnt = 0U;
	if (count == 0U)
		return 0;
	if (!uptr || count > ZTE_NPU_TUN_V2_MAX_V4_RANGES)
		return -EINVAL;

	arr = kvmalloc_array(count, sizeof(*arr), GFP_KERNEL);
	if (!arr)
		return -ENOMEM;
	if (copy_from_user(arr, u64_to_user_ptr(uptr),
			   (size_t)count * sizeof(*arr))) {
		kvfree(arr);
		return -EFAULT;
	}
	for (i = 0U; i < count; ++i) {
		if (arr[i].start_host > arr[i].end_host) {
			kvfree(arr);
			return -EINVAL;
		}
	}
	sort(arr, count, sizeof(*arr), nnp_tun_cmp_v4_range, NULL);
	/* Merge overlapping/adjacent ranges so binary search is exact */
	for (i = 0U; i < count; ++i) {
		if (out_n == 0U) {
			arr[out_n++] = arr[i];
		} else {
			struct zte_npu_ip4_range *prev = &arr[out_n - 1U];

			if (arr[i].start_host <= prev->end_host ||
			    (prev->end_host != U32_MAX &&
			     arr[i].start_host == prev->end_host + 1U)) {
				if (arr[i].end_host > prev->end_host)
					prev->end_host = arr[i].end_host;
			} else {
				arr[out_n++] = arr[i];
			}
		}
	}
	*out_arr = arr;
	*out_cnt = out_n;
	return 0;
}

static int nnp_tun_copy_v6_ranges(u64 uptr, u32 count,
				  struct nnp_tun_ip6_range_host **out_arr,
				  u32 *out_cnt)
{
	struct zte_npu_ip6_range *raw;
	struct nnp_tun_ip6_range_host *arr;
	u32 i, out_n = 0U;

	*out_arr = NULL;
	*out_cnt = 0U;
	if (count == 0U)
		return 0;
	if (!uptr || count > ZTE_NPU_TUN_V2_MAX_V6_RANGES)
		return -EINVAL;

	raw = kvmalloc_array(count, sizeof(*raw), GFP_KERNEL);
	if (!raw)
		return -ENOMEM;
	if (copy_from_user(raw, u64_to_user_ptr(uptr),
			   (size_t)count * sizeof(*raw))) {
		kvfree(raw);
		return -EFAULT;
	}
	arr = kvmalloc_array(count, sizeof(*arr), GFP_KERNEL);
	if (!arr) {
		kvfree(raw);
		return -ENOMEM;
	}
	for (i = 0U; i < count; ++i) {
		arr[i].s_hi = be64_to_cpu(raw[i].start_hi);
		arr[i].s_lo = be64_to_cpu(raw[i].start_lo);
		arr[i].e_hi = be64_to_cpu(raw[i].end_hi);
		arr[i].e_lo = be64_to_cpu(raw[i].end_lo);
		if (nnp_tun_u128_cmp(arr[i].s_hi, arr[i].s_lo,
				     arr[i].e_hi, arr[i].e_lo) > 0) {
			kvfree(arr);
			kvfree(raw);
			return -EINVAL;
		}
	}
	kvfree(raw);

	sort(arr, count, sizeof(*arr), nnp_tun_cmp_v6_range, NULL);
	for (i = 0U; i < count; ++i) {
		if (out_n == 0U) {
			arr[out_n++] = arr[i];
		} else {
			struct nnp_tun_ip6_range_host *prev = &arr[out_n - 1U];

			if (nnp_tun_u128_cmp(arr[i].s_hi, arr[i].s_lo,
					     prev->e_hi, prev->e_lo) <= 0) {
				if (nnp_tun_u128_cmp(arr[i].e_hi, arr[i].e_lo,
						     prev->e_hi,
						     prev->e_lo) > 0) {
					prev->e_hi = arr[i].e_hi;
					prev->e_lo = arr[i].e_lo;
				}
			} else {
				arr[out_n++] = arr[i];
			}
		}
	}
	*out_arr = arr;
	*out_cnt = out_n;
	return 0;
}

static int nnp_tun_copy_lan_macs(u64 uptr, u16 count,
				 u8 (**out_macs)[ETH_ALEN], u16 *out_cnt)
{
	u8 (*macs)[ETH_ALEN];

	*out_macs = NULL;
	*out_cnt = 0U;
	if (count == 0U)
		return 0;
	if (!uptr || count > ZTE_NPU_TUN_V2_MAX_MACS)
		return -EINVAL;

	macs = kvmalloc_array(count, ETH_ALEN, GFP_KERNEL);
	if (!macs)
		return -ENOMEM;
	if (copy_from_user(macs, u64_to_user_ptr(uptr),
			   (size_t)count * ETH_ALEN)) {
		kvfree(macs);
		return -EFAULT;
	}
	*out_macs = macs;
	*out_cnt = count;
	return 0;
}

/* =========================================================================
 * Direct-IP Lockless-Reader Hash Table (1024x4-way + TTL GC)
 * ========================================================================= */
static u32 nnp_tun_direct_bucket(u8 family, const u8 addr[16])
{
	if (family == AF_INET) {
		u32 ip4 = get_unaligned((const u32 *)addr);

		return jhash_1word(ip4, 0x5a746531U) &
		       (NNP_TUN_DIRECT_BUCKETS - 1U);
	}
	return jhash2((const u32 *)addr, 4U, 0x5a746536U) &
	       (NNP_TUN_DIRECT_BUCKETS - 1U);
}

static bool nnp_tun_direct_slot_match(const struct nnp_tun_direct_slot *s,
				      u8 family, const u8 addr[16])
{
	if (s->family != family)
		return false;
	if (family == AF_INET)
		return s->addr4 == get_unaligned((const u32 *)addr);
	return memcmp(s->addr6, addr, 16U) == 0;
}

static void nnp_tun_direct_apply_item(struct nnp_coord_tun_state *tun,
				      const struct zte_npu_direct_ip_item *it)
{
	u32 bkt, base, w, victim = 0U;
	int match = -1, empty = -1;
	unsigned long now = jiffies, oldest = 0UL;
	bool have_oldest = false;
	unsigned long ttl_j;

	if (!tun || !tun->direct_ht)
		return;
	if (it->family != AF_INET && it->family != AF_INET6)
		return;

	bkt = nnp_tun_direct_bucket(it->family, it->addr);
	base = bkt * NNP_TUN_DIRECT_WAYS;
	ttl_j = msecs_to_jiffies((u32)(it->ttl_sec ? it->ttl_sec :
				       NNP_TUN_DIRECT_DEF_TTL_SEC) * 1000U);

	spin_lock_bh(&tun->direct_ht_lock);
	for (w = 0U; w < NNP_TUN_DIRECT_WAYS; ++w) {
		struct nnp_tun_direct_slot *s = &tun->direct_ht[base + w];

		if (s->valid && time_after(now, s->expire_jiffies)) {
			WRITE_ONCE(s->seq, s->seq + 1U);
			smp_wmb();
			s->valid = 0U;
			smp_wmb();
			WRITE_ONCE(s->seq, s->seq + 1U);
			if (tun->direct_entries > 0U)
				tun->direct_entries--;
		}
		if (!s->valid) {
			if (empty < 0)
				empty = (int)w;
			continue;
		}
		if (nnp_tun_direct_slot_match(s, it->family, it->addr)) {
			match = (int)w;
			break;
		}
		if (!have_oldest || time_before(s->expire_jiffies, oldest)) {
			oldest = s->expire_jiffies;
			victim = w;
			have_oldest = true;
		}
	}

	if (it->is_del) {
		if (match >= 0) {
			struct nnp_tun_direct_slot *s =
				&tun->direct_ht[base + (u32)match];

			WRITE_ONCE(s->seq, s->seq + 1U);
			smp_wmb();
			s->valid = 0U;
			smp_wmb();
			WRITE_ONCE(s->seq, s->seq + 1U);
			if (tun->direct_entries > 0U)
				tun->direct_entries--;
		}
	} else {
		u32 idx = (match >= 0) ? (u32)match :
			  ((empty >= 0) ? (u32)empty : victim);
		struct nnp_tun_direct_slot *s = &tun->direct_ht[base + idx];
		bool was_valid = s->valid != 0U;

		WRITE_ONCE(s->seq, s->seq + 1U);
		smp_wmb();
		s->family = it->family;
		if (it->family == AF_INET) {
			s->addr4 = get_unaligned((const u32 *)it->addr);
			memset(s->addr6, 0, sizeof(s->addr6));
		} else {
			s->addr4 = 0U;
			memcpy(s->addr6, it->addr, 16U);
		}
		s->expire_jiffies = now + ttl_j;
		s->valid = 1U;
		smp_wmb();
		WRITE_ONCE(s->seq, s->seq + 1U);
		if (!was_valid)
			tun->direct_entries++;
	}
	spin_unlock_bh(&tun->direct_ht_lock);
}

static void nnp_tun_direct_flush(struct nnp_coord_tun_state *tun)
{
	u32 i;

	if (!tun || !tun->direct_ht)
		return;
	spin_lock_bh(&tun->direct_ht_lock);
	for (i = 0U; i < NNP_TUN_DIRECT_SLOTS; ++i) {
		struct nnp_tun_direct_slot *s = &tun->direct_ht[i];

		if (!s->valid)
			continue;
		WRITE_ONCE(s->seq, s->seq + 1U);
		smp_wmb();
		s->valid = 0U;
		smp_wmb();
		WRITE_ONCE(s->seq, s->seq + 1U);
	}
	WRITE_ONCE(tun->direct_entries, 0U);
	spin_unlock_bh(&tun->direct_ht_lock);
}

static bool nnp_tun_direct_lookup_rcu(const struct nnp_coord_tun_state *tun,
				      u8 family, const u8 addr[16])
{
	u32 bkt, base, w;
	unsigned long now = jiffies;

	if (!tun || !tun->direct_ht || READ_ONCE(tun->direct_entries) == 0U)
		return false;

	bkt = nnp_tun_direct_bucket(family, addr);
	base = bkt * NNP_TUN_DIRECT_WAYS;
	for (w = 0U; w < NNP_TUN_DIRECT_WAYS; ++w) {
		const struct nnp_tun_direct_slot *s = &tun->direct_ht[base + w];
		u32 seq0, seq1;
		bool matched;

		seq0 = READ_ONCE(s->seq);
		if (unlikely(seq0 & 1U))
			continue;
		smp_rmb();
		matched = s->valid && !time_after(now, s->expire_jiffies) &&
			  nnp_tun_direct_slot_match(s, family, addr);
		smp_rmb();
		seq1 = READ_ONCE(s->seq);
		if (likely(seq0 == seq1) && matched)
			return true;
	}
	return false;
}

static void nnp_tun_direct_gc_work_fn(struct work_struct *work)
{
	struct nnp_coord_tun_state *tun = container_of(
		to_delayed_work(work), struct nnp_coord_tun_state,
		direct_gc_work);
	unsigned long now = jiffies;
	u32 i, active_cnt = 0U;

	if (READ_ONCE(tun->stopping) || !tun->direct_ht)
		return;

	spin_lock_bh(&tun->direct_ht_lock);
	for (i = 0U; i < NNP_TUN_DIRECT_SLOTS; ++i) {
		struct nnp_tun_direct_slot *s = &tun->direct_ht[i];

		if (!s->valid)
			continue;
		if (time_after(now, s->expire_jiffies)) {
			WRITE_ONCE(s->seq, s->seq + 1U);
			smp_wmb();
			s->valid = 0U;
			smp_wmb();
			WRITE_ONCE(s->seq, s->seq + 1U);
		} else {
			active_cnt++;
		}
	}
	WRITE_ONCE(tun->direct_entries, active_cnt);
	spin_unlock_bh(&tun->direct_ht_lock);

	if (!READ_ONCE(tun->stopping))
		schedule_delayed_work(
			&tun->direct_gc_work,
			msecs_to_jiffies(NNP_TUN_DIRECT_GC_INTERVAL_MS));
}

/* =========================================================================
 * HAL Commit & Coordinator Guard / Conflict Eviction Helpers
 * Caller holds `vpriv->base.datapath_lock`.
 * ========================================================================= */
static void nnp_tun_ensure_default_rss_locked(struct nnp_driver *drv)
{
	struct nnp_fakeip_rss_spec spec;
	u8 bkt;

	if (!drv || !drv->fw_loaded || drv->fakeip_rss_configured >= 64U)
		return;
	if ((drv->manifest.hdr.supported_feature_mask &
	     NNP_FEAT_TUN_FAKEIP) == 0U)
		return;

	for (bkt = 0U; bkt < 64U; ++bkt) {
		if ((drv->fakeip_rss_dirty64 & BIT_ULL(bkt)) != 0ULL)
			continue;
		memset(&spec, 0, sizeof(spec));
		spec.rss_bucket6 = bkt;
		spec.enabled = true;
		spec.cpu_qid4 = bkt & 3U;
		spec.punt_tag32 = NNP_FAKEIP_PUNT_MAGIC_HI | (u32)bkt;
		(void)nnp_drv_fakeip_rss_set(drv, &spec);
	}
}

static void nnp_tun_sync_guard_and_evict_locked(struct nnp_kmod_priv *vpriv)
{
	u32 evicted;

	nnp_coord_sync_tun_guard_locked(vpriv);
	(void)nnp_coord_bump_policy_epoch(vpriv);
	evicted = nnp_flow_offload_evict_tun_conflicts_locked(vpriv);
	nnp_coord_record_inval_stats(vpriv, evicted);
}

static void nnp_tun_sync_prefix_hw_locked(struct nnp_driver *drv,
					  const struct nnp_tun_v2_cfg *cfg)
{
	struct nnp_tun_prefix_cfg pcfg;

	if (!drv || !drv->fw_loaded)
		return;
	if (!cfg || !cfg->active) {
		(void)nnp_drv_tun_set_prefix_cfg(drv, NULL);
		return;
	}
	memset(&pcfg, 0, sizeof(pcfg));
	if (cfg->has_fakeip4 && cfg->fakeip4_plen >= 1U &&
	    cfg->fakeip4_plen <= 32U) {
		pcfg.has_v4 = true;
		pcfg.v4_net_be = ntohl(cfg->fakeip4_net);
		pcfg.v4_prefix_len = cfg->fakeip4_plen;
	}
	if (cfg->has_fakeip6 && cfg->fakeip6_plen >= 1U &&
	    cfg->fakeip6_plen <= 128U) {
		pcfg.has_v6 = true;
		pcfg.v6_net_be[0] = (u32)(cfg->fakeip6_hi >> 32);
		pcfg.v6_net_be[1] = (u32)(cfg->fakeip6_hi & 0xffffffffULL);
		pcfg.v6_net_be[2] = (u32)(cfg->fakeip6_lo >> 32);
		pcfg.v6_net_be[3] = (u32)(cfg->fakeip6_lo & 0xffffffffULL);
		pcfg.v6_prefix_len = cfg->fakeip6_plen;
	}
	(void)nnp_drv_tun_set_prefix_cfg(drv, &pcfg);
}

static int nnp_tun_hw_disable_locked(struct nnp_kmod_priv *vpriv,
				     struct nnp_coord_tun_state *tun)
{
	struct nnp_driver *drv = vpriv->v2_drv;
	int rc = 0;

	if (drv && drv->fw_loaded) {
		rc = nnp_drv_tun_dport_clear_all(drv);
		(void)nnp_drv_tun_set_prefix_cfg(drv, NULL);
		(void)nnp_drv_tun_fakeip_set_enable(drv, false);
	}
	if (tun->saved_dport_bm)
		memset(tun->saved_dport_bm, 0, ZTE_NPU_TUN_V2_PORT_BYTES);
	tun->enabled = false;
	tun->active = false;
	tun->dport_armed = false;
	tun->dport_count = 0U;
	return rc;
}

static void nnp_tun_bm_set_bit(u32 *bm, bool is_udp, u16 port, bool allow)
{
	u32 word_idx;
	u32 bit_mask;

	if (!bm)
		return;
	word_idx = (is_udp ? 2048U : 0U) + ((u32)port >> 5);
	bit_mask = 1U << (port & 31U);
	if (allow)
		bm[word_idx] |= bit_mask;
	else
		bm[word_idx] &= ~bit_mask;
}

static struct nnp_tun_v2_cfg *
nnp_tun_swap_cfg_locked(struct nnp_coord_tun_state *tun,
			struct nnp_tun_v2_cfg *ncfg)
{
	struct nnp_tun_v2_cfg *old;

	old = rcu_dereference_protected(
		tun->cfg,
		lockdep_is_held(&tun->vpriv->base.datapath_lock));
	rcu_assign_pointer(tun->cfg, ncfg);
	return old;
}

/* =========================================================================
 * Lifecycle & Firmware-Reload Replay
 * ========================================================================= */
int nnp_coord_tun_init(struct nnp_kmod_priv *vpriv,
		       struct nnp_coord_tun_state **out_tun)
{
	struct nnp_coord_tun_state *tun;

	if (!vpriv || !out_tun)
		return -EINVAL;
	tun = kzalloc(sizeof(*tun), GFP_KERNEL);
	if (!tun)
		return -ENOMEM;

	tun->direct_ht = kvzalloc(sizeof(*tun->direct_ht) * NNP_TUN_DIRECT_SLOTS,
				  GFP_KERNEL);
	tun->saved_dport_bm = kvzalloc(ZTE_NPU_TUN_V2_PORT_BYTES, GFP_KERNEL);
	if (!tun->direct_ht || !tun->saved_dport_bm) {
		kvfree(tun->saved_dport_bm);
		kvfree(tun->direct_ht);
		kfree(tun);
		return -ENOMEM;
	}

	tun->vpriv = vpriv;
	spin_lock_init(&tun->direct_ht_lock);
	RCU_INIT_POINTER(tun->cfg, NULL);
	INIT_DELAYED_WORK(&tun->direct_gc_work, nnp_tun_direct_gc_work_fn);
	schedule_delayed_work(
		&tun->direct_gc_work,
		msecs_to_jiffies(NNP_TUN_DIRECT_GC_INTERVAL_MS));

	*out_tun = tun;
	return 0;
}

void nnp_coord_tun_quiesce(struct nnp_coord_tun_state *tun)
{
	if (!tun)
		return;
	WRITE_ONCE(tun->stopping, true);
	cancel_delayed_work_sync(&tun->direct_gc_work);
}

void nnp_coord_tun_free(struct nnp_coord_tun_state *tun)
{
	struct nnp_tun_v2_cfg *cfg;

	if (!tun)
		return;
	nnp_coord_tun_quiesce(tun);

	cfg = rcu_dereference_protected(tun->cfg, 1);
	RCU_INIT_POINTER(tun->cfg, NULL);
	synchronize_rcu();
	nnp_tun_cfg_destroy(cfg);

	kvfree(tun->saved_dport_bm);
	kvfree(tun->direct_ht);
	kfree(tun);
}

/* Caller holds `vpriv->base.datapath_lock`. */
void nnp_coord_tun_replay_hw_locked(struct nnp_kmod_priv *vpriv)
{
	struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);
	struct nnp_driver *drv;
	u32 active_bits = 0U;

	if (!tun || !vpriv || !vpriv->v2_drv || !vpriv->v2_drv->fw_loaded)
		return;
	drv = vpriv->v2_drv;

	if (!tun->enabled) {
		tun->active = false;
		tun->dport_armed = false;
		tun->dport_count = 0U;
		nnp_coord_sync_tun_guard_locked(vpriv);
		return;
	}

	nnp_tun_ensure_default_rss_locked(drv);
	nnp_tun_sync_prefix_hw_locked(
		drv, rcu_dereference_protected(
			     tun->cfg,
			     lockdep_is_held(&vpriv->base.datapath_lock)));
	if (tun->dport_armed && tun->saved_dport_bm) {
		if (nnp_drv_tun_dport_apply_bitmap(drv, tun->saved_dport_bm,
						   &active_bits) == 0) {
			tun->dport_count = active_bits;
			tun->dport_armed = (active_bits > 0U);
		}
	} else {
		(void)nnp_drv_tun_dport_set_enable(drv, false);
		tun->dport_count = 0U;
		tun->dport_armed = false;
	}
	(void)nnp_drv_tun_fakeip_set_enable(drv, true);
	tun->active = true;
	nnp_coord_sync_tun_guard_locked(vpriv);
	(void)nnp_coord_bump_policy_epoch(vpriv);
}

/* =========================================================================
 * IOCTL 0x0a: TUN_OP (Command-String Interface -> HAL + Coord)
 * ========================================================================= */
static int nnp_tun_apply_cmd_locked(struct nnp_kmod_priv *vpriv,
				    struct nnp_coord_tun_state *tun,
				    char *cmd_buf)
{
	struct nnp_driver *drv = vpriv->v2_drv;
	char *p = cmd_buf, *line;
	int ret = 0;

	while ((line = strsep(&p, "\n;")) != NULL) {
		char *s = skip_spaces(line);
		bool is_udp = false, allow = true, hw_applied = false;
		unsigned int port = 0U;

		if (!*s)
			continue;

		if (!strncmp(s, "enable", 6) || !strcmp(s, "on") || !strcmp(s, "1")) {
			if (!drv || !drv->fw_loaded)
				return -ENODEV;
			nnp_tun_ensure_default_rss_locked(drv);
			ret = nnp_drv_tun_fakeip_set_enable(drv, true);
			if (ret)
				return ret;
			tun->enabled = true;
			tun->active = true;
			tun->dport_count = nnp_drv_tun_dport_count_bits(drv);
			if (tun->dport_count > 0U) {
				ret = nnp_drv_tun_dport_set_enable(drv, true);
				if (ret)
					return ret;
				tun->dport_armed = true;
			}
		} else if (!strncmp(s, "disable", 7) || !strcmp(s, "off") ||
			   !strcmp(s, "0")) {
			ret = nnp_tun_hw_disable_locked(vpriv, tun);
			if (ret)
				return ret;
		} else if (!strncmp(s, "clear", 5)) {
			if (drv && drv->fw_loaded) {
				ret = nnp_drv_tun_dport_clear_all(drv);
				if (ret)
					return ret;
			}
			if (tun->saved_dport_bm)
				memset(tun->saved_dport_bm, 0,
				       ZTE_NPU_TUN_V2_PORT_BYTES);
			tun->dport_count = 0U;
			tun->dport_armed = false;
		} else if (!strncmp(s, "add ", 4) || !strncmp(s, "del ", 4) ||
			   !strncmp(s, "bypass ", 7)) {
			char *arg;

			if (!strncmp(s, "del ", 4)) {
				allow = false;
				arg = skip_spaces(s + 4);
			} else if (!strncmp(s, "add ", 4)) {
				allow = true;
				arg = skip_spaces(s + 4);
			} else {
				allow = true;
				arg = skip_spaces(s + 7);
			}

			if (!strncmp(arg, "udp ", 4)) {
				is_udp = true;
				arg = skip_spaces(arg + 4);
			} else if (!strncmp(arg, "tcp ", 4)) {
				is_udp = false;
				arg = skip_spaces(arg + 4);
			}
			if (kstrtouint(arg, 0, &port) || port == 0U ||
			    port > 65535U)
				return -EINVAL;
			if (!drv || !drv->fw_loaded)
				return -ENODEV;

			ret = nnp_drv_tun_dport_set_port(
				drv, is_udp, (u16)port, allow, &hw_applied);
			if (ret)
				return ret;
			nnp_tun_bm_set_bit(tun->saved_dport_bm, is_udp,
					   (u16)port, allow);
			tun->dport_count = nnp_drv_tun_dport_count_bits(drv);
			tun->dport_armed = (tun->dport_count > 0U);
			if (allow) {
				nnp_tun_ensure_default_rss_locked(drv);
				(void)nnp_drv_tun_fakeip_set_enable(drv, true);
				tun->enabled = true;
				tun->active = true;
			} else if (!tun->dport_armed) {
				(void)nnp_drv_tun_dport_set_enable(drv, false);
			}
		} else {
			return -EINVAL;
		}
	}
	return 0;
}

long nnp_coord_tun_op_ioctl(struct nnp_kmod_priv *vpriv, void __user *argp)
{
	struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);
	struct zte_npu_tun_op_req *req;
	struct nnp_tun_v2_cfg *old_cfg = NULL;
	long ret = 0;

	if (!tun || !vpriv)
		return -ENODEV;

	req = kzalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;
	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}

	mutex_lock(&vpriv->base.datapath_lock);
	if (req->op == ZTE_NPU_TUN_OP_SET_CMD) {
		u32 clen = min_t(u32, req->cmd_len, ZTE_NPU_TUN_CMD_MAX - 1U);

		req->cmd[clen] = '\0';
		ret = nnp_tun_apply_cmd_locked(vpriv, tun, req->cmd);
		if (!ret) {
			if (!tun->enabled)
				old_cfg = nnp_tun_swap_cfg_locked(tun, NULL);
			nnp_tun_sync_guard_and_evict_locked(vpriv);
		}
	} else if (req->op != ZTE_NPU_TUN_OP_GET) {
		ret = -EINVAL;
	}

	if (!ret) {
		struct nnp_driver *drv = vpriv->v2_drv;

		req->version = NNP_UAPI_VERSION;
		req->enabled = tun->enabled ? 1U : 0U;
		req->active = tun->active ? 1U : 0U;
		req->ppu_armed = (drv && drv->fw_loaded &&
				  tun->dport_armed) ? 1U : 0U;
		req->dev_count = (u8)min_t(u32, tun->dport_count, 255U);
		req->rx_bypass_hits =
			(u64)atomic64_read(&tun->stats.rx_dport_bypasses) +
			(u64)atomic64_read(&tun->stats.rx_cn_acl_bypasses);
		req->rx_route_hits =
			(u64)atomic64_read(&tun->stats.rx_route_hits);
		req->rx_xmit_packets = nnp_rx_sum_fakeip(vpriv) +
			(u64)atomic64_read(&tun->stats.rx_fakeip_sw_hits);
	}
	mutex_unlock(&vpriv->base.datapath_lock);

	if (old_cfg) {
		synchronize_rcu();
		nnp_tun_cfg_destroy(old_cfg);
	}
	if (!ret && copy_to_user(argp, req, sizeof(*req)))
		ret = -EFAULT;
	kfree(req);
	return ret;
}

/* =========================================================================
 * IOCTL 0x0e: TUN_CFG_V2 (Binary 216B UAPI -> HAL + Coord)
 * ========================================================================= */
static struct nnp_tun_v2_cfg *
nnp_tun_build_cfg_from_req(struct zte_npu_tun_v2_req *req, int *out_err)
{
	struct nnp_tun_v2_cfg *ncfg;
	int err;

	*out_err = 0;
	ncfg = kzalloc(sizeof(*ncfg), GFP_KERNEL);
	if (!ncfg) {
		*out_err = -ENOMEM;
		return NULL;
	}

	ncfg->active = true;
	ncfg->flags = req->flags;
	ncfg->route_fib = (req->flags & ZTE_NPU_TUN_V2_F_ROUTE_FIB) != 0U;
	ncfg->dl_direct = (req->flags & ZTE_NPU_TUN_V2_F_DL_DIRECT) != 0U;
	ncfg->ppu_dport = (req->flags & ZTE_NPU_TUN_V2_F_PPU_DPORT) != 0U;
	ncfg->acl_allowlist = (req->flags & ZTE_NPU_TUN_V2_F_ACL_ALLOWLIST) != 0U;
	ncfg->lan_mac_acl = (req->flags & ZTE_NPU_TUN_V2_F_LAN_MAC_ACL) != 0U;
	ncfg->route_fwmark = req->route_fwmark;

	req->tun_name[sizeof(req->tun_name) - 1] = '\0';
	req->lan_name[sizeof(req->lan_name) - 1] = '\0';
	if (nnp_tun_name_whitelisted(req->tun_name))
		strscpy(ncfg->tun_name, req->tun_name, sizeof(ncfg->tun_name));
	if (req->lan_name[0])
		strscpy(ncfg->lan_name, req->lan_name, sizeof(ncfg->lan_name));

	if (req->fakeip4_plen >= 8U && req->fakeip4_plen <= 32U) {
		u32 host_mask = (req->fakeip4_plen == 32U) ?
				~0U : (~0U << (32U - req->fakeip4_plen));

		ncfg->fakeip4_plen = req->fakeip4_plen;
		ncfg->fakeip4_mask = htonl(host_mask);
		ncfg->fakeip4_net = (__be32)req->fakeip4_net &
				    ncfg->fakeip4_mask;
		ncfg->has_fakeip4 = true;
	}
	if (req->fakeip6_plen >= 8U && req->fakeip6_plen <= 128U) {
		ncfg->fakeip6_plen = req->fakeip6_plen;
		if (req->fakeip6_plen <= 64U) {
			ncfg->fakeip6_mask_hi = (req->fakeip6_plen == 64U) ?
				~0ULL : (~0ULL << (64U - req->fakeip6_plen));
			ncfg->fakeip6_mask_lo = 0ULL;
		} else {
			ncfg->fakeip6_mask_hi = ~0ULL;
			ncfg->fakeip6_mask_lo = (req->fakeip6_plen == 128U) ?
				~0ULL : (~0ULL << (128U - req->fakeip6_plen));
		}
		ncfg->fakeip6_hi = req->fakeip6_hi & ncfg->fakeip6_mask_hi;
		ncfg->fakeip6_lo = req->fakeip6_lo & ncfg->fakeip6_mask_lo;
		ncfg->has_fakeip6 = true;
	}

	err = nnp_tun_copy_v4_ranges(req->bypass_v4_ptr, req->bypass_v4_count,
				     &ncfg->bypass_v4, &ncfg->bypass_v4_count);
	if (err)
		goto err_free;
	err = nnp_tun_copy_v6_ranges(req->bypass_v6_ptr, req->bypass_v6_count,
				     &ncfg->bypass_v6, &ncfg->bypass_v6_count);
	if (err)
		goto err_free;
	err = nnp_tun_copy_v4_ranges(req->lan_acl_v4_ptr, req->lan_acl_v4_count,
				     &ncfg->lan_acl_v4, &ncfg->lan_acl_v4_count);
	if (err)
		goto err_free;
	err = nnp_tun_copy_v6_ranges(req->lan_acl_v6_ptr, req->lan_acl_v6_count,
				     &ncfg->lan_acl_v6, &ncfg->lan_acl_v6_count);
	if (err)
		goto err_free;
	err = nnp_tun_copy_lan_macs(req->lan_macs_ptr, req->lan_mac_count,
				    &ncfg->lan_macs, &ncfg->lan_mac_count);
	if (err)
		goto err_free;
	return ncfg;

err_free:
	nnp_tun_cfg_destroy(ncfg);
	*out_err = err;
	return NULL;
}

static void nnp_tun_fill_stats_locked(const struct nnp_kmod_priv *vpriv,
				      const struct nnp_coord_tun_state *tun,
				      struct zte_npu_tun_v2_req *req)
{
	const struct nnp_tun_v2_cfg *cur_cfg;
	const struct nnp_driver *drv = vpriv->v2_drv;

	cur_cfg = rcu_dereference_protected(
		tun->cfg,
		lockdep_is_held(&vpriv->base.datapath_lock));

	if (cur_cfg && cur_cfg->active) {
		strscpy(req->tun_name, cur_cfg->tun_name,
			sizeof(req->tun_name));
		strscpy(req->lan_name, cur_cfg->lan_name,
			sizeof(req->lan_name));
		req->flags = cur_cfg->flags;
		req->route_fwmark = cur_cfg->route_fwmark;
		req->fakeip4_net = (__force u32)cur_cfg->fakeip4_net;
		req->fakeip4_plen = cur_cfg->fakeip4_plen;
		req->fakeip6_plen = cur_cfg->fakeip6_plen;
		req->fakeip6_hi = cur_cfg->fakeip6_hi;
		req->fakeip6_lo = cur_cfg->fakeip6_lo;
		req->bypass_v4_count = cur_cfg->bypass_v4_count;
		req->bypass_v6_count = cur_cfg->bypass_v6_count;
		req->lan_acl_v4_count = cur_cfg->lan_acl_v4_count;
		req->lan_acl_v6_count = cur_cfg->lan_acl_v6_count;
		req->lan_mac_count = cur_cfg->lan_mac_count;
	} else {
		req->tun_name[0] = '\0';
		req->lan_name[0] = '\0';
		req->flags = 0U;
		req->route_fwmark = 0U;
		req->bypass_v4_count = 0U;
		req->bypass_v6_count = 0U;
		req->lan_acl_v4_count = 0U;
		req->lan_acl_v6_count = 0U;
		req->lan_mac_count = 0U;
	}

	/* Report real hardware & driver state ONLY (never fake DL_DIRECT_READY) */
	req->status_flags = 0U;
	if (tun->active) {
		req->status_flags |= ZTE_NPU_TUN_V2_S_ACTIVE;
		if (drv && drv->fw_loaded &&
		    (drv->manifest.hdr.supported_feature_mask &
		     NNP_FEAT_TUN_FAKEIP) != 0U)
			req->status_flags |= ZTE_NPU_TUN_V2_S_PPU_TUN_ARMED;
	}
	if (tun->dport_armed)
		req->status_flags |= ZTE_NPU_TUN_V2_S_PPU_DPORT_ARMED;
	if (vpriv->base.is_zx279132)
		req->status_flags |= ZTE_NPU_TUN_V2_S_IS_ZX279132;

	req->direct_ht_entries = READ_ONCE(tun->direct_entries);
	req->rx_fakeip_hits = nnp_rx_sum_fakeip(vpriv) +
			      (u64)atomic64_read(&tun->stats.rx_fakeip_sw_hits);
	req->rx_route_hits = (u64)atomic64_read(&tun->stats.rx_route_hits);
	req->rx_dport_bypasses =
		(u64)atomic64_read(&tun->stats.rx_dport_bypasses);
	req->rx_cn_acl_bypasses =
		(u64)atomic64_read(&tun->stats.rx_cn_acl_bypasses);
	req->rx_direct_ht_hits =
		(u64)atomic64_read(&tun->stats.rx_direct_ht_hits);
	req->tx_dl_direct_pkts =
		(u64)atomic64_read(&tun->stats.tx_dl_direct_pkts);
	req->tx_dl_sqm_punts =
		(u64)atomic64_read(&tun->stats.tx_dl_sqm_punts);
}

long nnp_coord_tun_cfg_v2_ioctl(struct nnp_kmod_priv *vpriv, void __user *argp)
{
	struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);
	struct zte_npu_tun_v2_req *req;
	struct nnp_tun_v2_cfg *old_cfg = NULL;
	int ret = 0;

	if (!tun || !vpriv || !vpriv->v2_drv)
		return -ENODEV;

	req = kmalloc(sizeof(*req), GFP_KERNEL);
	if (!req)
		return -ENOMEM;
	if (copy_from_user(req, argp, sizeof(*req))) {
		kfree(req);
		return -EFAULT;
	}

	switch (req->op) {
	case ZTE_NPU_TUN_V2_OP_APPLY_FULL:
	case ZTE_NPU_TUN_V2_OP_UPDATE_PORTS: {
		u32 *bm = NULL;
		struct nnp_tun_v2_cfg *ncfg = NULL;
		bool en = (req->flags & ZTE_NPU_TUN_V2_F_ENABLED) != 0U ||
			  req->op == ZTE_NPU_TUN_V2_OP_UPDATE_PORTS;

		if (req->port_bitmap_ptr &&
		    req->port_bitmap_bytes >= ZTE_NPU_TUN_V2_PORT_BYTES) {
			bm = kvzalloc(ZTE_NPU_TUN_V2_PORT_BYTES, GFP_KERNEL);
			if (!bm) {
				kfree(req);
				return -ENOMEM;
			}
			if (copy_from_user(bm,
					   u64_to_user_ptr(req->port_bitmap_ptr),
					   ZTE_NPU_TUN_V2_PORT_BYTES)) {
				kvfree(bm);
				kfree(req);
				return -EFAULT;
			}
		}

		if (req->op == ZTE_NPU_TUN_V2_OP_APPLY_FULL && en) {
			ncfg = nnp_tun_build_cfg_from_req(req, &ret);
			if (ret) {
				kvfree(bm);
				kfree(req);
				return ret;
			}
		}

		mutex_lock(&vpriv->base.datapath_lock);
		if (!en) {
			ret = nnp_tun_hw_disable_locked(vpriv, tun);
			old_cfg = nnp_tun_swap_cfg_locked(tun, NULL);
		} else {
			struct nnp_driver *drv = vpriv->v2_drv;

			tun->enabled = true;
			tun->active = drv->fw_loaded;
			if (drv->fw_loaded) {
				nnp_tun_ensure_default_rss_locked(drv);
				if (req->op == ZTE_NPU_TUN_V2_OP_APPLY_FULL &&
				    ncfg)
					nnp_tun_sync_prefix_hw_locked(drv,
								      ncfg);
				if (bm) {
					u32 active_bits = 0U;

					ret = nnp_drv_tun_dport_apply_bitmap(
						drv, bm, &active_bits);
					if (!ret) {
						if (tun->saved_dport_bm)
							memcpy(tun->saved_dport_bm,
							       bm,
							       ZTE_NPU_TUN_V2_PORT_BYTES);
						tun->dport_count = active_bits;
						tun->dport_armed =
							(active_bits > 0U);
						(void)nnp_drv_tun_fakeip_set_enable(
							drv, true);
					}
				} else {
					ret = nnp_drv_tun_dport_clear_all(drv);
					if (!ret) {
						if (tun->saved_dport_bm)
							memset(tun->saved_dport_bm,
							       0,
							       ZTE_NPU_TUN_V2_PORT_BYTES);
						tun->dport_count = 0U;
						tun->dport_armed = false;
						(void)nnp_drv_tun_fakeip_set_enable(
							drv, true);
					}
				}
			}
			if (!ret && req->op == ZTE_NPU_TUN_V2_OP_APPLY_FULL) {
				old_cfg = nnp_tun_swap_cfg_locked(
					tun, tun->active ? ncfg : NULL);
				if (tun->active)
					ncfg = NULL;
			}
		}
		if (!ret)
			nnp_tun_sync_guard_and_evict_locked(vpriv);
		nnp_tun_fill_stats_locked(vpriv, tun, req);
		mutex_unlock(&vpriv->base.datapath_lock);

		nnp_tun_cfg_destroy(ncfg);
		kvfree(bm);
		break;
	}
	case ZTE_NPU_TUN_V2_OP_DIRECT_BATCH: {
		struct zte_npu_direct_ip_item *items = NULL;
		u32 cnt = min_t(u32, req->direct_batch_count, 512U);
		u32 idx;

		if (cnt > 0U) {
			if (!req->direct_batch_ptr) {
				kfree(req);
				return -EINVAL;
			}
			items = kvmalloc_array(cnt, sizeof(*items), GFP_KERNEL);
			if (!items) {
				kfree(req);
				return -ENOMEM;
			}
			if (copy_from_user(items,
					   u64_to_user_ptr(req->direct_batch_ptr),
					   (size_t)cnt * sizeof(*items))) {
				kvfree(items);
				kfree(req);
				return -EFAULT;
			}
		}
		for (idx = 0U; idx < cnt; ++idx)
			nnp_tun_direct_apply_item(tun, &items[idx]);
		kvfree(items);

		mutex_lock(&vpriv->base.datapath_lock);
		nnp_tun_fill_stats_locked(vpriv, tun, req);
		mutex_unlock(&vpriv->base.datapath_lock);
		break;
	}
	case ZTE_NPU_TUN_V2_OP_DIRECT_FLUSH:
		nnp_tun_direct_flush(tun);
		mutex_lock(&vpriv->base.datapath_lock);
		nnp_tun_fill_stats_locked(vpriv, tun, req);
		mutex_unlock(&vpriv->base.datapath_lock);
		break;
	case ZTE_NPU_TUN_V2_OP_DISABLE:
		mutex_lock(&vpriv->base.datapath_lock);
		ret = nnp_tun_hw_disable_locked(vpriv, tun);
		old_cfg = nnp_tun_swap_cfg_locked(tun, NULL);
		nnp_tun_sync_guard_and_evict_locked(vpriv);
		nnp_tun_fill_stats_locked(vpriv, tun, req);
		mutex_unlock(&vpriv->base.datapath_lock);
		nnp_tun_direct_flush(tun);
		break;
	case ZTE_NPU_TUN_V2_OP_GET_STATS:
		mutex_lock(&vpriv->base.datapath_lock);
		nnp_tun_fill_stats_locked(vpriv, tun, req);
		mutex_unlock(&vpriv->base.datapath_lock);
		break;
	default:
		kfree(req);
		return -EINVAL;
	}

	if (old_cfg) {
		synchronize_rcu();
		nnp_tun_cfg_destroy(old_cfg);
	}
	if (copy_to_user(argp, req, sizeof(*req)))
		ret = -EFAULT;
	kfree(req);
	return ret;
}

/* =========================================================================
 * Lockless RCU Admission Queries & RX Classification Hook
 * ========================================================================= */
bool nnp_coord_tun_is_fakeip_v4(const struct nnp_kmod_priv *vpriv, __be32 ip)
{
	const struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);
	const struct nnp_tun_v2_cfg *cfg;
	bool hit = false;

	if (!tun)
		return false;
	rcu_read_lock();
	cfg = rcu_dereference(tun->cfg);
	if (cfg && cfg->active && cfg->has_fakeip4 &&
	    (ip & cfg->fakeip4_mask) == cfg->fakeip4_net)
		hit = true;
	rcu_read_unlock();
	return hit;
}

bool nnp_coord_tun_is_fakeip_v6(const struct nnp_kmod_priv *vpriv,
				const struct in6_addr *ip)
{
	const struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);
	const struct nnp_tun_v2_cfg *cfg;
	bool hit = false;

	if (!tun || !ip)
		return false;
	rcu_read_lock();
	cfg = rcu_dereference(tun->cfg);
	if (cfg && cfg->active && cfg->has_fakeip6) {
		u64 hi = get_unaligned_be64(&ip->s6_addr[0]);
		u64 lo = get_unaligned_be64(&ip->s6_addr[8]);

		if ((hi & cfg->fakeip6_mask_hi) == cfg->fakeip6_hi &&
		    (lo & cfg->fakeip6_mask_lo) == cfg->fakeip6_lo)
			hit = true;
	}
	rcu_read_unlock();
	return hit;
}

static bool nnp_tun_lan_acl_blocks_v4(const struct nnp_tun_v2_cfg *cfg,
				      const u8 *smac, u32 sip_h)
{
	bool has_acl = (cfg->lan_acl_v4_count > 0U) ||
		       (cfg->lan_mac_acl && cfg->lan_mac_count > 0U);
	bool matched;

	if (!has_acl)
		return false;
	matched = nnp_tun_match_v4_ranges(cfg->lan_acl_v4,
					  cfg->lan_acl_v4_count, sip_h) ||
		  (cfg->lan_mac_acl &&
		   nnp_tun_match_lan_mac(cfg->lan_macs, cfg->lan_mac_count,
					 smac));
	return cfg->acl_allowlist ? !matched : matched;
}

static bool nnp_tun_lan_acl_blocks_v6(const struct nnp_tun_v2_cfg *cfg,
				      const u8 *smac, u64 shi_h, u64 slo_h)
{
	bool has_acl = (cfg->lan_acl_v6_count > 0U) ||
		       (cfg->lan_mac_acl && cfg->lan_mac_count > 0U);
	bool matched;

	if (!has_acl)
		return false;
	matched = nnp_tun_match_v6_ranges(cfg->lan_acl_v6,
					  cfg->lan_acl_v6_count, shi_h, slo_h) ||
		  (cfg->lan_mac_acl &&
		   nnp_tun_match_lan_mac(cfg->lan_macs, cfg->lan_mac_count,
					 smac));
	return cfg->acl_allowlist ? !matched : matched;
}

bool nnp_coord_tun_rx_hook(struct nnp_kmod_priv *vpriv, struct sk_buff *skb,
			   bool hw_fakeip_hit, u32 m3)
{
	struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);
	const struct nnp_tun_v2_cfg *cfg;
	const u8 *data, *smac;
	u32 len, l3_off = ETH_HLEN, l4_off = 0U;
	__be16 proto;
	u8 l4_proto = 0U;
	bool is_fakeip = hw_fakeip_hit;
	bool is_frag = false;
	bool consumed = false;

	(void)m3;
	if (likely(!tun || !rcu_access_pointer(tun->cfg)))
		return false;

	len = skb->len;
	if (unlikely(len < ETH_HLEN + sizeof(struct iphdr)))
		return false;
	data = skb->data;
	smac = data + ETH_ALEN;
	proto = get_unaligned((const __be16 *)(data + 12));
	if (proto == htons(ETH_P_8021Q) &&
	    len >= ETH_HLEN + VLAN_HLEN + sizeof(struct iphdr)) {
		proto = get_unaligned((const __be16 *)(data + 16));
		l3_off = ETH_HLEN + VLAN_HLEN;
	}
	if (proto != htons(ETH_P_IP) && proto != htons(ETH_P_IPV6))
		return false;

	rcu_read_lock();
	cfg = rcu_dereference(tun->cfg);
	if (unlikely(!cfg || !cfg->active))
		goto out_rcu;

	if (proto == htons(ETH_P_IP)) {
		const struct iphdr *iph = (const struct iphdr *)(data + l3_off);
		u32 ihl;

		if (len < l3_off + sizeof(*iph) || iph->version != 4U)
			goto out_rcu;
		ihl = (u32)iph->ihl * 4U;
		if (ihl < sizeof(*iph) || len < l3_off + ihl)
			goto out_rcu;
		l4_off = l3_off + ihl;
		l4_proto = iph->protocol;
		is_frag = (iph->frag_off & htons(IP_MF | IP_OFFSET)) != 0;

		if (!is_fakeip && cfg->has_fakeip4 &&
		    (iph->daddr & cfg->fakeip4_mask) == cfg->fakeip4_net)
			is_fakeip = true;

		if (!is_fakeip) {
			u8 addr16[16] = {};

			memcpy(addr16, &iph->daddr, 4U);
			if (nnp_tun_direct_lookup_rcu(tun, AF_INET, addr16)) {
				atomic64_inc(&tun->stats.rx_direct_ht_hits);
				goto out_rcu;
			}
			if (nnp_tun_match_v4_ranges(cfg->bypass_v4,
						    cfg->bypass_v4_count,
						    ntohl(iph->daddr)))
				atomic64_inc(&tun->stats.rx_cn_acl_bypasses);
			goto out_rcu;
		}

		if (nnp_tun_lan_acl_blocks_v4(cfg, smac, ntohl(iph->saddr))) {
			atomic64_inc(&tun->stats.rx_cn_acl_bypasses);
			goto out_rcu;
		}
	} else {
		const struct ipv6hdr *ip6 =
			(const struct ipv6hdr *)(data + l3_off);
		u64 dhi, dlo, shi, slo;

		if (len < l3_off + sizeof(*ip6) || ip6->version != 6U)
			goto out_rcu;
		l4_off = l3_off + sizeof(*ip6);
		l4_proto = ip6->nexthdr;
		dhi = get_unaligned_be64(&ip6->daddr.s6_addr[0]);
		dlo = get_unaligned_be64(&ip6->daddr.s6_addr[8]);
		shi = get_unaligned_be64(&ip6->saddr.s6_addr[0]);
		slo = get_unaligned_be64(&ip6->saddr.s6_addr[8]);

		if (!is_fakeip && cfg->has_fakeip6 &&
		    (dhi & cfg->fakeip6_mask_hi) == cfg->fakeip6_hi &&
		    (dlo & cfg->fakeip6_mask_lo) == cfg->fakeip6_lo)
			is_fakeip = true;

		if (!is_fakeip) {
			if (nnp_tun_direct_lookup_rcu(tun, AF_INET6,
						      ip6->daddr.s6_addr)) {
				atomic64_inc(&tun->stats.rx_direct_ht_hits);
				goto out_rcu;
			}
			if (nnp_tun_match_v6_ranges(cfg->bypass_v6,
						    cfg->bypass_v6_count,
						    dhi, dlo))
				atomic64_inc(&tun->stats.rx_cn_acl_bypasses);
			goto out_rcu;
		}

		if (nnp_tun_lan_acl_blocks_v6(cfg, smac, shi, slo)) {
			atomic64_inc(&tun->stats.rx_cn_acl_bypasses);
			goto out_rcu;
		}
	}

	/* Software SDT 16 dport check for non-HW-classified FakeIP packets */
	if (!hw_fakeip_hit && cfg->ppu_dport && !is_frag &&
	    (l4_proto == IPPROTO_TCP || l4_proto == IPPROTO_UDP) &&
	    len >= l4_off + 4U) {
		u16 dport = ntohs(get_unaligned((const __be16 *)(data + l4_off + 2U)));

		if (nnp_coord_tun_dport_is_bypassed(vpriv,
						    l4_proto == IPPROTO_UDP,
						    dport)) {
			atomic64_inc(&tun->stats.rx_dport_bypasses);
			goto out_rcu;
		}
	}

	if (!hw_fakeip_hit)
		atomic64_inc(&tun->stats.rx_fakeip_sw_hits);

	if (cfg->route_fwmark != 0U) {
		skb->mark = cfg->route_fwmark;
		atomic64_inc(&tun->stats.rx_route_hits);
	} else if (cfg->tun_name[0]) {
		struct net_device *tdev =
			dev_get_by_name_rcu(&init_net, cfg->tun_name);

		if (tdev && (tdev->flags & IFF_UP) &&
		    (tdev->flags & IFF_NOARP)) {
			skb_pull(skb, l3_off);
			skb_reset_mac_header(skb);
			skb_reset_network_header(skb);
			skb->protocol = proto;
			skb->dev = tdev;
			atomic64_inc(&tun->stats.rx_route_hits);
			(void)dev_queue_xmit(skb);
			consumed = true;
		}
	}

out_rcu:
	rcu_read_unlock();
	return consumed;
}

#define NNP_TUN_XDP_META_CSUM_MAGIC	0x5a585456U
#define NNP_TUN_XDP_HEADROOM		SKB_DATA_ALIGN(sizeof(struct xdp_frame) + sizeof(u32))

bool nnp_coord_tun_xdp_active(const struct nnp_kmod_priv *vpriv)
{
	const struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);

	return tun && READ_ONCE(tun->active) && rcu_access_pointer(tun->cfg);
}

u16 nnp_coord_tun_rx_xdp_batch(struct nnp_kmod_priv *vpriv,
			       struct page_frag_cache *nc,
			       const struct nnp_tun_rx_batch_item *items,
			       u16 count, u8 *consumed_mask)
{
	struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);
	struct xdp_frame *frames[NNP_TUN_XDP_BATCH_MAX];
	u8 frame_idx[NNP_TUN_XDP_BATCH_MAX];
	const struct nnp_tun_v2_cfg *cfg;
	struct net_device *tdev;
	u16 i, n_xdp = 0U, csum_cnt = 0U, xmit_ok = 0U;
	int nxmit;

	if (unlikely(!tun || !nc || !items || !consumed_mask || !count))
		return 0U;
	if (count > NNP_TUN_XDP_BATCH_MAX)
		count = NNP_TUN_XDP_BATCH_MAX;

	rcu_read_lock();
	cfg = rcu_dereference(tun->cfg);
	if (unlikely(!cfg || !cfg->active || !cfg->tun_name[0]))
		goto out_rcu;

	tdev = dev_get_by_name_rcu(&init_net, cfg->tun_name);
	if (unlikely(!tdev || (tdev->flags & (IFF_UP | IFF_NOARP)) !=
			      (IFF_UP | IFF_NOARP) ||
		     !tdev->netdev_ops || !tdev->netdev_ops->ndo_xdp_xmit))
		goto out_rcu;

	for (i = 0U; i < count; ++i) {
		const u8 *data = items[i].data;
		u16 len = items[i].len;
		u8 l2_extra = items[i].l2_extra_off;
		u16 l2_hdr_len;
		const u8 *smac;
		__be16 proto;
		u16 l3_off, l3_len, l4_off;
		u8 l4_proto;
		u32 frame_sz;
		void *frag;
		struct xdp_frame *xdpf;
		u8 *dst;

		if (unlikely(!data || l2_extra == 0xffU))
			continue;
		l2_hdr_len = ETH_HLEN + (u16)l2_extra;
		if (unlikely(len < l2_hdr_len + sizeof(struct iphdr)))
			continue;
		smac = data + ETH_ALEN;
		l3_off = l2_hdr_len;
		proto = get_unaligned((const __be16 *)(data + l2_hdr_len - 2U));
		if (proto == htons(ETH_P_8021Q) &&
		    len >= l2_hdr_len + VLAN_HLEN + sizeof(struct iphdr)) {
			proto = get_unaligned((const __be16 *)(data + l2_hdr_len +
							       VLAN_HLEN - 2U));
			l3_off = l2_hdr_len + VLAN_HLEN;
		}
		if (proto == htons(ETH_P_IP)) {
			const struct iphdr *iph =
				(const struct iphdr *)(data + l3_off);
			u32 ihl;

			if (len < l3_off + sizeof(*iph) || iph->version != 4U ||
			    iph->ttl <= 1U)
				continue;
			ihl = (u32)iph->ihl * 4U;
			if (ihl < sizeof(*iph) || len < l3_off + ihl)
				continue;
			if (iph->frag_off & htons(IP_MF | IP_OFFSET))
				continue;
			if (!cfg->has_fakeip4 ||
			    (iph->daddr & cfg->fakeip4_mask) != cfg->fakeip4_net)
				continue;
			if (nnp_tun_lan_acl_blocks_v4(cfg, smac,
						      ntohl(iph->saddr))) {
				atomic64_inc(&tun->stats.rx_cn_acl_bypasses);
				continue;
			}
			l4_off = l3_off + (u16)ihl;
			l4_proto = iph->protocol;
		} else if (proto == htons(ETH_P_IPV6)) {
			const struct ipv6hdr *ip6 =
				(const struct ipv6hdr *)(data + l3_off);
			u64 dhi, dlo, shi, slo;

			if (len < l3_off + sizeof(*ip6) || ip6->version != 6U ||
			    ip6->hop_limit <= 1U)
				continue;
			dhi = get_unaligned_be64(&ip6->daddr.s6_addr[0]);
			dlo = get_unaligned_be64(&ip6->daddr.s6_addr[8]);
			if (!cfg->has_fakeip6 ||
			    (dhi & cfg->fakeip6_mask_hi) != cfg->fakeip6_hi ||
			    (dlo & cfg->fakeip6_mask_lo) != cfg->fakeip6_lo)
				continue;
			shi = get_unaligned_be64(&ip6->saddr.s6_addr[0]);
			slo = get_unaligned_be64(&ip6->saddr.s6_addr[8]);
			if (nnp_tun_lan_acl_blocks_v6(cfg, smac, shi, slo)) {
				atomic64_inc(&tun->stats.rx_cn_acl_bypasses);
				continue;
			}
			l4_off = l3_off + sizeof(*ip6);
			l4_proto = ip6->nexthdr;
		} else {
			continue;
		}

		/* Leave TCP SYN/FIN/RST, DNS(53), and non-TCP/UDP to skb path */
		if (l4_proto == IPPROTO_TCP) {
			u8 tcp_flags;

			if (len < l4_off + sizeof(struct tcphdr))
				continue;
			tcp_flags = data[l4_off + 13U];
			if (tcp_flags & 0x07U)
				continue;
		} else if (l4_proto == IPPROTO_UDP) {
			u16 dport;

			if (len < l4_off + sizeof(struct udphdr))
				continue;
			dport = ntohs(get_unaligned(
				(const __be16 *)(data + l4_off + 2U)));
			if (dport == 53U)
				continue;
		} else {
			continue;
		}

		if (cfg->ppu_dport) {
			u16 dport = ntohs(get_unaligned(
				(const __be16 *)(data + l4_off + 2U)));

			if (nnp_coord_tun_dport_is_bypassed(
				    vpriv, l4_proto == IPPROTO_UDP, dport)) {
				atomic64_inc(&tun->stats.rx_dport_bypasses);
				continue;
			}
		}

		l3_len = len - l3_off;
		frame_sz = SKB_DATA_ALIGN(NNP_TUN_XDP_HEADROOM + l3_len) +
			   SKB_DATA_ALIGN(sizeof(struct skb_shared_info));
		frag = page_frag_alloc(nc, frame_sz, GFP_ATOMIC);
		if (unlikely(!frag))
			continue;

		xdpf = (struct xdp_frame *)frag;
		dst = (u8 *)frag + NNP_TUN_XDP_HEADROOM;
		memcpy(dst, data + l3_off, l3_len);

		xdpf->data = dst;
		xdpf->len = l3_len;
		xdpf->headroom = (u16)(NNP_TUN_XDP_HEADROOM -
				       sizeof(struct xdp_frame));
		if (items[i].hw_csum_ok) {
			put_unaligned(NNP_TUN_XDP_META_CSUM_MAGIC,
				      (u32 *)(dst - sizeof(u32)));
			xdpf->metasize = sizeof(u32);
			csum_cnt++;
		} else {
			xdpf->metasize = 0U;
		}
		xdpf->frame_sz = frame_sz;
		xdpf->flags = 0U;
		xdpf->mem_type = MEM_TYPE_PAGE_SHARED;
		xdpf->dev_rx = NULL;

		frames[n_xdp] = xdpf;
		frame_idx[n_xdp] = (u8)i;
		n_xdp++;
	}

	if (!n_xdp)
		goto out_rcu;

	nxmit = tdev->netdev_ops->ndo_xdp_xmit(tdev, n_xdp, frames,
					       XDP_XMIT_FLUSH);
	if (nxmit > 0) {
		u16 sent = (u16)min_t(int, nxmit, n_xdp);

		for (i = 0U; i < n_xdp; ++i)
			consumed_mask[frame_idx[i]] = 1U;
		for (i = sent; i < n_xdp; ++i)
			xdp_return_frame(frames[i]);
		atomic64_add(sent, &tun->stats.rx_route_hits);
		atomic64_add(sent, &tun->stats.rx_xdp_xmits);
		if (csum_cnt)
			atomic64_add(min(csum_cnt, sent),
				     &tun->stats.rx_xdp_csum_valid);
		if (sent < n_xdp)
			atomic64_add(n_xdp - sent, &tun->stats.rx_xdp_drops);
		xmit_ok = sent;
	} else {
		for (i = 0U; i < n_xdp; ++i)
			xdp_return_frame(frames[i]);
		atomic64_add(n_xdp, &tun->stats.rx_xdp_drops);
	}

out_rcu:
	rcu_read_unlock();
	return xmit_ok;
}

void nnp_coord_tun_debugfs_show(struct seq_file *m,
				const struct nnp_kmod_priv *vpriv)
{
	const struct nnp_coord_tun_state *tun = nnp_coord_get_tun(vpriv);
	const struct nnp_tun_v2_cfg *cfg;

	if (!tun)
		return;
	rcu_read_lock();
	cfg = rcu_dereference(tun->cfg);
	seq_printf(m,
		   "tun_v2: active=%u tun=%s fwmark=0x%x dport_armed=%u dport_bits=%u direct_ht=%u bypass_v4=%u bypass_v6=%u lan_acl=%u/%u/%u fakeip_hits=%llu route_hits=%llu xdp_xmits=%llu xdp_drops=%llu xdp_csum=%llu dport_byp=%llu acl_byp=%llu direct_hits=%llu\n",
		   (cfg && cfg->active) ? 1U : 0U,
		   (cfg && cfg->tun_name[0]) ? cfg->tun_name : "-",
		   cfg ? cfg->route_fwmark : 0U,
		   READ_ONCE(tun->dport_armed) ? 1U : 0U,
		   READ_ONCE(tun->dport_count),
		   READ_ONCE(tun->direct_entries),
		   cfg ? cfg->bypass_v4_count : 0U,
		   cfg ? cfg->bypass_v6_count : 0U,
		   cfg ? cfg->lan_acl_v4_count : 0U,
		   cfg ? cfg->lan_acl_v6_count : 0U,
		   cfg ? cfg->lan_mac_count : 0U,
		   (unsigned long long)(nnp_rx_sum_fakeip(vpriv) +
			(u64)atomic64_read(&tun->stats.rx_fakeip_sw_hits)),
		   (unsigned long long)atomic64_read(&tun->stats.rx_route_hits),
		   (unsigned long long)atomic64_read(&tun->stats.rx_xdp_xmits),
		   (unsigned long long)atomic64_read(&tun->stats.rx_xdp_drops),
		   (unsigned long long)atomic64_read(&tun->stats.rx_xdp_csum_valid),
		   (unsigned long long)atomic64_read(&tun->stats.rx_dport_bypasses),
		   (unsigned long long)atomic64_read(&tun->stats.rx_cn_acl_bypasses),
		   (unsigned long long)atomic64_read(&tun->stats.rx_direct_ht_hits));
	rcu_read_unlock();
}
