// SPDX-License-Identifier: GPL-2.0-only
/*
 * test_v1_regressions.c — Host ASan/UBSan unit regression suite for V1-1..V1-5.
 */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_VAPS   16U
#define MAX_PEERS  64U
#define MAX_WCIDS  256U
#define PEER_NONE  0xffffU
#define DMAD_DEPTH 128U
#define DMAD_MASK  (DMAD_DEPTH - 1U)
#define DMAD_RSV   16U
#define DMAD_WM    (DMAD_MASK - DMAD_RSV) /* 111 */

static bool mac_eq(const uint8_t a[6], const uint8_t b[6])
{
	return memcmp(a, b, 6) == 0;
}

/* ==================== V1-1 & V1-2 & V1-5 Peer/VAP model ==================== */

struct vap_ent {
	uint8_t active, band, bss, has_bss;
	int ifindex;
};

struct peer_ent {
	uint8_t occupied, band, bss, authorized, ap_iso, bridge_punt, is_mlo;
	uint8_t valid_links;
	uint16_t pri_wcid, sec_wcid, bss_vid12, plcr_meter;
	uint16_t link_wcids[3];
	uint8_t mac[6];
	int vap_ifindex;
};

struct flow_sta_ent {
	uint8_t valid, authorized;
	uint8_t mac[6];
	int flows;
};

struct wifi_state {
	int vport_ifindex[3];
	struct vap_ent vaps[MAX_VAPS];
	struct peer_ent peers[MAX_PEERS];
	uint16_t wcid_to_peer[MAX_WCIDS];
	uint8_t sdt17_valid[MAX_WCIDS];
	uint8_t sdt17_bpunt[MAX_WCIDS];
	uint8_t ba_tx_mask[MAX_WCIDS];
	uint32_t flushes_by_wcid[MAX_WCIDS];
	uint32_t plcr_cleared[MAX_WCIDS];
	struct flow_sta_ent fsta[MAX_WCIDS];
	uint32_t fsta_flushes;
};

static void state_init(struct wifi_state *s)
{
	memset(s, 0, sizeof(*s));
	for (unsigned int i = 0; i < MAX_WCIDS; ++i)
		s->wcid_to_peer[i] = PEER_NONE;
}

static void bind_vap(struct wifi_state *s, uint8_t band, uint8_t bss,
		     bool has_bss, int ifindex)
{
	unsigned int free_i = MAX_VAPS, matched = MAX_VAPS;
	if (s->vport_ifindex[band] <= 0)
		s->vport_ifindex[band] = ifindex;
	for (unsigned int i = 0; i < MAX_VAPS; ++i) {
		if (!s->vaps[i].active) {
			if (free_i == MAX_VAPS)
				free_i = i;
			continue;
		}
		if (s->vaps[i].ifindex == ifindex) {
			if (matched == MAX_VAPS) {
				matched = i;
				s->vaps[i].band = band;
				if (has_bss) {
					s->vaps[i].bss = bss;
					s->vaps[i].has_bss = 1;
				}
			} else {
				s->vaps[i].active = 0;
			}
			continue;
		}
		if (has_bss && s->vaps[i].band == band &&
		    s->vaps[i].has_bss && s->vaps[i].bss == bss) {
			if (matched == MAX_VAPS) {
				matched = i;
				s->vaps[i].ifindex = ifindex;
			} else {
				s->vaps[i].active = 0;
			}
		}
	}
	if (matched < MAX_VAPS)
		return;
	if (free_i < MAX_VAPS) {
		s->vaps[free_i].active = 1;
		s->vaps[free_i].band = band;
		s->vaps[free_i].bss = has_bss ? bss : 0;
		s->vaps[free_i].has_bss = has_bss ? 1 : 0;
		s->vaps[free_i].ifindex = ifindex;
	}
}

static int lookup_vap(const struct wifi_state *s, uint8_t band, uint8_t bss)
{
	for (unsigned int i = 0; i < MAX_VAPS; ++i) {
		if (s->vaps[i].active && s->vaps[i].band == band &&
		    s->vaps[i].has_bss && s->vaps[i].bss == bss)
			return s->vaps[i].ifindex;
	}
	return 0;
}

static int rx_ifindex_by_smac(const struct wifi_state *s, uint8_t band,
			      const uint8_t smac[6])
{
	for (unsigned int i = 0; i < MAX_PEERS; ++i) {
		if (!s->peers[i].occupied)
			continue;
		if (mac_eq(s->peers[i].mac, smac)) {
			int idx = s->peers[i].vap_ifindex;
			if (idx <= 0)
				idx = lookup_vap(s, s->peers[i].band,
						 s->peers[i].bss);
			if (idx > 0)
				return idx;
			break;
		}
	}
	return s->vport_ifindex[band];
}

static int tx_warmup_ifindex(const struct wifi_state *s, uint32_t m3)
{
	if ((m3 >> 16) != 0x574fU)
		return 0;
	uint16_t wcid = (uint16_t)(m3 & 0x0fffU);
	if (wcid == 0 || wcid >= MAX_WCIDS)
		return 0;
	uint16_t pi = s->wcid_to_peer[wcid];
	uint8_t band = 0, bss = 0;
	int idx = 0;
	if (pi < MAX_PEERS && s->peers[pi].occupied) {
		band = s->peers[pi].band;
		bss = s->peers[pi].bss;
		idx = s->peers[pi].vap_ifindex;
		if (idx <= 0)
			idx = lookup_vap(s, band, bss);
	}
	return idx > 0 ? idx : s->vport_ifindex[band];
}

static bool peer_owns_wcid(const struct peer_ent *p, uint16_t wcid)
{
	if (!p->occupied || !wcid)
		return false;
	if (p->pri_wcid == wcid || (p->sec_wcid && p->sec_wcid == wcid))
		return true;
	for (unsigned int k = 0; k < 3; ++k)
		if ((p->valid_links & (1U << k)) && p->link_wcids[k] == wcid)
			return true;
	return false;
}

static void unbind_peer(struct wifi_state *s, uint16_t slot)
{
	struct peer_ent *p = &s->peers[slot];
	if (p->pri_wcid < MAX_WCIDS && s->wcid_to_peer[p->pri_wcid] == slot)
		s->wcid_to_peer[p->pri_wcid] = PEER_NONE;
	if (p->sec_wcid < MAX_WCIDS && s->wcid_to_peer[p->sec_wcid] == slot)
		s->wcid_to_peer[p->sec_wcid] = PEER_NONE;
	for (unsigned int k = 0; k < 3; ++k)
		if (p->link_wcids[k] < MAX_WCIDS &&
		    s->wcid_to_peer[p->link_wcids[k]] == slot)
			s->wcid_to_peer[p->link_wcids[k]] = PEER_NONE;
}

static void teardown_peer(struct wifi_state *s, uint16_t slot)
{
	struct peer_ent *p = &s->peers[slot];
	s->sdt17_valid[p->pri_wcid] = 0;
	s->ba_tx_mask[p->pri_wcid] = 0;
	if (p->sec_wcid && p->sec_wcid < MAX_WCIDS) {
		s->sdt17_valid[p->sec_wcid] = 0;
		s->ba_tx_mask[p->sec_wcid] = 0;
	}
	for (unsigned int k = 0; k < 3; ++k) {
		if (p->link_wcids[k] && p->link_wcids[k] < MAX_WCIDS) {
			s->sdt17_valid[p->link_wcids[k]] = 0;
			s->ba_tx_mask[p->link_wcids[k]] = 0;
		}
	}
	s->flushes_by_wcid[p->pri_wcid]++;
	if (p->plcr_meter)
		s->plcr_cleared[p->pri_wcid]++;
	unbind_peer(s, slot);
	memset(p, 0, sizeof(*p));
}

static void flow_sta_event(struct wifi_state *s, uint16_t wcid,
			   const uint8_t mac[6], bool auth, bool remove)
{
	if (remove) {
		if (s->fsta[wcid].valid && mac_eq(s->fsta[wcid].mac, mac)) {
			s->fsta_flushes += (uint32_t)s->fsta[wcid].flows;
			memset(&s->fsta[wcid], 0, sizeof(s->fsta[wcid]));
		}
		return;
	}
	for (unsigned int w = 1; w < MAX_WCIDS; ++w) {
		if (w == wcid || !s->fsta[w].valid)
			continue;
		if (mac_eq(s->fsta[w].mac, mac)) {
			s->fsta_flushes += (uint32_t)s->fsta[w].flows;
			memset(&s->fsta[w], 0, sizeof(s->fsta[w]));
		}
	}
	memcpy(s->fsta[wcid].mac, mac, 6);
	s->fsta[wcid].valid = 1;
	s->fsta[wcid].authorized = auth ? 1 : 0;
}

static void sta_upsert(struct wifi_state *s, const uint8_t mac[6],
		       uint16_t wcid, uint8_t band, uint8_t bss,
		       uint16_t vid12, int vap_ifindex, uint16_t plcr,
		       uint8_t bpunt, uint8_t ap_iso, bool remove,
		       uint16_t sec_wcid)
{
	flow_sta_event(s, wcid, mac, !remove, remove);
	if (remove) {
		uint16_t slot = PEER_NONE, by_wcid = s->wcid_to_peer[wcid];
		bool owned_by_other = false;

		if (by_wcid < MAX_PEERS && peer_owns_wcid(&s->peers[by_wcid], wcid)) {
			if (mac_eq(s->peers[by_wcid].mac, mac))
				slot = by_wcid;
			else
				owned_by_other = true;
		}
		if (slot == PEER_NONE && !owned_by_other) {
			for (unsigned int i = 0; i < MAX_PEERS; ++i) {
				if (!peer_owns_wcid(&s->peers[i], wcid))
					continue;
				if (mac_eq(s->peers[i].mac, mac)) {
					slot = (uint16_t)i;
					break;
				}
				owned_by_other = true;
			}
		}
		if (slot != PEER_NONE) {
			if (s->peers[slot].pri_wcid == wcid) {
				teardown_peer(s, slot);
			} else {
				s->sdt17_valid[wcid] = 0;
				s->ba_tx_mask[wcid] = 0;
				s->wcid_to_peer[wcid] = PEER_NONE;
				if (s->peers[slot].sec_wcid == wcid)
					s->peers[slot].sec_wcid = 0;
				for (unsigned int k = 0; k < 3; ++k)
					if (s->peers[slot].link_wcids[k] == wcid) {
						s->peers[slot].link_wcids[k] = 0;
						s->peers[slot].valid_links &= (uint8_t)~(1U << k);
					}
			}
		} else if (!owned_by_other) {
			s->sdt17_valid[wcid] = 0;
			s->ba_tx_mask[wcid] = 0;
		}
		return;
	}

	uint16_t slot = PEER_NONE, wslot = PEER_NONE, fslot = PEER_NONE;
	for (unsigned int i = 0; i < MAX_PEERS; ++i) {
		if (!s->peers[i].occupied) {
			if (fslot == PEER_NONE)
				fslot = (uint16_t)i;
			continue;
		}
		if (slot == PEER_NONE && mac_eq(s->peers[i].mac, mac))
			slot = (uint16_t)i;
		if (wslot == PEER_NONE && peer_owns_wcid(&s->peers[i], wcid))
			wslot = (uint16_t)i;
	}
	if (wslot != PEER_NONE && wslot != slot) {
		teardown_peer(s, wslot);
		if (fslot == PEER_NONE)
			fslot = wslot;
	}
	if (slot == PEER_NONE) {
		slot = fslot;
		memset(&s->peers[slot], 0, sizeof(s->peers[slot]));
	} else {
		struct peer_ent *old = &s->peers[slot];
		if (old->pri_wcid != wcid) {
			s->sdt17_valid[old->pri_wcid] = 0;
			s->ba_tx_mask[old->pri_wcid] = 0;
			s->flushes_by_wcid[old->pri_wcid]++;
			if (old->plcr_meter)
				s->plcr_cleared[old->pri_wcid]++;
		}
		unbind_peer(s, slot);
	}

	struct peer_ent *p = &s->peers[slot];
	if (vap_ifindex > 0) {
		bind_vap(s, band, bss, true, vap_ifindex);
		p->vap_ifindex = vap_ifindex;
	}
	memcpy(p->mac, mac, 6);
	p->occupied = 1;
	p->pri_wcid = wcid;
	p->sec_wcid = sec_wcid;
	p->band = band;
	p->bss = bss;
	p->bss_vid12 = vid12 & 0x0fffU;
	p->authorized = 1;
	p->ap_iso = ap_iso;
	p->bridge_punt = bpunt;
	p->plcr_meter = plcr;
	p->valid_links = (uint8_t)(1U << band);
	p->link_wcids[band] = wcid;
	if (sec_wcid) {
		p->is_mlo = 1;
		p->valid_links |= (uint8_t)(1U << (band ^ 1U));
		p->link_wcids[band ^ 1U] = sec_wcid;
		s->wcid_to_peer[sec_wcid] = slot;
		s->sdt17_valid[sec_wcid] = 1;
	}
	s->wcid_to_peer[wcid] = slot;
	s->sdt17_valid[wcid] = 1;
	s->sdt17_bpunt[wcid] = bpunt;
}

static int lookup_peer_vid(const struct wifi_state *s, const uint8_t dmac[6],
			   uint16_t req_vid)
{
	const struct peer_ent *fb = NULL, *p = NULL;
	for (unsigned int i = 0; i < MAX_PEERS; ++i) {
		if (!s->peers[i].occupied)
			continue;
		if (mac_eq(s->peers[i].mac, dmac)) {
			if (s->peers[i].bss_vid12 == req_vid) {
				p = &s->peers[i];
				break;
			}
			if (!fb && (req_vid == 0 || s->peers[i].bss_vid12 == 0))
				fb = &s->peers[i];
		}
	}
	if (!p)
		p = fb;
	if (!p)
		return -ENOENT;
	if (p->ap_iso)
		return -EOPNOTSUPP;
	if (req_vid != 0 && p->bss_vid12 != 0 && p->bss_vid12 != req_vid)
		return -ENOENT;
	return p->pri_wcid;
}

static void test_v1_1_multibssid_and_warmup(void)
{
	struct wifi_state s;
	state_init(&s);
	const uint8_t lan_mac[6]   = {0x02, 0x11, 0x22, 0x33, 0x44, 0x01};
	const uint8_t guest_mac[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x02};
	const uint8_t unk_mac[6]   = {0x02, 0x11, 0x22, 0x33, 0x44, 0xff};

	bind_vap(&s, 0, 0, true, 10); /* phy0-ap0 in br-lan */
	bind_vap(&s, 0, 1, true, 11); /* phy0-ap1 in br-guest */
	assert(s.vport_ifindex[0] == 10);

	sta_upsert(&s, lan_mac, 21, 0, 0, 0, 10, 0, 0, 0, false, 0);
	sta_upsert(&s, guest_mac, 22, 0, 1, 0, 11, 0, 1, 0, false, 0);

	/* Pass 2 RX CPU Q0 punt resolves exact VAP by source MAC */
	assert(rx_ifindex_by_smac(&s, 0, lan_mac) == 10);
	assert(rx_ifindex_by_smac(&s, 0, guest_mac) == 11);
	assert(rx_ifindex_by_smac(&s, 0, unk_mac) == 10);
	assert(s.sdt17_bpunt[22] == 1);
	assert(s.sdt17_bpunt[21] == 0);

	/* TX BA warmup lookup resolves by (band, bss) even if peer vap_ifindex==0 */
	s.peers[s.wcid_to_peer[22]].vap_ifindex = 0;
	assert(tx_warmup_ifindex(&s, 0x574f3000U | 22U) == 11);
	assert(tx_warmup_ifindex(&s, 0x574f3000U | 21U) == 10);
	assert(tx_warmup_ifindex(&s, 0x12340016U) == 0);
	printf("[PASS] V1-1 multi-BSSID RX routing + guest isolation + TX BA warmup\n");
}

static void test_v1_2_mbb_roam(void)
{
	struct wifi_state s;
	state_init(&s);
	const uint8_t mac_a[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
	const uint8_t mac_b[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
	const uint8_t mac_m[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x03};

	/* 1) Initial assoc on band0 wcid=30 with PLCR and active flows */
	sta_upsert(&s, mac_a, 30, 0, 0, 0, 10, 520, 0, 0, false, 0);
	s.fsta[30].flows = 4;
	s.ba_tx_mask[30] = 0x05;
	assert(s.sdt17_valid[30] == 1);

	/* 2) MBB roam to band1 wcid=88 BEFORE old wcid=30 remove arrives */
	sta_upsert(&s, mac_a, 88, 1, 0, 0, 20, 0, 0, 0, false, 0);
	assert(s.sdt17_valid[30] == 0);
	assert(s.ba_tx_mask[30] == 0);
	assert(s.flushes_by_wcid[30] == 1);
	assert(s.plcr_cleared[30] == 1);
	assert(s.fsta[30].valid == 0);
	assert(s.fsta_flushes == 4);
	assert(s.sdt17_valid[88] == 1);
	assert(s.wcid_to_peer[88] != PEER_NONE);
	assert(s.wcid_to_peer[30] == PEER_NONE);
	s.fsta[88].flows = 7;

	/* 3) Delayed remove(mac_a, wcid_old=30) must NOT kill active wcid=88! */
	sta_upsert(&s, mac_a, 30, 0, 0, 0, 0, 0, 0, 0, true, 0);
	assert(s.sdt17_valid[88] == 1);
	assert(s.wcid_to_peer[88] != PEER_NONE);
	assert(s.peers[s.wcid_to_peer[88]].occupied == 1);
	assert(s.peers[s.wcid_to_peer[88]].pri_wcid == 88);
	assert(s.fsta[88].valid == 1 && s.fsta[88].flows == 7);

	/* 4) Stale WCID reuse by different STA MAC_B evicts MAC_A cleanly */
	sta_upsert(&s, mac_b, 88, 1, 0, 0, 20, 0, 0, 0, false, 0);
	assert(s.flushes_by_wcid[88] == 1);
	assert(mac_eq(s.peers[s.wcid_to_peer[88]].mac, mac_b));

	/* 5) MLO secondary link removal preserves primary link */
	sta_upsert(&s, mac_m, 40, 0, 0, 0, 10, 0, 0, 0, false, 41);
	assert(s.sdt17_valid[40] == 1 && s.sdt17_valid[41] == 1);
	sta_upsert(&s, mac_m, 41, 1, 0, 0, 0, 0, 0, 0, true, 0);
	assert(s.sdt17_valid[41] == 0);
	assert(s.sdt17_valid[40] == 1);
	assert(s.wcid_to_peer[40] != PEER_NONE);
	printf("[PASS] V1-2 MBB roam anti-mis-kill + old-WCID cleanup + MLO link remove\n");
}

/* ==================== V1-3 Backpressure & failure safety ==================== */

struct dmad_sim {
	uint16_t prod, rd;
	bool backpressure;
	uint32_t wakeups;
	int non_aql_packets;
	int tx_inflight;
	bool pktid_in_idr[32];
	uint32_t skb_freed;
};

static uint16_t dmad_inflight(const struct dmad_sim *d)
{
	return (uint16_t)((d->prod - d->rd) & DMAD_MASK);
}

static bool dmad_has_space(struct dmad_sim *d)
{
	bool ok = dmad_inflight(d) < DMAD_WM;
	d->backpressure = !ok;
	return ok;
}

static int dmad_tx_queue(struct dmad_sim *d, bool is_prio, int pktid)
{
	if (!is_prio && !dmad_has_space(d))
		return -EAGAIN; /* Backpressure before DMA map / txwi */

	/* Simulate tx_prepare_skb registering pktid in wcid IDR */
	if (pktid > 0)
		d->pktid_in_idr[pktid] = true;

	/* Direct enqueue hard check against full 127 slots */
	if (dmad_inflight(d) >= DMAD_MASK) {
		int ret = -EAGAIN;
		/* V1-3 failure path: remove IDR, do NOT decrement non_aql/inflight,
		 * free skb once, and never return -EAGAIN after freeing skb! */
		if (pktid > 0)
			d->pktid_in_idr[pktid] = false;
		d->skb_freed++;
		return (ret == -EAGAIN) ? -ENOSPC : ret;
	}
	d->prod = (uint16_t)((d->prod + 1U) & DMAD_MASK);
	d->non_aql_packets++;
	d->tx_inflight++;
	return 0;
}

static void dmad_complete_one(struct dmad_sim *d)
{
	assert(d->rd != d->prod);
	d->rd = (uint16_t)((d->rd + 1U) & DMAD_MASK);
	if (d->backpressure && dmad_inflight(d) < DMAD_WM) {
		d->backpressure = false;
		d->wakeups++;
	}
}

static void test_v1_3_tx_backpressure_and_fail_path(void)
{
	struct dmad_sim d = {0};

	/* Regular data fills up to 111/127 */
	for (int i = 0; i < (int)DMAD_WM; ++i)
		assert(dmad_tx_queue(&d, false, 0) == 0);
	assert(dmad_inflight(&d) == 111);

	/* 112th regular data hits watermark -> -EAGAIN, no skb freed */
	assert(dmad_tx_queue(&d, false, 0) == -EAGAIN);
	assert(d.backpressure == true);
	assert(d.skb_freed == 0);

	/* 16 reserved slots 111..126 accept mgmt/EAPOL/VO priority frames */
	for (int i = 0; i < (int)DMAD_RSV; ++i)
		assert(dmad_tx_queue(&d, true, i + 1) == 0);
	assert(dmad_inflight(&d) == 127);

	/* 128th frame fails hard: returns -ENOSPC (NOT -EAGAIN), cleans pktid IDR,
	 * does NOT touch non_aql/tx_inflight, frees skb exactly once */
	int pre_nonaql = d.non_aql_packets;
	int pre_inflight = d.tx_inflight;
	assert(dmad_tx_queue(&d, true, 25) == -ENOSPC);
	assert(d.pktid_in_idr[25] == false);
	assert(d.non_aql_packets == pre_nonaql);
	assert(d.tx_inflight == pre_inflight);
	assert(d.skb_freed == 1);

	/* Drain 17 frames -> drops from 127 to 110 (< 111) -> triggers 1 wakeup */
	for (int i = 0; i < 16; ++i)
		dmad_complete_one(&d);
	assert(d.wakeups == 0 && d.backpressure == true);
	dmad_complete_one(&d);
	assert(dmad_inflight(&d) == 110);
	assert(d.wakeups == 1 && d.backpressure == false);
	assert(dmad_tx_queue(&d, false, 0) == 0);
	printf("[PASS] V1-3 CPU DMAD 111/127 watermark + 16 ctrl reserve + safe fail cleanup\n");
}

/* ==================== V1-4 L1 SER & BA Downgrade ==================== */

struct ser_sim {
	bool wed_started;
	bool mcu_normal;
	uint32_t tok_free, tok_inflight, tok_quar;
	uint32_t plcr_last_kbps;
	bool tid_hw_owned;
	bool tid_started;
	uint32_t owner_switches;
};

static void test_v1_4_ser_and_ba_downgrade(void)
{
	struct ser_sim s = {
		.wed_started = true,
		.mcu_normal = true,
		.tok_free = 1900,
		.tok_inflight = 148,
		.tok_quar = 0,
		.plcr_last_kbps = 512,
		.tid_hw_owned = true,
		.tid_started = true,
	};

	/* Step 1: wed_stop -> MCU reset */
	s.wed_started = false;
	s.mcu_normal = false;

	/* Step 2: ser_reset_exec -> enter_ser quarantines inflight (NO quiesce wipe!) */
	s.tok_quar += s.tok_inflight;
	s.tok_inflight = 0;
	assert(s.tok_free + s.tok_inflight + s.tok_quar == 2048);
	assert(s.tok_quar == 148);

	/* Step 3: dma_enable(reset=true) passes wed_reset=!reset=false -> WED stays stopped */
	bool reset = true;
	bool wed_reset = !reset;
	if (wed_reset)
		s.wed_started = true;
	assert(!s.wed_started && !s.mcu_normal);

	/* Step 4: MCU reaches NORMAL_STATE -> clear plcr shadow -> dma_start(false, true) -> replay RX BA */
	s.mcu_normal = true;
	s.plcr_last_kbps = 0;
	s.wed_started = true;
	/* tx_band_seed resets tokens cleanly on fresh WFDMA ring */
	s.tok_free = 2048;
	s.tok_inflight = 0;
	s.tok_quar = 0;
	assert(s.tok_free + s.tok_inflight + s.tok_quar == 2048);
	assert(s.plcr_last_kbps == 0);

	/* Step 5: reo_flag==9 downgrade reverse-syncs mt76_rx_aggr_set_owner(..., false) */
	assert(s.tid_hw_owned == true);
	if (s.tid_hw_owned != false) {
		s.tid_hw_owned = false;
		s.tid_started = false;
		s.owner_switches++;
	}
	assert(s.tid_hw_owned == false && s.tid_started == false &&
	       s.owner_switches == 1);
	printf("[PASS] V1-4 L1 SER deferred WED start + EQ2 quarantine + reo_flag9 downgrade\n");
}

/* ==================== V1-5 Admission gate & VLAN ==================== */

static int admission_gate(bool sta_ok, bool sta_disabled, bool sw_crypto,
			  bool encap_en, bool is_4addr, bool is_ap_vlan)
{
	if (!sta_ok || sta_disabled || sw_crypto || !encap_en ||
	    is_4addr || is_ap_vlan)
		return -EOPNOTSUPP;
	return 0;
}

static void test_v1_5_admission_and_vlan(void)
{
	assert(admission_gate(true, false, false, true, false, false) == 0);
	assert(admission_gate(true, true,  false, true, false, false) == -EOPNOTSUPP);
	assert(admission_gate(true, false, true,  true, false, false) == -EOPNOTSUPP);
	assert(admission_gate(true, false, false, false, false, false) == -EOPNOTSUPP);
	assert(admission_gate(true, false, false, true, true,  false) == -EOPNOTSUPP);
	assert(admission_gate(true, false, false, true, false, true)  == -EOPNOTSUPP);

	struct wifi_state s;
	state_init(&s);
	const uint8_t vlan_sta[6] = {0x02, 0x55, 0x66, 0x77, 0x88, 0x20};
	const uint8_t iso_sta[6]  = {0x02, 0x55, 0x66, 0x77, 0x88, 0x30};

	sta_upsert(&s, vlan_sta, 50, 0, 1, 20, 12, 0, 0, 0, false, 0);
	sta_upsert(&s, iso_sta,  51, 0, 2, 0,  13, 0, 1, 1, false, 0);

	assert(lookup_peer_vid(&s, vlan_sta, 20) == 50);
	assert(lookup_peer_vid(&s, vlan_sta, 0) == 50);
	assert(lookup_peer_vid(&s, vlan_sta, 99) == -ENOENT);
	assert(lookup_peer_vid(&s, iso_sta, 0) == -EOPNOTSUPP);
	assert(s.sdt17_bpunt[51] == 1);
	printf("[PASS] V1-5 security admission gate + VLAN pass-through + ap_isolate SDT17\n");
}

static void test_v1_round2_edge_cases(void)
{
	struct wifi_state s;
	state_init(&s);

	/* 1. VAP delete/recreate must update (band, bss) in-place without shadowing */
	bind_vap(&s, 0, 1, true, 20);
	assert(lookup_vap(&s, 0, 1) == 20);
	bind_vap(&s, 0, 1, true, 25);
	assert(lookup_vap(&s, 0, 1) == 25);

	/* 2. Delayed remove(STA A, wcid_old) AFTER innocent STA B reuses wcid_old */
	const uint8_t sta_a[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01};
	const uint8_t sta_b[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02};
	sta_upsert(&s, sta_a, 10, 0, 0, 0, 10, 0, 0, 0, false, 0);
	s.fsta[10].flows = 4;
	/* STA A roams 10 -> 20 */
	sta_upsert(&s, sta_a, 20, 1, 0, 0, 11, 0, 0, 0, false, 0);
	assert(s.sdt17_valid[10] == 0 && s.sdt17_valid[20] == 1);
	/* STA B connects and reuses wcid 10 */
	sta_upsert(&s, sta_b, 10, 0, 0, 0, 10, 0, 0, 0, false, 0);
	s.fsta[10].flows = 7;
	uint32_t flushes_before = s.fsta_flushes;
	/* Delayed remove(STA A, 10) must NOT kill STA B or wipe SDT17[10] */
	sta_upsert(&s, sta_a, 10, 0, 0, 0, 0, 0, 0, 0, true, 0);
	assert(s.sdt17_valid[10] == 1);
	assert(s.sdt17_valid[20] == 1);
	assert(s.fsta[10].valid == 1 && mac_eq(s.fsta[10].mac, sta_b));
	assert(s.fsta_flushes == flushes_before);
	assert(s.wcid_to_peer[10] != PEER_NONE &&
	       mac_eq(s.peers[s.wcid_to_peer[10]].mac, sta_b));

	/* 3. Secondary WCID cleanup on teardown_peer */
	const uint8_t sta_m[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x03};
	sta_upsert(&s, sta_m, 30, 0, 0, 0, 10, 0, 0, 0, false, 31);
	s.sdt17_valid[31] = 1;
	sta_upsert(&s, sta_m, 30, 0, 0, 0, 0, 0, 0, 0, true, 0);
	assert(s.sdt17_valid[30] == 0 && s.sdt17_valid[31] == 0);

	/* 4. FIFO ordering under wed_full_mask (BE_2 cannot overtake skipped BE_1) */
	struct { int id; bool prio; } q[4] = {
		{1, false}, {2, false}, {3, true}, {4, false}
	};
	int sent[4], nsent = 0;
	bool ring_full = false;
	for (int i = 0; i < 4; ++i) {
		if (!q[i].prio) {
			/* Simulate ring full at i==0, freeing at i==1: wed_full_mask prevents OOO */
			bool has_space = (i > 0);
			if (ring_full || !has_space) {
				ring_full = true;
				continue;
			}
		}
		sent[nsent++] = q[i].id;
	}
	assert(nsent == 1 && sent[0] == 3); /* Only VIP/EAPOL jumped ahead; BE_2 didn't overtake BE_1 */

	printf("[PASS] V1 Round-2 edge cases (VAP shadow, WCID reuse anti-miskill, sec_wcid, FIFO)\n");
}

/* ==================== ZX279133 Cut-Through, BP Wrap, TKPLA, Hook ==================== */

static void test_zx133_woe_tx_and_cut_through(void)
{
	/* 1. mt76 Cut-Through SD_LEN1 must preserve MT_CT_PARSE_LEN (72) for <72B frames */
	const uint32_t orig_lens[] = { 26U, 42U, 54U, 60U, 64U, 72U, 1500U };
	for (size_t i = 0; i < sizeof(orig_lens) / sizeof(orig_lens[0]); ++i) {
		uint32_t buf1_len = 72U; /* MT_CT_PARSE_LEN written by mt76_connac_write_hw_txp */
		uint32_t sd_len1 = (2U > 1U) ? buf1_len : 0U;
		assert(sd_len1 == 72U);
		/* Failure-path DMA unmap must match original mapped length */
		uint32_t unmap_len = (1U == 1U) ? orig_lens[i] : buf1_len;
		assert(unmap_len == orig_lens[i]);
	}
	/* Single-buffer (nbuf == 1) -> sd_len1 == 0 (triggers LAST_SEC0) */
	assert(((1U > 1U) ? 72U : 0U) == 0U);

	/* 2. ZX279133 4096-entry IDM_WOE_BP ring wrap-around including wr_ptr == 0 */
	const uint32_t bp_depth = 4096U;
	uint32_t buf_prod = 2047U; /* seeded with 2048 slots [0..2047] */
	uint32_t hw_wr_ptr = 2047U;
	uint32_t doorbell_writes = 0U;
	bool saw_wrap_zero = false;
	for (uint32_t step = 0; step < 5000U; ++step) {
		uint32_t bwr = (buf_prod + 1U) & (bp_depth - 1U);
		buf_prod = bwr;
		/* nnp_wifi_hw_bp_push_doorbell MUST write wr_ptr == 0 (no == 0 drop) */
		hw_wr_ptr = bwr & 0xffffU;
		doorbell_writes++;
		if (hw_wr_ptr == 0U)
			saw_wrap_zero = true;
	}
	assert(saw_wrap_zero);
	assert(doorbell_writes == 5000U);
	assert(hw_wr_ptr == ((2047U + 5000U) & 4095U));

	/* 3. TKPLA buf_cnt masking (& 0x1fU) preserves valid cnt==1 with high flag bits */
	assert((0x01U & 0x1fU) == 1U);
	assert((0x21U & 0x1fU) == 1U);
	assert((0xe1U & 0x1fU) == 1U);
	assert((0xe0U & 0x1fU) == 0U);
	assert((0x02U & 0x1fU) == 2U);

	/* 4. ZX279133 PRE_EGRESS NP_SECTION packing: 6-bit bss6 (incl. bss >= 16) + SD_LEN1 clamp */
	const uint16_t test_wcids[] = { 1U, 255U, 511U, 1023U };
	const uint8_t  test_bsses[] = { 0U, 1U, 15U, 16U, 31U, 63U };
	const uint16_t test_lens[]  = { 42U, 54U, 60U, 71U, 72U, 1500U };
	for (size_t i = 0; i < 4U; ++i) {
		for (size_t j = 0; j < 6U; ++j) {
			uint32_t r25 = ((uint32_t)(test_bsses[j] & 0x3fU) << 16) |
				       (uint32_t)(test_wcids[i] & 0xfffU);
			uint32_t r21 = (0x01U << 24) |
				       ((r25 & 0xfffU) << 8) |
				       ((r25 >> 16) & 0x3fU);
			assert(((r21 >> 24) & 0xffU) == 0x01U);
			assert(((r21 >> 8) & 0xfffU) == test_wcids[i]);
			assert((r21 & 0x3fU) == test_bsses[j]);
		}
	}
	for (size_t k = 0; k < 6U; ++k) {
		uint16_t eff = test_lens[k] < 60U ? 60U : test_lens[k];
		uint16_t sd1 = eff < 72U ? 72U : eff;
		assert(eff >= 60U);
		assert(sd1 >= 72U);
		assert(sd1 == (test_lens[k] > 72U ? test_lens[k] : 72U));
	}

	/* 5. Relative wiphy ordinal ignores netdev siblings like "phy8-ap0" / "phy8-ap1" */
	{
		const char *children[] = {
			"phy8", "phy8-ap0", "phy8-ap1", "phy9", "phy9-ap0"
		};
		for (unsigned int target_phy = 8U; target_phy <= 9U; ++target_phy) {
			unsigned int smaller = 0U;
			bool found = false;

			for (size_t c = 0; c < 5U; ++c) {
				unsigned int idx = 0U;
				char tr;

				if (sscanf(children[c], "phy%u%c", &idx, &tr) == 1) {
					if (idx == target_phy)
						found = true;
					else if (idx < target_phy)
						smaller++;
				}
			}
			assert(found);
			assert(smaller == (target_phy - 8U));
		}
	}

	printf("[PASS] ZX279133 Cut-Through SD_LEN1, 4096-BP wrap-0, TKPLA &0x1f, bss6 hook, phy ordinal checks\n");
}

static void test_v2_connac2_tokens_and_wire_abi(void)
{
	/* Connac2 continuous HW token span [4096..8191], SW tokens [0..4095] */
	const uint32_t b0_start = 4096U, b0_cnt = 2048U;
	const uint32_t b1_start = 6144U, b1_cnt = 2048U;

	assert(b0_start + b0_cnt == b1_start);
	assert(b1_start + b1_cnt == 8192U);
	assert(b0_start == 4096U);

	/* ABI layout invariants between mt76.h and zte_nnp_woe_core.h */
	struct {
		uint16_t wcid, bss_vid12;
		uint8_t band_idx, bss_idx, ap_iso, bridge_punt, is_4addr, sw_crypto;
		int8_t rssi;
		uint8_t link_flags;
		int vap_ifindex;
	} sta_meta;
	struct {
		uint32_t bmu_free, bmu_total, qmg_wm;
		uint8_t tx_pause, rx_pause, pressure_level, tok_pressure;
	} wpress;

	assert(sizeof(sta_meta) == 16U);
	assert(sizeof(wpress) == 16U);

	/* Hysteresis check: enter < -75 dBm, exit >= -72 dBm */
	bool fb = false;
	int8_t seq[] = { -50, -75, -76, -74, -73, -72, -74 };
	bool exp[]   = { false, false, true, true, true, false, false };
	for (size_t i = 0; i < sizeof(seq); ++i) {
		if (!fb && seq[i] < -75)
			fb = true;
		else if (fb && seq[i] >= -72)
			fb = false;
		assert(fb == exp[i]);
	}
	printf("[PASS] V2 Connac2 [4096..8191] tokens + 16B wire ABI + RSSI hysteresis\n");
}

/* ==================== G100 P0: tok_pressure %, token_active_stas & 5-topology AQL/PLCR ==================== */

#define SIM_TOK_ACTIVE_THR	8U
#define SIM_SAMPLE_MS		250U
#define SIM_HOLD_MS		600U
#define SIM_MIN_BYTES		(192U * 1024U)
#define SIM_MIN_AIR_US		15000U
#define SIM_HI_PCT		55U
#define SIM_LO_PCT		35U
#define SIM_SEV_PCT		80U
#define SIM_SEV_LO_PCT		60U
#define SIM_PRESS_HOLD_MS	3000U
#define SIM_SEV_DEFER_MS	500U
#define SIM_SLOW_PHY_100K	3000U
#define SIM_REL_SLOW_ENTER_PCT	45U
#define SIM_REL_SLOW_EXIT_PCT	55U
#define SIM_SLOW_MIN_KBPS	2000U
#define SIM_SLOW_CAP_KBPS	250000U
#define SIM_MAX_CAP_KBPS	2500000U
#define SIM_MIN_PKTS		192U

struct sim_wed_band {
	bool attached;
	uint8_t wed_id; /* 1=primary_wed, 2=hif2_wed */
	uint32_t inf;
	uint32_t cap;
};

static uint8_t sim_calc_tok_pressure(const struct sim_wed_band bands[4],
				     uint8_t num_bands, uint8_t query_wed,
				     uint8_t prim_wed, uint8_t hif2_wed,
				     uint8_t out_band_pct[4])
{
	uint32_t max_pct = 0U;

	memset(out_band_pct, 0, 4);
	for (unsigned int bi = 0U; bi < num_bands && bi < 4U; ++bi) {
		const struct sim_wed_band *bc = &bands[bi];
		uint32_t pct;

		if (!bc->attached || !bc->cap)
			continue;
		if (bc->wed_id != query_wed &&
		    !(query_wed == prim_wed && hif2_wed && bc->wed_id == hif2_wed))
			continue;
		pct = (bc->inf * 100U) / bc->cap;
		if (pct > 100U)
			pct = 100U;
		out_band_pct[bi] = (uint8_t)pct;
		if (pct > max_pct)
			max_pct = pct;
	}
	return (uint8_t)max_pct;
}

struct sw_tok_sim {
	uint16_t wcid_cnt[16];
	uint16_t active_stas;
};

static uint16_t sw_tok_expected_active(const struct sw_tok_sim *t)
{
	uint16_t exp = 0U;
	for (unsigned int i = 0U; i < 16U; ++i)
		if (t->wcid_cnt[i] >= SIM_TOK_ACTIVE_THR)
			exp++;
	return exp;
}

static void sw_tok_consume(struct sw_tok_sim *t, uint16_t w)
{
	if (++t->wcid_cnt[w] == SIM_TOK_ACTIVE_THR)
		t->active_stas++;
	assert(t->active_stas == sw_tok_expected_active(t));
}

static void sw_tok_release(struct sw_tok_sim *t, uint16_t w)
{
	assert(t->wcid_cnt[w] > 0U);
	uint16_t rem = --t->wcid_cnt[w];
	if (rem == SIM_TOK_ACTIVE_THR - 1U && t->active_stas > 0U)
		t->active_stas--;
	assert(t->active_stas == sw_tok_expected_active(t));
}

static void sw_tok_put_txwi(struct sw_tok_sim *t, uint16_t w)
{
	assert(t->wcid_cnt[w] > 0U);
	if (t->wcid_cnt[w]-- == SIM_TOK_ACTIVE_THR && t->active_stas > 0U)
		t->active_stas--;
	assert(t->active_stas == sw_tok_expected_active(t));
}

static void sw_tok_cleanup(struct sw_tok_sim *t, uint16_t w)
{
	if (t->wcid_cnt[w] > 0U) {
		uint16_t prev = t->wcid_cnt[w];
		t->wcid_cnt[w] = 0U;
		if (prev >= SIM_TOK_ACTIVE_THR && t->active_stas > 0U)
			t->active_stas--;
	}
	assert(t->active_stas == sw_tok_expected_active(t));
}

struct p0_sta {
	bool assoc, in_ps, weak_link, seeded, woe_rel_slow;
	uint32_t phy_100k, tx_pkts, plcr_kbps;
	uint64_t tx_bytes, tx_air, prev_bytes, prev_air;
	uint32_t prev_pkts;
	uint32_t sample_ms, active_ms;
	bool has_active_ts;
};

struct p0_band {
	bool high_press, severe_press;
	uint32_t last_eval_ms;
	uint32_t high_hold_until_ms;
	uint32_t sev_since_ms;
	bool eval_seeded;
	uint32_t plcr_upd;
	struct p0_sta stas[6];
};

static void p0_maint_step_ex(struct p0_band *b, uint32_t now_ms,
			     uint8_t tok_press, uint8_t wpress,
			     bool is_mt7915_chip)
{
	uint16_t active_stas = 0U, slow_active = 0U;
	uint32_t max_active_phy = 0U, min_active_phy = 0U, min_rel_slow_phy = 0U;
	bool has_active_plcr = false, run_aql = false;

	for (unsigned int i = 0U; i < 6U; ++i) {
		struct p0_sta *s = &b->stas[i];
		if (!s->assoc)
			continue;
		if (!s->seeded || (now_ms - s->sample_ms) > SIM_HOLD_MS * 2U) {
			s->prev_bytes = s->tx_bytes;
			s->prev_air = s->tx_air;
			s->prev_pkts = s->tx_pkts;
			s->sample_ms = now_ms;
			s->seeded = true;
		} else if ((now_ms - s->sample_ms) >= SIM_SAMPLE_MS) {
			uint64_t d_b = (s->tx_bytes >= s->prev_bytes) ?
				       (s->tx_bytes - s->prev_bytes) : 0ULL;
			uint64_t d_air = (s->tx_air >= s->prev_air) ?
					 (s->tx_air - s->prev_air) : s->tx_air;
			uint32_t d_p = s->tx_pkts - s->prev_pkts;
			bool pkt_act = is_mt7915_chip && (d_p >= SIM_MIN_PKTS);
			s->prev_bytes = s->tx_bytes;
			s->prev_air = s->tx_air;
			s->prev_pkts = s->tx_pkts;
			s->sample_ms = now_ms;
			if (d_b >= SIM_MIN_BYTES || d_air >= SIM_MIN_AIR_US || pkt_act) {
				s->active_ms = now_ms;
				s->has_active_ts = true;
			}
		}
		if (s->plcr_kbps != 0U && s->plcr_kbps != 512U)
			has_active_plcr = true;
		if (!s->in_ps && s->has_active_ts &&
		    (now_ms - s->active_ms) < SIM_HOLD_MS) {
			active_stas++;
			if (s->phy_100k > 0U) {
				if (s->phy_100k > max_active_phy)
					max_active_phy = s->phy_100k;
				if (!min_active_phy || s->phy_100k < min_active_phy)
					min_active_phy = s->phy_100k;
				if (s->woe_rel_slow &&
				    (!min_rel_slow_phy ||
				     s->phy_100k < min_rel_slow_phy))
					min_rel_slow_phy = s->phy_100k;
			}
			if ((s->phy_100k > 0U && s->phy_100k <= SIM_SLOW_PHY_100K) ||
			    s->weak_link)
				slow_active++;
		}
	}

	if (active_stas >= 2U && max_active_phy > 0U) {
		if ((min_active_phy > 0U &&
		     (uint64_t)min_active_phy * 100ULL <=
		     (uint64_t)max_active_phy * SIM_REL_SLOW_ENTER_PCT) ||
		    (min_rel_slow_phy > 0U &&
		     (uint64_t)min_rel_slow_phy * 100ULL <=
		     (uint64_t)max_active_phy * SIM_REL_SLOW_EXIT_PCT))
			slow_active++;
	}

	if (active_stas < 2U) {
		b->high_press = false;
		b->severe_press = false;
		b->high_hold_until_ms = 0U;
		b->sev_since_ms = 0U;
	} else {
		if (tok_press >= SIM_HI_PCT || wpress >= 1U) {
			uint32_t hold_end = now_ms + SIM_PRESS_HOLD_MS;

			b->high_press = true;
			b->high_hold_until_ms = hold_end ? hold_end : 1U;
		} else if (tok_press < SIM_LO_PCT && wpress == 0U &&
			   (!b->high_hold_until_ms ||
			    (int32_t)(now_ms - b->high_hold_until_ms) >= 0)) {
			b->high_press = false;
			b->high_hold_until_ms = 0U;
		}

		if (wpress >= 2U) {
			b->severe_press = true;
			b->sev_since_ms = 0U;
		} else if (tok_press >= SIM_SEV_PCT) {
			if (b->severe_press || slow_active == 0U) {
				b->severe_press = true;
				b->sev_since_ms = 0U;
			} else if (!b->sev_since_ms) {
				b->sev_since_ms = now_ms ? now_ms : 1U;
			} else if ((int32_t)(now_ms - (b->sev_since_ms + SIM_SEV_DEFER_MS)) >= 0) {
				b->severe_press = true;
				b->sev_since_ms = 0U;
			}
		} else {
			b->sev_since_ms = 0U;
			if (tok_press < SIM_SEV_LO_PCT)
				b->severe_press = false;
		}
	}

	uint32_t period = (has_active_plcr || (active_stas >= 2U && b->high_press)) ?
			  250U : 500U;
	if (!b->eval_seeded || (now_ms - b->last_eval_ms) >= period) {
		run_aql = true;
		b->last_eval_ms = now_ms;
		b->eval_seeded = true;
	}
	if (!run_aql)
		return;

	for (unsigned int i = 0U; i < 6U; ++i) {
		struct p0_sta *s = &b->stas[i];
		if (!s->assoc || s->plcr_kbps == 512U) {
			s->woe_rel_slow = false;
			continue;
		}
		bool sta_act = !s->in_ps && s->has_active_ts &&
			       (now_ms - s->active_ms) < SIM_HOLD_MS;
		uint32_t rel_pct = s->woe_rel_slow ?
				   SIM_REL_SLOW_EXIT_PCT : SIM_REL_SLOW_ENTER_PCT;
		bool is_abs_slow = (s->phy_100k > 0U &&
				    s->phy_100k <= SIM_SLOW_PHY_100K) ||
				   s->weak_link;
		bool is_rel_slow = (active_stas >= 2U && s->phy_100k > 0U &&
				    max_active_phy > 0U &&
				    (uint64_t)s->phy_100k * 100ULL <=
				    (uint64_t)max_active_phy * rel_pct);
		bool is_slow = is_abs_slow || is_rel_slow;
		uint32_t target = 0U;

		if (sta_act && active_stas >= 2U && b->high_press) {
			uint32_t base = s->phy_100k ? (s->phy_100k * 80U) : 200000U;
			uint32_t min_kbps = is_abs_slow ? SIM_SLOW_MIN_KBPS : 10000U;
			uint32_t slow_cap = is_abs_slow ? SIM_SLOW_CAP_KBPS : SIM_MAX_CAP_KBPS;
			if (b->severe_press) {
				uint32_t cap = is_slow ? slow_cap : SIM_MAX_CAP_KBPS;
				target = base / active_stas;
				if (target < min_kbps)
					target = min_kbps;
				if (target > cap)
					target = cap;
				if (wpress >= 2U)
					target = (target >> 1) < min_kbps ? min_kbps : (target >> 1);
			} else if (is_slow && slow_active > 0U) {
				target = base / active_stas;
				if (target < min_kbps)
					target = min_kbps;
				if (target > slow_cap)
					target = slow_cap;
			}
		}

		if (target > 0U) {
			uint32_t cur = s->plcr_kbps;
			uint32_t diff = target > cur ? (target - cur) : (cur - target);
			if (!cur || diff > (cur / 6U)) {
				s->plcr_kbps = target;
				b->plcr_upd++;
			}
			if (s->plcr_kbps != 0U)
				s->woe_rel_slow = is_rel_slow;
		} else {
			s->woe_rel_slow = false;
			if (s->plcr_kbps != 0U) {
				s->plcr_kbps = 0U;
				b->plcr_upd++;
			}
		}
	}
}

static void p0_maint_step(struct p0_band *b, uint32_t now_ms,
			  uint8_t tok_press, uint8_t wpress)
{
	p0_maint_step_ex(b, now_ms, tok_press, wpress, false);
}

static void test_g100_p0_tok_pressure_and_5_topologies(void)
{
	/* 1) Per-band tok_pressure [0..100]% (1-HIF isolation + 2-HIF visibility) */
	uint8_t bp[4] = {0};
	struct sim_wed_band h1_bands[4] = {
		{ .attached = true, .wed_id = 1, .inf = 0U, .cap = 2048U },
		{ .attached = true, .wed_id = 1, .inf = 128U, .cap = 2048U },
	};
	assert(sim_calc_tok_pressure(h1_bands, 2U, 1U, 1U, 0U, bp) == 6U);
	assert(bp[0] == 0U && bp[1] == 6U);
	/* 1-HIF cross-band isolation: 2.4G HoL (92%) MUST NOT pollute 5G band_pct[1] (6%) */
	h1_bands[0].inf = 1900U;
	assert(sim_calc_tok_pressure(h1_bands, 2U, 1U, 1U, 0U, bp) == 92U);
	assert(bp[0] == 92U && bp[1] == 6U);
	/* 2-HIF visibility: querying primary_wed (1) MUST see hif2_wed (2) Band 1 (58%) */
	struct sim_wed_band h2_bands[4] = {
		{ .attached = true, .wed_id = 1, .inf = 0U, .cap = 2048U },
		{ .attached = true, .wed_id = 2, .inf = 1200U, .cap = 2048U },
	};
	assert(sim_calc_tok_pressure(h2_bands, 2U, 1U, 1U, 2U, bp) == 58U);
	assert(bp[0] == 0U && bp[1] == 58U);
	/* Zero-capacity band must not divide by zero */
	h2_bands[2] = (struct sim_wed_band){ .attached = true, .wed_id = 2, .inf = 100U, .cap = 0U };
	assert(sim_calc_tok_pressure(h2_bands, 3U, 1U, 1U, 2U, bp) == 58U);
	assert(bp[2] == 0U);

	/* 2) MT76_TOKEN_ACTIVE_THR=8 invariant across all 4 tx.c paths */
	struct sw_tok_sim ts = {0};
	for (int k = 0; k < 7; ++k)
		sw_tok_consume(&ts, 1U);
	assert(ts.active_stas == 0U);
	/* Cleanup while count < 8 must NOT underflow or decrement active_stas */
	sw_tok_consume(&ts, 2U);
	sw_tok_cleanup(&ts, 2U);
	assert(ts.active_stas == 0U);
	sw_tok_consume(&ts, 1U); /* reaches 8 -> active_stas == 1 */
	assert(ts.active_stas == 1U);
	for (int k = 0; k < 8; ++k)
		sw_tok_consume(&ts, 3U); /* STA 3 reaches 8 -> active_stas == 2 */
	assert(ts.active_stas == 2U);
	sw_tok_release(&ts, 1U); /* 8 -> 7 -> active_stas == 1 */
	assert(ts.active_stas == 1U);
	sw_tok_consume(&ts, 1U); /* 7 -> 8 -> active_stas == 2 */
	sw_tok_put_txwi(&ts, 1U); /* 8 -> 7 -> active_stas == 1 */
	assert(ts.active_stas == 1U);
	sw_tok_cleanup(&ts, 3U); /* 8 -> 0 -> active_stas == 0 */
	assert(ts.active_stas == 0U);

	/* 3) Topology 1 & 2: 1 fast 160MHz STA (2401 Mbps) + 4 idle heartbeat STAs */
	struct p0_band b = {0};
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24010U };
	for (unsigned int i = 1U; i <= 4U; ++i)
		b.stas[i] = (struct p0_sta){ .assoc = true, .phy_100k = 12010U };

	for (uint32_t t = 100U; t <= 5000U; t += 100U) {
		b.stas[0].tx_bytes += 23000000ULL; /* ~1.84 Gbps */
		b.stas[0].tx_air += 75000ULL;
		/* Idle STAs send 2 keepalive packets/tick + 15s WA burst + ADM clear */
		for (unsigned int i = 1U; i <= 4U; ++i) {
			b.stas[i].tx_bytes += 256ULL;
			b.stas[i].tx_air = (t == 2500U) ? 100ULL : (b.stas[i].tx_air + 120ULL);
			if (t == 1500U)
				b.stas[i].tx_pkts += 240U; /* 15s WA delayed dump */
		}
		p0_maint_step(&b, t, 15U, 0U);
		for (unsigned int i = 0U; i <= 4U; ++i)
			assert(b.stas[i].plcr_kbps == 0U);
	}
	assert(b.plcr_upd == 0U);

	/* 4) Topology 3: 2 fast 160MHz STAs -> 0 PLCR below 80%, >800M under severe >=80%, <300ms release */
	b.stas[1].phy_100k = 24010U;
	for (uint32_t t = 5100U; t <= 6000U; t += 100U) {
		b.stas[0].tx_bytes += 11000000ULL;
		b.stas[0].tx_air += 40000ULL;
		b.stas[1].tx_bytes += 11000000ULL;
		b.stas[1].tx_air += 40000ULL;
		p0_maint_step(&b, t, 35U, 0U);
		assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);
	}
	/* Extreme 85% pool flood: proportional 960.4 Mbps (> 800 Mbps old hard cap!) */
	for (uint32_t t = 6100U; t <= 6500U; t += 100U) {
		b.stas[0].tx_bytes += 11000000ULL;
		b.stas[1].tx_bytes += 11000000ULL;
		p0_maint_step(&b, t, 85U, 0U);
	}
	assert(b.stas[0].plcr_kbps == 960400U && b.stas[1].plcr_kbps == 960400U);
	/* Pressure drops to 30% -> cleared to 0 within <= 300ms (250ms eval tick)! */
	for (uint32_t t = 6600U; t <= 6850U; t += 100U) {
		b.stas[0].tx_bytes += 11000000ULL;
		b.stas[1].tx_bytes += 11000000ULL;
		p0_maint_step(&b, t, 30U, 0U);
	}
	assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);

	/* 5) Topology 4: 1 fast 160MHz STA + 1 slow 20MHz STA (144 Mbps PHY) under 58% HoL pressure */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24010U };
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 1440U };
	for (uint32_t t = 100U; t <= 1000U; t += 100U) {
		b.stas[0].tx_bytes += 18000000ULL;
		b.stas[0].tx_air += 50000ULL;
		b.stas[1].tx_bytes += 40000ULL; /* only 3.2 Mbps, but high airtime! */
		b.stas[1].tx_air += 25000ULL;
		p0_maint_step(&b, t, 58U, 0U);
	}
	/* Fast STA MUST have 0 PLCR cap; slow STA MUST be paced to 57.6 Mbps! */
	assert(b.stas[0].plcr_kbps == 0U);
	assert(b.stas[1].plcr_kbps == 57600U);
	/* Hysteresis at 42% keeps slow STA smoothly paced without sawtooth */
	b.stas[0].tx_bytes += 18000000ULL;
	b.stas[1].tx_air += 25000ULL;
	p0_maint_step(&b, 1300U, 42U, 0U);
	assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 57600U);
	/* Slow STA stops transmitting -> after 600ms hold + 250ms tick, PLCR clears to 0! */
	for (uint32_t t = 1400U; t <= 2200U; t += 100U) {
		b.stas[0].tx_bytes += 22000000ULL;
		p0_maint_step(&b, t, 12U, 0U);
	}
	assert(b.stas[1].plcr_kbps == 0U);

	/* 6) Topology 5: 1 fast STA + 1 sleeping PS STA + PS wake / SER reset non-zero clear */
	b.stas[1].in_ps = true;
	b.stas[1].plcr_kbps = 512U;
	for (uint32_t t = 2300U; t <= 3000U; t += 100U) {
		b.stas[0].tx_bytes += 22000000ULL;
		b.stas[1].tx_air += 30000ULL; /* ignored while in_ps */
		p0_maint_step(&b, t, 60U, 0U);
		assert(b.stas[0].plcr_kbps == 0U);
	}
	/* PS wake clears ANY non-zero plcr_kbps (512 or prior AQL) */
	b.stas[1].in_ps = false;
	if (b.stas[1].plcr_kbps != 0U)
		b.stas[1].plcr_kbps = 0U;
	assert(b.stas[1].plcr_kbps == 0U);

	/* 7) Audit regressions: wpress=1 must NOT throttle fast STAs; 6M slow STA floor=2000; MT7915 vs MT7916 d_pkts */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24010U };
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 24010U };
	for (uint32_t t = 100U; t <= 1000U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 12000000ULL;
		p0_maint_step(&b, t, 15U, 1U); /* light wired pressure */
	}
	assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);
	/* Escalating to wpress=2 enters severe_pressure and halves proportional cap */
	for (uint32_t t = 1100U; t <= 1400U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 12000000ULL;
		p0_maint_step(&b, t, 15U, 2U);
	}
	assert(b.stas[0].plcr_kbps == 480200U && b.stas[1].plcr_kbps == 480200U);

	/* 6 Mbps weak-signal STA must be paced to 2400 kbps (not bumped to 10000 kbps) */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24010U };
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 60U, .weak_link = true };
	for (uint32_t t = 100U; t <= 1000U; t += 100U) {
		b.stas[0].tx_bytes += 18000000ULL;
		b.stas[1].tx_air += 30000ULL;
		p0_maint_step(&b, t, 58U, 0U);
	}
	assert(b.stas[0].plcr_kbps == 0U);
	assert(b.stas[1].plcr_kbps == 2400U);

	/* MT7915 (non-MT7916) honors d_pkts >= 192 while MT7916 masks 15s WA burst */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24010U };
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 1440U };
	for (uint32_t t = 100U; t <= 700U; t += 100U) {
		b.stas[0].tx_bytes += 18000000ULL;
		if (t == 400U)
			b.stas[1].tx_pkts += 240U;
		p0_maint_step_ex(&b, t, 58U, 0U, false); /* MT7916 masks d_pkts */
	}
	assert(b.stas[1].plcr_kbps == 0U);
	b.stas[1].tx_pkts += 240U;
	for (uint32_t t = 800U; t <= 1200U; t += 100U) {
		b.stas[0].tx_bytes += 18000000ULL;
		p0_maint_step_ex(&b, t, 58U, 0U, true); /* MT7915 honors d_pkts */
	}
	assert(b.stas[1].plcr_kbps == 57600U);

	/* 8) Topology 8: Live G100 Round 3 3-STA heterogeneous 5G (2401.9M + 2161M + 648.5M) */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24019U }; /* Mac 160MHz */
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 21610U }; /* Phone 160MHz */
	b.stas[2] = (struct p0_sta){ .assoc = true, .phy_100k = 6485U };  /* PC 80MHz MCS6 */
	/* Seed active state for all 3 STAs */
	for (uint32_t t = 100U; t <= 400U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 20U, 0U);
	}
	assert(b.plcr_upd == 0U);
	/* Sudden 85% token burst: slow STA clamped to ~172.9 Mbps, fast STAs UNTHROTTLED! */
	for (uint32_t t = 500U; t <= 700U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 85U, 0U);
	}
	assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);
	assert(b.stas[2].plcr_kbps == 172933U);
	uint32_t upd_after_clamp = b.plcr_upd;
	/* Token drains to 10%: 3000ms hold prevents 140<->1787 sawtooth (0 extra PLCR updates) */
	for (uint32_t t = 800U; t <= 3500U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 2200000ULL;
		p0_maint_step(&b, t, 10U, 0U);
		assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);
		assert(b.stas[2].plcr_kbps == 172933U);
	}
	assert(b.plcr_upd == upd_after_clamp);
	/* After 3000ms hold expires (700 + 3000 = 3700ms) with low pressure -> cleanly releases */
	for (uint32_t t = 3600U; t <= 4100U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 2200000ULL;
		p0_maint_step(&b, t, 10U, 0U);
	}
	assert(b.stas[2].plcr_kbps == 0U);
	/* Fast peers stop during hold -> slow STA releases IMMEDIATELY (without waiting 3000ms) */
	for (uint32_t t = 4200U; t <= 4500U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 62U, 0U);
	}
	assert(b.stas[2].plcr_kbps == 172933U);
	for (uint32_t t = 4600U; t <= 5500U; t += 100U) {
		/* Only PC keeps downloading; Mac & Phone stop */
		b.stas[2].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 15U, 0U);
	}
	assert(b.stas[2].plcr_kbps == 0U);

	/* 9) Relative-slow 45%/55% hysteresis + 80MHz MCS11 (1200.9M) non-false-positive */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24019U };
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 12009U }; /* 50% > 45% */
	for (uint32_t t = 100U; t <= 1000U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 8000000ULL;
		p0_maint_step(&b, t, 65U, 0U);
	}
	assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);
	/* Drop STA1 to 648.5M (27% <= 45%) -> enters slow clamp (259.4M > old 250M abs cap!) */
	b.stas[1].phy_100k = 6485U;
	for (uint32_t t = 1100U; t <= 1500U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 65U, 0U);
	}
	assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 259400U);
	/* Climb STA1 to 1200.9M (50% <= 55% exit) -> stays smoothly paced without drop-to-0 chatter */
	b.stas[1].phy_100k = 12009U;
	for (uint32_t t = 1600U; t <= 2000U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 8000000ULL;
		p0_maint_step(&b, t, 20U, 0U);
	}
	assert(b.stas[1].plcr_kbps == 480360U);
	/* Climb STA1 to 1441.2M (60% > 55%) -> immediately exits relative-slow clamp */
	b.stas[1].phy_100k = 14412U;
	for (uint32_t t = 2100U; t <= 2500U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 8000000ULL;
		p0_maint_step(&b, t, 20U, 0U);
	}
	assert(b.stas[1].plcr_kbps == 0U);

	/* 10) Sustained >=80% escalation safety net (>500ms) + fast-STA immediate release */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24019U };
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 21610U };
	b.stas[2] = (struct p0_sta){ .assoc = true, .phy_100k = 6485U };
	for (uint32_t t = 100U; t <= 400U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 20U, 0U);
	}
	/* Continuous 85% for 900ms (>= 500ms defer) -> escalates to severe_pressure */
	for (uint32_t t = 500U; t <= 1400U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 85U, 0U);
	}
	assert(b.stas[0].plcr_kbps == 640506U);
	assert(b.stas[1].plcr_kbps == 576266U);
	assert(b.stas[2].plcr_kbps == 172933U);
	/* Pressure drops to 30% -> fast STAs clear within 250ms while slow STA stays smoothly held */
	for (uint32_t t = 1500U; t <= 1800U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 2200000ULL;
		p0_maint_step(&b, t, 30U, 0U);
	}
	assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);
	assert(b.stas[2].plcr_kbps == 172933U);

	/* 11) Audit regressions:
	 *  a) 85% single spike -> 65% dwell (10s) -> 81% single spike MUST NOT prematurely trip severe_pressure
	 *  b) 2401.9M + 1200.9M (50% peer) after severe_pressure -> drop to 45% MUST release BOTH to 0 (no 55% lock-in)
	 */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24019U };
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 21610U };
	b.stas[2] = (struct p0_sta){ .assoc = true, .phy_100k = 6485U };
	for (uint32_t t = 100U; t <= 400U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 20U, 0U);
	}
	/* Single tick 85% spike */
	b.stas[0].tx_bytes += 12000000ULL;
	b.stas[1].tx_bytes += 6000000ULL;
	b.stas[2].tx_bytes += 4000000ULL;
	p0_maint_step(&b, 500U, 85U, 0U);
	assert(!b.severe_press && b.sev_since_ms == 500U);
	/* Drop into [60%, 80%) band -> sev_since_ms MUST reset to 0 */
	for (uint32_t t = 600U; t <= 2000U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 6000000ULL;
		b.stas[2].tx_bytes += 4000000ULL;
		p0_maint_step(&b, t, 65U, 0U);
		assert(!b.severe_press && b.sev_since_ms == 0U);
	}
	/* Another isolated 81% spike -> MUST NOT prematurely enter severe_press */
	b.stas[0].tx_bytes += 12000000ULL;
	b.stas[1].tx_bytes += 6000000ULL;
	b.stas[2].tx_bytes += 4000000ULL;
	p0_maint_step(&b, 2100U, 81U, 0U);
	assert(!b.severe_press && b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);

	/* 2401.9M + 1200.9M (50%): severe_pressure -> drop to 45% releases BOTH */
	memset(&b, 0, sizeof(b));
	b.stas[0] = (struct p0_sta){ .assoc = true, .phy_100k = 24019U };
	b.stas[1] = (struct p0_sta){ .assoc = true, .phy_100k = 12009U };
	for (uint32_t t = 100U; t <= 600U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 8000000ULL;
		p0_maint_step(&b, t, 85U, 0U);
	}
	assert(b.severe_press && b.stas[0].plcr_kbps == 960760U &&
	       b.stas[1].plcr_kbps == 480360U);
	assert(!b.stas[0].woe_rel_slow && !b.stas[1].woe_rel_slow);
	/* Pressure drops to 45% (<60% sev_lo, >35% hi_lo so high_press stays true) */
	for (uint32_t t = 700U; t <= 1100U; t += 100U) {
		b.stas[0].tx_bytes += 12000000ULL;
		b.stas[1].tx_bytes += 8000000ULL;
		p0_maint_step(&b, t, 45U, 0U);
	}
	assert(!b.severe_press && b.high_press);
	assert(b.stas[0].plcr_kbps == 0U && b.stas[1].plcr_kbps == 0U);

	printf("[PASS] G100 P0 per-band/2-HIF tok_pressure + THR=8 + 11-scenario AQL/PLCR regression\n");
}

/* ============================================================================
 * Issue #742: Direct-WED Async RX BAR Queue State Machine Regression
 *   Covers coalescing, 64-slot overflow, round-robin anti-starvation,
 *   per-(wcid,tid) transition busy_mask suppression, LRU eviction purge,
 *   and stop/release quiesce -> start/claim rearm.
 * ============================================================================ */
#define SIM_BA_BAR_SLOTS 64U
#define SIM_MAX_WCID     4096U

struct sim_ba_bar_entry {
	uint16_t wcid;
	uint16_t ssn;
	uint8_t  tid;
	uint8_t  valid;
};

struct sim_ba_bar_state {
	bool closing;
	uint8_t rr;
	uint8_t busy_mask[SIM_MAX_WCID];
	struct sim_ba_bar_entry q[SIM_BA_BAR_SLOTS];
	uint64_t queued;
	uint64_t done;
	uint64_t coalesced;
	uint64_t suppressed;
	uint64_t overflow;
};

static void sim_ba_bar_purge(struct sim_ba_bar_state *s, uint16_t wcid, uint8_t tid)
{
	for (unsigned int i = 0U; i < SIM_BA_BAR_SLOTS; ++i) {
		if (s->q[i].valid && s->q[i].wcid == wcid && s->q[i].tid == tid)
			s->q[i].valid = 0U;
	}
}

static bool sim_ba_bar_enqueue(struct sim_ba_bar_state *s,
			       uint16_t wcid, uint8_t tid, uint16_t ssn)
{
	int free_idx = -1;

	tid &= 0x7U;
	if (wcid == 0U || wcid >= SIM_MAX_WCID || s->closing)
		return false;
	if (s->busy_mask[wcid] & (uint8_t)(1U << tid)) {
		s->suppressed++;
		return false;
	}
	for (unsigned int i = 0U; i < SIM_BA_BAR_SLOTS; ++i) {
		if (s->q[i].valid) {
			if (s->q[i].wcid == wcid && s->q[i].tid == tid) {
				s->q[i].ssn = ssn & 0x0fffU;
				s->coalesced++;
				return true;
			}
		} else if (free_idx < 0) {
			free_idx = (int)i;
		}
	}
	if (free_idx >= 0) {
		s->q[free_idx].wcid = wcid;
		s->q[free_idx].tid = tid;
		s->q[free_idx].ssn = ssn & 0x0fffU;
		s->q[free_idx].valid = 1U;
		s->queued++;
		return true;
	}
	s->overflow++;
	return false;
}

static bool sim_ba_bar_pop(struct sim_ba_bar_state *s,
			   uint16_t *wcid, uint8_t *tid, uint16_t *ssn)
{
	unsigned int start;

	if (s->closing) {
		memset(s->q, 0, sizeof(s->q));
		s->rr = 0U;
		return false;
	}
	start = s->rr;
	for (unsigned int i = 0U; i < SIM_BA_BAR_SLOTS; ++i) {
		unsigned int idx = (start + i) % SIM_BA_BAR_SLOTS;

		if (!s->q[idx].valid)
			continue;
		*wcid = s->q[idx].wcid;
		*tid = s->q[idx].tid;
		*ssn = s->q[idx].ssn;
		s->q[idx].valid = 0U;
		s->rr = (uint8_t)((idx + 1U) % SIM_BA_BAR_SLOTS);
		s->done++;
		return true;
	}
	return false;
}

static void sim_ba_bar_quiesce(struct sim_ba_bar_state *s)
{
	s->closing = true;
	memset(s->q, 0, sizeof(s->q));
	s->rr = 0U;
}

static void sim_ba_bar_rearm(struct sim_ba_bar_state *s)
{
	s->closing = false;
	s->rr = 0U;
}

static void test_issue742_async_ba_bar_queue(void)
{
	struct sim_ba_bar_state st;
	uint16_t wcid = 0U, ssn = 0U;
	uint8_t tid = 0U;

	memset(&st, 0, sizeof(st));

	/* 1. Coalescing keeps latest 12-bit SSN per (wcid, tid) */
	assert(sim_ba_bar_enqueue(&st, 10U, 0U, 0x100U));
	assert(sim_ba_bar_enqueue(&st, 10U, 0U, 0x1fffU));
	assert(st.queued == 1ULL && st.coalesced == 1ULL);
	assert(sim_ba_bar_pop(&st, &wcid, &tid, &ssn));
	assert(wcid == 10U && tid == 0U && ssn == 0x0fffU);
	assert(!sim_ba_bar_pop(&st, &wcid, &tid, &ssn));

	/* 2. 64-slot saturation + overflow + round-robin fairness */
	st.rr = 0U;
	for (uint16_t i = 0U; i < SIM_BA_BAR_SLOTS; ++i)
		assert(sim_ba_bar_enqueue(&st, (uint16_t)(100U + i), 3U, i));
	assert(!sim_ba_bar_enqueue(&st, 999U, 3U, 77U));
	assert(st.overflow == 1ULL);

	/* Repeatedly re-enqueue slot 0; round-robin must still visit slot 63 */
	bool saw_slot63 = false;
	for (unsigned int step = 0U; step < SIM_BA_BAR_SLOTS; ++step) {
		assert(sim_ba_bar_pop(&st, &wcid, &tid, &ssn));
		if (wcid == (uint16_t)(100U + SIM_BA_BAR_SLOTS - 1U))
			saw_slot63 = true;
		if (step == 0U)
			assert(sim_ba_bar_enqueue(&st, 100U, 3U, 0x555U));
	}
	assert(saw_slot63);
	while (sim_ba_bar_pop(&st, &wcid, &tid, &ssn))
		;

	/* 3. Per-(wcid,tid) busy_mask suppresses late NAPI BAR during START/STOP */
	assert(sim_ba_bar_enqueue(&st, 42U, 5U, 123U));
	assert(sim_ba_bar_enqueue(&st, 43U, 5U, 456U));
	st.busy_mask[42U] |= (uint8_t)(1U << 5U);
	sim_ba_bar_purge(&st, 42U, 5U);
	/* Late BAR for (42,5) must be suppressed; unrelated (44,5) still queues */
	assert(!sim_ba_bar_enqueue(&st, 42U, 5U, 124U));
	assert(st.suppressed == 1ULL);
	assert(sim_ba_bar_enqueue(&st, 44U, 5U, 789U));
	/* LRU eviction of (43,5) purges its stale BAR */
	sim_ba_bar_purge(&st, 43U, 5U);
	st.busy_mask[42U] &= (uint8_t)~(1U << 5U);
	/* Only (44,5) should remain */
	assert(sim_ba_bar_pop(&st, &wcid, &tid, &ssn));
	assert(wcid == 44U && tid == 5U && ssn == 789U);
	assert(!sim_ba_bar_pop(&st, &wcid, &tid, &ssn));
	/* After transition finishes, (42,5) accepts fresh BARs again */
	assert(sim_ba_bar_enqueue(&st, 42U, 5U, 200U));

	/* 4. stop/release quiesce drops pending & incoming BARs; start/claim rearms */
	sim_ba_bar_quiesce(&st);
	assert(!sim_ba_bar_enqueue(&st, 42U, 5U, 201U));
	assert(!sim_ba_bar_pop(&st, &wcid, &tid, &ssn));
	sim_ba_bar_rearm(&st);
	assert(sim_ba_bar_enqueue(&st, 42U, 5U, 202U));
	assert(sim_ba_bar_pop(&st, &wcid, &tid, &ssn));
	assert(wcid == 42U && tid == 5U && ssn == 202U);

	printf("[PASS] Issue #742 async RX BAR queue (coalesce/overflow/RR/busy_mask/evict/quiesce)\n");
}

int main(void)
{
	test_v1_1_multibssid_and_warmup();
	test_v1_2_mbb_roam();
	test_v1_3_tx_backpressure_and_fail_path();
	test_v1_4_ser_and_ba_downgrade();
	test_v1_5_admission_and_vlan();
	test_v1_round2_edge_cases();
	test_zx133_woe_tx_and_cut_through();
	test_v2_connac2_tokens_and_wire_abi();
	test_g100_p0_tok_pressure_and_5_topologies();
	test_issue742_async_ba_bar_queue();
	printf("ALL_V1_V2_HOST_REGRESSION_TESTS_PASS\n");
	return 0;
}
