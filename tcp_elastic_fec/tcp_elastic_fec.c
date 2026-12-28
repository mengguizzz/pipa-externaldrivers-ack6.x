// SPDX-License-Identifier: GPL-2.0
/*
 * tcp_elastic_fec.c - Model-driven elastic TCP congestion control with
 *                     per-connection time-diversified Repetition-FEC
 *
 * Core engineering architecture:
 *  1. Committed-Retransmission & D-SACK Wire-Conservation + Little's Law:
 *     - Tracks committed retransmissions delta(tp->total_retrans) rather than
 *       speculative TCPCB_LOST markings (which RACK silently withdraws on
 *       out-of-order delivery without generating D-SACKs).
 *     - Cancels spurious reordering losses using excess D-SACKs (S > D) plus
 *       conservative Little's Law 1-RTT in-flight D-SACK pipeline lag.
 *     - Uses a statistically gated 1-in-10 un-duplicated sentinel probe to
 *       break phantom forward-loss loops on asymmetric reverse-ACK-drop links
 *       without starving low-rate interactive FEC on genuine lossy paths.
 *  2. Scale-Free Delivery-Rate Elastic State Machine:
 *     - Zero hardcoded link capacities: cold start derives from init_cwnd*MSS/RTT.
 *     - Marginal goodput efficiency (eta) & excess-loss policer detection
 *       guards shallow token-bucket policers from self-inflicted backfire.
 *     - Smooth ECN-CE reaction (zero-loss AQM compatibility) and standing-queue
 *       + true-loss competitive yield for CUBIC/BBR coexistence.
 *  3. Continuous Queueing-Residence CWND & Burst-Loss TSO Sizing:
 *     - CWND gain scales continuously as clamp(2.0 + 0.5*p/(1-p), 2.0, 4.5).
 *     - TSO burst capping bounds expected burst drop N*p <= 0.3.
 *  4. Closed-Form Binomial Repetition-FEC + Non-Uniform Geometric EDT Spacing:
 *     - Solves minimal r in {0,1,2} such that p^(1+r) <= eps for latency-critical
 *       segments (HoL retransmissions, connection start, sparse interactive,
 *       true interactive tails/FIN, and rate-limited SYN-ACKs).
 *     - Injects time-diversified copies (+0.75*dt, +2.5*dt) via NF_INET_POST_ROUTING
 *       into sch_fq orphan buckets (zero socket memory distortion, 100% rmmod-safe).
 *  5. 16-Stripe Lock Decaying Prefix Prior Cache (IPv4 /24, IPv6 /48).
 *
 * Kernel compatibility: Linux 4.19 LTS through 7.0+ (both mainline and
 * BBRv3-patched trees such as XanMod/CachyOS). Exact 100-byte private state
 * fits natively inside ICSK_CA_PRIV_SIZE (104 bytes on mainline Linux).
 */

#include <linux/module.h>
#include <linux/version.h>
#include <linux/kernel.h>
#include <linux/init.h>
#include <linux/jhash.h>
#include <linux/spinlock.h>
#include <linux/atomic.h>
#include <linux/math64.h>
#include <linux/overflow.h>
#include <linux/skbuff.h>
#include <linux/ip.h>
#include <linux/tcp.h>
#include <linux/inet_diag.h>
#include <net/tcp.h>
#include <net/dst.h>
#include <net/net_namespace.h>
#if IS_ENABLED(CONFIG_NETFILTER)
#include <linux/netfilter.h>
#include <linux/netfilter_ipv4.h>
#include <linux/netfilter_ipv6.h>
#endif
#if IS_ENABLED(CONFIG_IPV6)
#include <linux/ipv6.h>
#include <net/ipv6.h>
#endif

#if LINUX_VERSION_CODE < KERNEL_VERSION(4, 19, 0)
#error "tcp_elastic_fec requires Linux kernel >= 4.19 (needs tp->dsack_dups, tp->reord_seen, tp->tcp_mstamp, tp->delivered_ce)"
#endif

/*
 * Fallback feature detection when compiled outside Kbuild's header probe
 * (e.g., dropped directly into net/ipv4/ in-tree). When built via the
 * repository Kbuild/Makefile, EFEC_KBUILD_PROBED=1 is set and exact header
 * feature macros take precedence (accurately handling stable backports and
 * BBRv3-patched kernels).
 */
#ifndef EFEC_KBUILD_PROBED
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 10, 0)
#define EFEC_HAS_CONG_CONTROL_4ARG 1
#define EFEC_HAS_SKB_CLOCK_MONO 1
#elif LINUX_VERSION_CODE >= KERNEL_VERSION(5, 18, 0)
#define EFEC_HAS_SKB_SET_DELIVERY_BOOL 1
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(6, 1, 0)
#define EFEC_HAS_RS_DELIVERED_CE 1
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 10, 0)
#define EFEC_HAS_SYSFS_EMIT 1
#endif
#if LINUX_VERSION_CODE >= KERNEL_VERSION(5, 4, 0)
#define EFEC_HAS_NF_RESET_CT 1
#endif
#endif /* !EFEC_KBUILD_PROBED */

/* =========================================================================
 * Compatibility Helpers (Linux 4.19 .. 7.0+)
 * ========================================================================= */

#ifdef EFEC_HAS_SYSFS_EMIT
#define efec_sysfs_emit(buf, fmt, ...) sysfs_emit(buf, fmt, ##__VA_ARGS__)
#else
#define efec_sysfs_emit(buf, fmt, ...) scnprintf(buf, PAGE_SIZE, fmt, ##__VA_ARGS__)
#endif

#if IS_ENABLED(CONFIG_NETFILTER)
static inline void efec_reset_ct(struct sk_buff *skb)
{
#ifdef EFEC_HAS_NF_RESET_CT
	nf_reset_ct(skb);
#else
	nf_reset(skb);
#endif
}

static inline void efec_set_edt_ns(struct sk_buff *dup, u64 edt_ns)
{
	ktime_t kt = ns_to_ktime((s64)edt_ns);

#ifdef EFEC_HAS_SKB_CLOCK_MONO
	skb_set_delivery_time(dup, kt, SKB_CLOCK_MONOTONIC);
#elif defined(EFEC_HAS_SKB_SET_DELIVERY_BOOL)
	skb_set_delivery_time(dup, kt, true);
#else
	dup->tstamp = kt;
#endif
}
#endif

/* =========================================================================
 * Protocol-Scale Bounds (zero link-specific hardcoded bandwidths)
 * ========================================================================= */

#define EFEC_MIN_PACING_RATE     16384ULL       /* 131 Kbps numerical floor */
#define EFEC_MAX_PACING_RATE     12500000000ULL /* 100 Gbps numerical ceiling */
#define EFEC_BW_SHIFT            6              /* 64 B/s units: u32 -> 2.19 Tbps */

#define EFEC_LOSS_SLOTS          3              /* 3-second sliding conservation window */
#define EFEC_MIN_LOSS_SAMPLES    8              /* fast convergence for short flows */
#define EFEC_HINT_BLEND_SAMPLES  24             /* smooth fade-out of prefix prior */

#define EFEC_MIN_RTT_WIN_MS      10000U         /* 10s min_rtt re-anchor window */
#define EFEC_HINT_TTL_MS         120000U        /* 120s decaying prefix prior TTL */
#define EFEC_HINT_BUCKETS        256
#define EFEC_HINT_MASK           (EFEC_HINT_BUCKETS - 1)
#define EFEC_LOCK_STRIPES        16
#define EFEC_LOCK_MASK           (EFEC_LOCK_STRIPES - 1)

/* Target residual single-hop failure probabilities (permille) */
#define EFEC_EPS_CRITICAL_PM     40U            /* HoL, early conn, thin interactive */
#define EFEC_EPS_TAIL_PM         80U            /* true interactive tail / FIN / SYN-ACK */
#define EFEC_EPS_NONHOL_RTX_PM   220U           /* non-HoL bulk retransmissions */

/* Per-flow / per-prefix safety rate rails (packets per second) */
#define EFEC_SPARSE_DUP_CAP_SEC  100U
#define EFEC_HOL_DUP_CAP_SEC     160U
#define EFEC_RTX_DUP_CAP_SEC     60U
#define EFEC_SYNACK_CAP_SEC      24U            /* per-/24 anti-flood SYN-ACK dup cap */

enum efec_mode {
	EFEC_STARTUP = 0,
	EFEC_DRAIN   = 1,
	EFEC_CRUISE  = 2,
	EFEC_PROBE   = 3,
	EFEC_GUARD   = 4,
};

/* =========================================================================
 * Module Parameters (defaults are 100% self-sensing / zero-config)
 * ========================================================================= */

static bool dup_enable __read_mostly = true;
module_param(dup_enable, bool, 0644);
MODULE_PARM_DESC(dup_enable, "Enable adaptive time-diversified Repetition-FEC (default: 1)");

static bool hint_enable __read_mostly = true;
module_param(hint_enable, bool, 0644);
MODULE_PARM_DESC(hint_enable, "Enable per-prefix (/24, /48) decaying prior cache (default: 1)");

static u32 min_ack_rate __read_mostly = 35;   /* max 2.86x compensation when unguarded */
static u32 max_dup_copies __read_mostly = 2;
static u64 max_rate __read_mostly;            /* 0 = unlimited / fully automatic */
static u32 dup_delay_min_us __read_mostly = 2000;
static u32 dup_delay_max_us __read_mostly = 15000;

/* Live diagnostic counters */
static atomic64_t stat_active_flows   = ATOMIC64_INIT(0);
static atomic64_t stat_proactive_dups = ATOMIC64_INIT(0);
static atomic64_t stat_retrans_dups   = ATOMIC64_INIT(0);
static atomic64_t stat_synack_dups    = ATOMIC64_INIT(0);
static atomic64_t stat_guarded_events = ATOMIC64_INIT(0);
static atomic64_t stat_hint_hits      = ATOMIC64_INIT(0);
static atomic64_t stat_probe_ups      = ATOMIC64_INIT(0);
static atomic64_t stat_probe_gains    = ATOMIC64_INIT(0);
static atomic64_t stat_backfires      = ATOMIC64_INIT(0);
static atomic64_t stat_ecn_events     = ATOMIC64_INIT(0);

/* =========================================================================
 * Striped-Lock Per-Prefix Decaying Prior Cache (IPv4 /24, IPv6 /48)
 * ========================================================================= */

struct efec_hint_entry {
	u64 bw_bps;
	u32 updated_ms;
	u32 synack_win_ms;
	u32 key_v4;
	u16 key_v6[3];
	u16 loss_pm;
	u16 min_rtt_ms;
	u16 synack_cnt;
	u8  family;
	u8  valid;
};

static struct efec_hint_entry efec_hints[EFEC_HINT_BUCKETS];
static spinlock_t efec_hints_locks[EFEC_LOCK_STRIPES];

static inline u32 efec_now_ms(void)
{
	return jiffies_to_msecs(jiffies);
}

static inline u32 efec_elapsed_ms(u32 now_ms, u32 prev_ms)
{
	return (u32)(now_ms - prev_ms);
}

static inline u16 efec_elapsed_ms16(u16 now_ms, u16 prev_ms)
{
	return (u16)(now_ms - prev_ms);
}

static u32 efec_sock_prefix_bucket(const struct sock *sk, u8 *family,
				   u32 *v4, u16 v6[3])
{
	*family = 0;
	*v4 = 0;
	v6[0] = v6[1] = v6[2] = 0;

	if (sk->sk_family == AF_INET) {
		u32 pfx = (__force u32)sk->sk_daddr & (__force u32)htonl(0xffffff00U);

		if (!pfx || ((__force u32)sk->sk_daddr & (__force u32)htonl(0xff000000U)) ==
		    (__force u32)htonl(0x7f000000U))
			return EFEC_HINT_BUCKETS;
		*family = AF_INET;
		*v4 = pfx;
		return jhash_1word(pfx, 0x9e3779b9U) & EFEC_HINT_MASK;
	}
#if IS_ENABLED(CONFIG_IPV6)
	if (sk->sk_family == AF_INET6) {
		const struct in6_addr *daddr = &sk->sk_v6_daddr;

		if (ipv6_addr_loopback(daddr) || ipv6_addr_any(daddr))
			return EFEC_HINT_BUCKETS;
		if (ipv6_addr_v4mapped(daddr)) {
			u32 pfx = (__force u32)daddr->s6_addr32[3] &
				  (__force u32)htonl(0xffffff00U);
			if (!pfx || ((__force u32)daddr->s6_addr32[3] &
			    (__force u32)htonl(0xff000000U)) ==
			    (__force u32)htonl(0x7f000000U))
				return EFEC_HINT_BUCKETS;
			*family = AF_INET;
			*v4 = pfx;
			return jhash_1word(pfx, 0x9e3779b9U) & EFEC_HINT_MASK;
		}
		*family = AF_INET6;
		v6[0] = (__force u16)daddr->s6_addr16[0];
		v6[1] = (__force u16)daddr->s6_addr16[1];
		v6[2] = (__force u16)daddr->s6_addr16[2];
		return jhash_3words(v6[0], v6[1], v6[2], 0x9e3779b9U) & EFEC_HINT_MASK;
	}
#endif
	return EFEC_HINT_BUCKETS;
}

static bool efec_hint_matches(const struct efec_hint_entry *e, u8 family,
			      u32 v4, const u16 v6[3])
{
	if (!e->valid || e->family != family)
		return false;
	if (family == AF_INET)
		return e->key_v4 == v4;
	return e->key_v6[0] == v6[0] && e->key_v6[1] == v6[1] &&
	       e->key_v6[2] == v6[2];
}

#if IS_ENABLED(CONFIG_NETFILTER)
/* Rate-limited SYN-ACK prefix lookup with RTT hint */
static bool efec_hint_synack_v4(__be32 daddr, u16 *loss_out, u16 *rtt_ms_out)
{
	u32 pfx = (__force u32)daddr & (__force u32)htonl(0xffffff00U);
	u32 idx, now_ms, age_ms;
	unsigned long flags;
	struct efec_hint_entry *e;
	bool ok = false;

	if (!READ_ONCE(hint_enable) || !pfx ||
	    ((__force u32)daddr & (__force u32)htonl(0xff000000U)) ==
	    (__force u32)htonl(0x7f000000U))
		return false;

	idx = jhash_1word(pfx, 0x9e3779b9U) & EFEC_HINT_MASK;
	now_ms = efec_now_ms();
	spin_lock_irqsave(&efec_hints_locks[idx & EFEC_LOCK_MASK], flags);
	e = &efec_hints[idx];
	if (e->valid && e->family == AF_INET && e->key_v4 == pfx) {
		age_ms = efec_elapsed_ms(now_ms, e->updated_ms);
		if (age_ms < EFEC_HINT_TTL_MS) {
			if (efec_elapsed_ms(now_ms, e->synack_win_ms) >= 1000U) {
				e->synack_win_ms = now_ms;
				e->synack_cnt = 0;
			}
			if (e->synack_cnt < EFEC_SYNACK_CAP_SEC) {
				u32 weight = EFEC_HINT_TTL_MS - age_ms;

				*loss_out = (u16)div_u64((u64)e->loss_pm * weight,
							 EFEC_HINT_TTL_MS);
				*rtt_ms_out = e->min_rtt_ms;
				e->synack_cnt++;
				ok = true;
			}
		}
	}
	spin_unlock_irqrestore(&efec_hints_locks[idx & EFEC_LOCK_MASK], flags);
	return ok;
}

#if IS_ENABLED(CONFIG_IPV6)
static bool efec_hint_synack_v6(const struct in6_addr *daddr,
				u16 *loss_out, u16 *rtt_ms_out)
{
	u16 v6[3];
	u32 idx, now_ms, age_ms;
	unsigned long flags;
	struct efec_hint_entry *e;
	bool ok = false;

	if (!READ_ONCE(hint_enable) || ipv6_addr_loopback(daddr) ||
	    ipv6_addr_any(daddr))
		return false;
	if (ipv6_addr_v4mapped(daddr))
		return efec_hint_synack_v4(daddr->s6_addr32[3], loss_out, rtt_ms_out);

	v6[0] = (__force u16)daddr->s6_addr16[0];
	v6[1] = (__force u16)daddr->s6_addr16[1];
	v6[2] = (__force u16)daddr->s6_addr16[2];
	idx = jhash_3words(v6[0], v6[1], v6[2], 0x9e3779b9U) & EFEC_HINT_MASK;
	now_ms = efec_now_ms();

	spin_lock_irqsave(&efec_hints_locks[idx & EFEC_LOCK_MASK], flags);
	e = &efec_hints[idx];
	if (e->valid && e->family == AF_INET6 &&
	    e->key_v6[0] == v6[0] && e->key_v6[1] == v6[1] &&
	    e->key_v6[2] == v6[2]) {
		age_ms = efec_elapsed_ms(now_ms, e->updated_ms);
		if (age_ms < EFEC_HINT_TTL_MS) {
			if (efec_elapsed_ms(now_ms, e->synack_win_ms) >= 1000U) {
				e->synack_win_ms = now_ms;
				e->synack_cnt = 0;
			}
			if (e->synack_cnt < EFEC_SYNACK_CAP_SEC) {
				u32 weight = EFEC_HINT_TTL_MS - age_ms;

				*loss_out = (u16)div_u64((u64)e->loss_pm * weight,
							 EFEC_HINT_TTL_MS);
				*rtt_ms_out = e->min_rtt_ms;
				e->synack_cnt++;
				ok = true;
			}
		}
	}
	spin_unlock_irqrestore(&efec_hints_locks[idx & EFEC_LOCK_MASK], flags);
	return ok;
}
#endif
#endif /* CONFIG_NETFILTER */

static bool efec_hint_lookup(const struct sock *sk, u64 *bw_out, u16 *loss_out)
{
	u8 family;
	u32 v4, idx, age_ms;
	u16 v6[3];
	unsigned long flags;
	bool hit = false;

	if (!READ_ONCE(hint_enable))
		return false;

	idx = efec_sock_prefix_bucket(sk, &family, &v4, v6);
	if (idx >= EFEC_HINT_BUCKETS)
		return false;

	spin_lock_irqsave(&efec_hints_locks[idx & EFEC_LOCK_MASK], flags);
	if (efec_hint_matches(&efec_hints[idx], family, v4, v6)) {
		age_ms = efec_elapsed_ms(efec_now_ms(), efec_hints[idx].updated_ms);
		if (age_ms < EFEC_HINT_TTL_MS) {
			u32 weight = EFEC_HINT_TTL_MS - age_ms;

			*loss_out = (u16)div_u64((u64)efec_hints[idx].loss_pm * weight,
						 EFEC_HINT_TTL_MS);
			*bw_out = div_u64(efec_hints[idx].bw_bps * weight, EFEC_HINT_TTL_MS);
			hit = true;
		} else {
			efec_hints[idx].valid = 0;
		}
	}
	spin_unlock_irqrestore(&efec_hints_locks[idx & EFEC_LOCK_MASK], flags);

	if (hit)
		atomic64_inc(&stat_hint_hits);
	return hit;
}

static void efec_hint_update(const struct sock *sk, u64 bw_bps,
			     u16 loss_pm, u16 min_rtt_ms)
{
	u8 family;
	u32 v4, idx, now_ms;
	u16 v6[3];
	unsigned long flags;
	struct efec_hint_entry *e;

	if (!READ_ONCE(hint_enable))
		return;

	idx = efec_sock_prefix_bucket(sk, &family, &v4, v6);
	if (idx >= EFEC_HINT_BUCKETS)
		return;

	now_ms = efec_now_ms();
	spin_lock_irqsave(&efec_hints_locks[idx & EFEC_LOCK_MASK], flags);
	e = &efec_hints[idx];
	if (efec_hint_matches(e, family, v4, v6) &&
	    efec_elapsed_ms(now_ms, e->updated_ms) < EFEC_HINT_TTL_MS) {
		e->loss_pm = (u16)((e->loss_pm * 3U + loss_pm) >> 2);
		if (bw_bps > 0) {
			if (e->bw_bps > 0)
				e->bw_bps = (e->bw_bps * 3ULL + bw_bps) >> 2;
			else
				e->bw_bps = bw_bps;
		}
		if (min_rtt_ms > 0)
			e->min_rtt_ms = e->min_rtt_ms ?
					(u16)((e->min_rtt_ms * 3U + min_rtt_ms) >> 2) :
					min_rtt_ms;
		e->updated_ms = now_ms;
	} else {
		e->family = family;
		e->key_v4 = v4;
		e->key_v6[0] = v6[0];
		e->key_v6[1] = v6[1];
		e->key_v6[2] = v6[2];
		e->loss_pm = loss_pm;
		e->bw_bps = bw_bps;
		e->min_rtt_ms = min_rtt_ms;
		e->synack_win_ms = now_ms;
		e->synack_cnt = 0;
		e->updated_ms = now_ms;
		e->valid = 1;
	}
	spin_unlock_irqrestore(&efec_hints_locks[idx & EFEC_LOCK_MASK], flags);
}

/* =========================================================================
 * Per-Connection Private State (exact 100 bytes <= 104B ICSK_CA_PRIV_SIZE)
 * ========================================================================= */

struct efec_slot {
	u32 acked;
	u16 sec;
	u16 losses;
	u16 dups;
	u16 dsacks;
}; /* 12 bytes */

struct efec {
	u32 btl_bw64;              /* current epoch peak delivery rate (64 B/s) */
	u32 btl_bw_prev64;         /* previous epoch peak delivery rate (64 B/s) */
	u32 probe_base_bw64;       /* baseline est_bw at PROBE/STARTUP step */
	u32 min_rtt_us;            /* tracked propagation min_rtt (us) */
	u32 last_dup_seq;          /* dedup guard against <5ms re-duplication */
	u32 round_start_delivered; /* packet-timed RTT round boundary */

	u16 bw_epoch_ms;           /* 16-bit ms (1s..5s window) */
	u16 state_ts_ms;           /* 16-bit ms (0.08s..3.5s state timer) */
	u16 min_rtt_ts_ms;         /* 16-bit ms (10s min_rtt window) */
	u16 hint_sync_ms;          /* 16-bit ms (4s hint refresh) */
	u16 last_dup_ms;           /* 16-bit ms (<5ms dedup guard) */
	u16 dup_win_ms;            /* 16-bit ms (1s dup budget reset) */
	u16 last_dsack_dups;       /* low 16 bits of tp->dsack_dups */
	u16 last_total_retrans;    /* low 16 bits of tp->total_retrans */
	u16 last_delivered_ce;     /* low 16 bits of tp->delivered_ce (<6.1 fallback) */
	u16 last_snd_wnd_kb;       /* tp->snd_wnd >> 10 for active rwnd growth check */
	u16 loss_pm;               /* smoothed pre-FEC wire loss (permille) */
	u16 probe_base_loss_pm;    /* loss_pm snapshot before PROBE */
	u16 hint_loss_pm;          /* initial decaying prefix prior */

	u8  dup_proactive_win;     /* proactive dups in current 1s window (0..100) */
	u8  dup_rtx_win;           /* non-HoL retrans dups in current 1s window (0..60) */
	u8  dup_hol_win;           /* HoL retrans dups in current 1s window (0..160) */
	u8  mode;                  /* enum efec_mode */
	u8  guarded;               /* 1 when policer/bloat guard active */
	u8  backfire_streak;
	u8  startup_full_cnt;
	u8  probe_rounds;
	u8  rtt_inflated_cnt;
	u8  sparse_score;          /* 0..10 interactive/sparse hysteresis */
	u8  guard_base_loss_pct;   /* pre-probe baseline loss % during GUARD */
	u8  sentinel_seq;          /* modulo counter for 1-in-10 un-duplicated sentinel */
	u8  ce_pct;                /* smoothed ECN-CE ratio (0..100%) */
	u8  initialized;           /* 1 after efec_init(); guards pre-6.13 uninit release() */

	struct efec_slot slots[EFEC_LOSS_SLOTS]; /* 36 bytes -> total 100 bytes */
};

static struct tcp_congestion_ops tcp_elastic_fec_ops;

/* =========================================================================
 * Analytical Helpers: Exact Conservation, Binomial Solver, Scale-Free Init
 * ========================================================================= */

static inline u32 efec_bw_pack(u64 bps)
{
	u64 v = (bps + ((1ULL << EFEC_BW_SHIFT) - 1ULL)) >> EFEC_BW_SHIFT;

	return (u32)min_t(u64, v, U32_MAX);
}

static inline u64 efec_bw_unpack(u32 v)
{
	return (u64)v << EFEC_BW_SHIFT;
}

static inline u32 efec_sat_add32(u32 a, u32 b)
{
	u32 res;

	return check_add_overflow(a, b, &res) ? U32_MAX : res;
}

static inline u16 efec_sat_add16(u16 a, u32 b)
{
	u32 sum = (u32)a + b;

	return (sum > U16_MAX) ? U16_MAX : (u16)sum;
}

static inline u16 efec_sock_sec16(const struct tcp_sock *tp)
{
	return (u16)div_u64(tp->tcp_mstamp, USEC_PER_SEC);
}

static struct efec_slot *efec_get_slot(struct efec *ca, u16 sec)
{
	struct efec_slot *s = &ca->slots[sec % EFEC_LOSS_SLOTS];

	if (s->sec != sec) {
		if ((s16)(sec - s->sec) > 0 ||
		    (!s->sec && !s->acked && !s->losses && !s->dups && !s->dsacks)) {
			s->sec = sec;
			s->acked = 0;
			s->losses = 0;
			s->dups = 0;
			s->dsacks = 0;
		} else {
			return NULL;
		}
	}
	return s;
}

static void efec_account_pkts(struct efec *ca, u16 sec,
			      u32 acked, u32 losses, u32 dups, u32 dsacks)
{
	struct efec_slot *s = efec_get_slot(ca, sec);

	if (!s)
		return;
	if (acked)
		s->acked = efec_sat_add32(s->acked, acked);
	if (losses)
		s->losses = efec_sat_add16(s->losses, losses);
	if (dups)
		s->dups = efec_sat_add16(s->dups, dups);
	if (dsacks)
		s->dsacks = efec_sat_add16(s->dsacks, dsacks);
}

/*
 * Model 1 (Exact Committed-Retransmission & D-SACK Wire Conservation):
 *  - When S > D: excess D-SACKs prove spurious TCP retransmissions caused by
 *    reordering (e.g. ECMP). Subtract (S - D) plus conservative Little's Law
 *    1-RTT in-flight D-SACK pipeline lag: (S - D) * RTT / T_win.
 *  - When D > S: un-DSACKed proactive copies indicate pre-FEC wire drops.
 *    If zero committed retransmissions occur over >= 40 acked packets (or >= 40
 *    lifetime packets with total_retrans == 0, covering 4+ un-duplicated
 *    sentinels), attenuate D-S inference to 0.125x to break phantom forward
 *    loss loops on asymmetric reverse-only ACK-drop paths.
 */
static u16 efec_effective_loss_pm(const struct efec *ca,
				  const struct tcp_sock *tp)
{
	u16 sec = efec_sock_sec16(tp);
	u64 acked = 0, losses = 0, dups = 0, dsacks = 0;
	u64 eff_losses, wire_total, wire_lost, tcp_total;
	u32 active_slots = 0;
	u16 raw_pm;
	int i;

	for (i = 0; i < EFEC_LOSS_SLOTS; i++) {
		const struct efec_slot *s = &ca->slots[i];

		if (s->acked || s->losses || s->dups || s->dsacks) {
			if ((u16)(sec - s->sec) < EFEC_LOSS_SLOTS) {
				acked  += s->acked;
				losses += s->losses;
				dups   += s->dups;
				dsacks += s->dsacks;
				active_slots++;
			}
		}
	}

	tcp_total = acked + losses;
	if (tcp_total == 0)
		return ca->hint_loss_pm;

	if (dsacks > dups) {
		u64 spurious = dsacks - dups;
		u32 srtt_ms = (tp->srtt_us >> 3) / USEC_PER_MSEC;
		u32 win_ms = max_t(u32, active_slots * 1000U, 1000U);
		u64 in_flight = min_t(u64, div_u64(spurious * srtt_ms, win_ms),
				      spurious >> 1);
		u64 total_spurious = spurious + in_flight;

		eff_losses = (losses > total_spurious) ? (losses - total_spurious) : 0ULL;
	} else {
		eff_losses = losses;
	}

	if (tcp_is_sack(tp) && dups > 0 && dups > dsacks + 2ULL) {
		u64 unacked_dups = dups - dsacks - 2ULL;
		u64 inferred_drops;

		if (eff_losses == 0 && dups >= 12ULL &&
		    (acked >= 40ULL || (tp->delivered >= 40U && tp->total_retrans == 0)))
			inferred_drops = unacked_dups >> 3;           /* 0.125x */
		else
			inferred_drops = (unacked_dups * 3ULL) >> 2;  /* 0.75x */

		wire_total = tcp_total + dups;
		wire_lost  = eff_losses + inferred_drops;
	} else {
		wire_total = acked + eff_losses;
		wire_lost  = eff_losses;
	}

	if (wire_total == 0)
		return 0;

	raw_pm = (u16)min_t(u64, div64_u64(wire_lost * 1000ULL, wire_total), 950ULL);

	if (tcp_total < EFEC_MIN_LOSS_SAMPLES) {
		if (eff_losses > 0)
			return max_t(u16, min_t(u16, raw_pm, 450U), ca->hint_loss_pm);
		if (ca->hint_loss_pm) {
			u64 rem = EFEC_HINT_BLEND_SAMPLES - tcp_total;

			return (u16)div64_u64((u64)raw_pm * tcp_total +
					      (u64)ca->hint_loss_pm * rem,
					      EFEC_HINT_BLEND_SAMPLES);
		}
		return 0;
	}

	if (tcp_total < EFEC_HINT_BLEND_SAMPLES && ca->hint_loss_pm) {
		u64 rem = EFEC_HINT_BLEND_SAMPLES - tcp_total;

		return (u16)div64_u64((u64)raw_pm * tcp_total +
				      (u64)ca->hint_loss_pm * rem,
				      EFEC_HINT_BLEND_SAMPLES);
	}

	return raw_pm;
}

#if IS_ENABLED(CONFIG_NETFILTER)
/* Model 6: Closed-form binomial Repetition-FEC solver (minimal r: p^(1+r) <= eps) */
static inline u32 efec_copies_for_target(u16 p_pm, u16 eps_pm, u32 max_c)
{
	if (!max_c || p_pm <= eps_pm)
		return 0;
	if (max_c >= 2 && (u32)p_pm * (u32)p_pm > (u32)eps_pm * 1000U)
		return 2;
	return 1;
}
#endif

static inline u64 efec_est_bw(const struct efec *ca)
{
	return efec_bw_unpack(max(ca->btl_bw64, ca->btl_bw_prev64));
}

static inline u32 efec_rtt_us(const struct efec *ca,
			      const struct tcp_sock *tp)
{
	u32 srtt = tp->srtt_us >> 3;
	u32 mrtt = ca->min_rtt_us ? ca->min_rtt_us : tcp_min_rtt(tp);

	if (mrtt && mrtt != ~0U && srtt)
		return min_t(u32, srtt, mrtt * 2U);
	if (srtt)
		return srtt;
	if (mrtt && mrtt != ~0U)
		return mrtt;
	return 50000U;
}

/* Model 2: Scale-invariant cold start from init_cwnd * MSS / RTT */
static u64 efec_scale_free_init_bw(const struct efec *ca,
				   const struct tcp_sock *tp)
{
	u32 mss = max_t(u32, tp->mss_cache, 536U);
	u32 rtt = max_t(u32, efec_rtt_us(ca, tp), 200U);
	u64 init_bytes = (u64)max_t(u32, tp->snd_cwnd, 10U) * mss;

	return max_t(u64, mul_u64_u32_div(init_bytes, USEC_PER_SEC, rtt),
		     EFEC_MIN_PACING_RATE);
}

static u64 efec_apply_rate_cap(const struct sock *sk, u64 rate)
{
	u64 cap = READ_ONCE(max_rate);
	unsigned long sk_cap = READ_ONCE(sk->sk_max_pacing_rate);

	rate = clamp_t(u64, rate, EFEC_MIN_PACING_RATE, EFEC_MAX_PACING_RATE);
	if (cap >= EFEC_MIN_PACING_RATE)
		rate = min(rate, cap);
	if (sk_cap && sk_cap != ~0UL)
		rate = min_t(u64, rate, (u64)sk_cap);
	return rate;
}

static inline void efec_write_pacing_rate(struct sock *sk, u64 rate)
{
	WRITE_ONCE(sk->sk_pacing_rate,
		   (unsigned long)min_t(u64, rate, (u64)ULONG_MAX));
}

/* =========================================================================
 * Congestion Control Callbacks
 * ========================================================================= */

static void efec_init(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct efec *ca = inet_csk_ca(sk);
	u64 bw_hint = 0;
	u16 loss_hint = 0;
	u16 now_ms16 = (u16)efec_now_ms();
	u64 init_rate;

	memset(ca, 0, sizeof(*ca));
	tp->snd_ssthresh = TCP_INFINITE_SSTHRESH;

	ca->mode = EFEC_STARTUP;
	ca->bw_epoch_ms = now_ms16;
	ca->state_ts_ms = now_ms16;
	ca->min_rtt_ts_ms = now_ms16;
	ca->dup_win_ms = now_ms16;
	ca->hint_sync_ms = now_ms16;
	ca->round_start_delivered = tp->delivered;
	ca->last_dsack_dups = (u16)READ_ONCE(tp->dsack_dups);
	ca->last_total_retrans = (u16)READ_ONCE(tp->total_retrans);
	ca->last_delivered_ce = (u16)READ_ONCE(tp->delivered_ce);
	ca->last_snd_wnd_kb = (u16)min_t(u32, tp->snd_wnd >> 10, U16_MAX);
	ca->sparse_score = 6;

	if (tp->srtt_us)
		ca->min_rtt_us = tp->srtt_us >> 3;

	init_rate = efec_scale_free_init_bw(ca, tp);

	if (efec_hint_lookup(sk, &bw_hint, &loss_hint)) {
		ca->hint_loss_pm = loss_hint;
		ca->loss_pm = loss_hint;
		if (bw_hint > init_rate) {
			init_rate = bw_hint >> 1;
			ca->btl_bw_prev64 = efec_bw_pack(init_rate >> 1);
		}
	}

	if (tp->total_retrans > 0) {
		ca->hint_loss_pm = max_t(u16, ca->hint_loss_pm, 150U);
		ca->loss_pm = max_t(u16, ca->loss_pm, 150U);
	}

	init_rate = efec_apply_rate_cap(sk, init_rate);

	cmpxchg(&sk->sk_pacing_status, SK_PACING_NONE, SK_PACING_NEEDED);
	efec_write_pacing_rate(sk, init_rate);

	ca->initialized = 1;
	atomic64_inc(&stat_active_flows);
}

static void efec_release(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct efec *ca = inet_csk_ca(sk);
	u64 bw;

	/* Linux < 6.13 invokes ca_ops->release() in tcp_cleanup_congestion_control()
	 * even if init() was never called (e.g. failed connect() or closed LISTEN).
	 */
	if (!ca->initialized)
		return;
	ca->initialized = 0;

	bw = efec_est_bw(ca);
	if (tp->delivered >= EFEC_MIN_LOSS_SAMPLES) {
		u16 loss_pm = efec_effective_loss_pm(ca, tp);
		u64 bw_for_hint = (ca->sparse_score < 5 && tp->delivered >= 64) ? bw : 0;
		u16 mrtt_ms = (u16)min_t(u32, ca->min_rtt_us / USEC_PER_MSEC, U16_MAX);

		efec_hint_update(sk, bw_for_hint, loss_pm, mrtt_ms);
	}

	atomic64_dec(&stat_active_flows);
}

static void efec_update_min_rtt(struct efec *ca, const struct tcp_sock *tp,
				const struct rate_sample *rs, u16 now_ms16)
{
	u32 srtt = tp->srtt_us >> 3;
	u32 sample_rtt = 0;

	if (rs->rtt_us > 0)
		sample_rtt = (u32)min_t(long, rs->rtt_us, (long)U32_MAX);
	else if (srtt)
		sample_rtt = srtt;

	if (!sample_rtt)
		return;

	/* Ignore bimodal ECMP reordering shortcut outliers (< 65% of srtt) when
	 * heavy packet reordering is actively observed so min_rtt tracks the
	 * primary propagation path rather than isolated early-arriving packets.
	 */
	if (tp->reord_seen > 8U && srtt && sample_rtt < div_u64((u64)srtt * 65ULL, 100ULL))
		return;

	if (!ca->min_rtt_us || sample_rtt <= ca->min_rtt_us) {
		ca->min_rtt_us = sample_rtt;
		ca->min_rtt_ts_ms = now_ms16;
	} else if (efec_elapsed_ms16(now_ms16, ca->min_rtt_ts_ms) >= EFEC_MIN_RTT_WIN_MS) {
		ca->min_rtt_us = sample_rtt;
		ca->min_rtt_ts_ms = now_ms16;
	}
}

static void efec_update_bw(struct efec *ca, const struct tcp_sock *tp,
			   const struct rate_sample *rs, u16 now_ms16, u64 *dr_out)
{
	u32 mss = max_t(u32, tp->mss_cache, 1U);
	u64 bytes, dr = 0;
	u32 dr64, epoch_ms;

	*dr_out = 0;
	if (rs->delivered <= 0 || rs->interval_us <= 0)
		return;

	bytes = (u64)rs->delivered * mss;
	if ((u64)rs->interval_us <= U32_MAX)
		dr = mul_u64_u32_div(bytes, USEC_PER_SEC, (u32)rs->interval_us);
	else
		dr = div64_u64(bytes, max_t(u64, div_u64(rs->interval_us, USEC_PER_SEC), 1ULL));

	dr = min_t(u64, dr, EFEC_MAX_PACING_RATE);

	/* Reject tiny sub-RTT ACK-compression spikes on small bursts */
	if (ca->min_rtt_us > 4000U &&
	    rs->interval_us < (long)(ca->min_rtt_us >> 3) &&
	    rs->delivered < 4)
		return;

	*dr_out = dr;
	dr64 = efec_bw_pack(dr);

	if (rs->is_app_limited && dr64 < ca->btl_bw64)
		return;

	/* RTT-scaled 2-epoch windowed max filter (16 RTTs, 1s..5s) */
	epoch_ms = clamp_t(u32, (ca->min_rtt_us / USEC_PER_MSEC) * 16U,
			   1000U, 5000U);

	if (ca->mode != EFEC_PROBE &&
	    efec_elapsed_ms16(now_ms16, ca->bw_epoch_ms) >= epoch_ms) {
		ca->btl_bw_prev64 = ca->btl_bw64;
		ca->btl_bw64 = dr64;
		ca->bw_epoch_ms = now_ms16;
	} else if (dr64 > ca->btl_bw64) {
		ca->btl_bw64 = dr64;
	}
}

static void efec_update_ecn(struct efec *ca, const struct tcp_sock *tp,
			    const struct rate_sample *rs)
{
	u32 ce_now = 0;
#ifdef EFEC_HAS_RS_DELIVERED_CE
	u32 ce_delta = (rs->delivered_ce > 0) ? (u32)rs->delivered_ce : 0U;
#else
	u32 ce_total = READ_ONCE(tp->delivered_ce);
	u32 ce_delta = (u16)(ce_total - ca->last_delivered_ce);

	ca->last_delivered_ce = (u16)ce_total;
#endif

	if (rs->delivered <= 0)
		return;
	if (ce_delta > 0) {
		ce_now = (u32)min_t(u64,
				    div64_u64((u64)ce_delta * 100ULL,
					      (u64)rs->delivered),
				    100ULL);
		atomic64_inc(&stat_ecn_events);
	}
	/* Fast rise on ECN CE, smooth decay when clean */
	if (ce_now > ca->ce_pct)
		ca->ce_pct = (u8)((ca->ce_pct + ce_now) >> 1);
	else
		ca->ce_pct = (u8)((ca->ce_pct * 3U + ce_now) >> 2);
}

static void efec_update_sparse_score(struct efec *ca,
				     const struct tcp_sock *tp,
				     const struct rate_sample *rs)
{
	bool is_sparse_now = rs->is_app_limited || tp->packets_out <= 6;

	if (is_sparse_now) {
		if (ca->sparse_score < 10)
			ca->sparse_score++;
	} else {
		if (ca->sparse_score >= 2)
			ca->sparse_score -= 2;
		else
			ca->sparse_score = 0;
	}
}

/* Scale-free 3-sigma deep-buffer queuing delay detector:
 * Requires srtt - min_rtt to exceed 3*rttvar (distinguishes steady standing
 * queues from bimodal ECMP reordering jitter).
 */
static bool efec_rtt_is_inflated(const struct efec *ca,
				 const struct tcp_sock *tp)
{
	u32 srtt = tp->srtt_us >> 3;
	u32 rttvar = tp->mdev_us >> 2;
	u32 mrtt = ca->min_rtt_us;
	u32 margin;

	if (!srtt || !mrtt)
		return false;

	margin = max3(mrtt >> 2, rttvar * 3U, 10000U);
	return srtt > mrtt + margin;
}

static void efec_enter_guard(struct efec *ca, u64 safe_bw,
			     u16 base_loss_pm, u16 now_ms16)
{
	u32 clamped64 = efec_bw_pack(max_t(u64, safe_bw, EFEC_MIN_PACING_RATE));

	ca->mode = EFEC_GUARD;
	ca->guarded = 1;
	ca->state_ts_ms = now_ms16;
	ca->btl_bw64 = clamped64;
	ca->btl_bw_prev64 = clamped64;
	ca->bw_epoch_ms = now_ms16;
	ca->guard_base_loss_pct = (u8)min_t(u16, base_loss_pm / 10U, 65U);
	atomic64_inc(&stat_guarded_events);
}

/* Model 3: Effective-Window Startup, ECN/Queue Coexistence Yield & Policer Elasticity */
static void efec_advance_state_machine(struct sock *sk,
				       const struct rate_sample *rs,
				       u64 dr, u16 now_ms16)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct efec *ca = inet_csk_ca(sk);
	bool round_done = false;
	u64 est_bw = efec_est_bw(ca);
	u64 probe_base_bw = efec_bw_unpack(ca->probe_base_bw64);
	u32 mrtt_ms = max_t(u32, ca->min_rtt_us / USEC_PER_MSEC, 2U);
	u32 mss = max_t(u32, tp->mss_cache, 536U);
	bool ecn_congested = ca->ce_pct >= 5U;

	if (rs->delivered > 0 &&
	    !before(rs->prior_delivered, ca->round_start_delivered)) {
		round_done = true;
		ca->round_start_delivered = tp->delivered;

		if (efec_rtt_is_inflated(ca, tp)) {
			if (ca->rtt_inflated_cnt < 16)
				ca->rtt_inflated_cnt++;
		} else {
			ca->rtt_inflated_cnt = 0;
		}
	}

	switch (ca->mode) {
	case EFEC_STARTUP: {
		u8 full_thresh = (ca->loss_pm >= 100) ? 4 : 3;
		u32 rwnd_pkts, eff_wnd;
		u16 wnd_kb;
		bool pipe_active, rwnd_growing;

		if (!round_done)
			break;

		/* Immediate exit on ECN AQM marking or deep-buffer bloat */
		if ((ecn_congested || ca->rtt_inflated_cnt >= 2) && est_bw > 0) {
			ca->guarded = 1;
			ca->mode = EFEC_DRAIN;
			ca->state_ts_ms = now_ms16;
			ca->startup_full_cnt = 0;
			break;
		}

		wnd_kb = (u16)min_t(u32, tp->snd_wnd >> 10, U16_MAX);
		if (rs->is_app_limited) {
			ca->last_snd_wnd_kb = wnd_kb;
			break;
		}

		rwnd_growing = wnd_kb > ca->last_snd_wnd_kb +
			       max_t(u16, ca->last_snd_wnd_kb >> 3, 1U);
		ca->last_snd_wnd_kb = wnd_kb;

		rwnd_pkts = max_t(u32, tp->snd_wnd / mss, 4U);
		eff_wnd = min(tp->snd_cwnd, rwnd_pkts);
		pipe_active = max(tp->packets_out, rs->prior_in_flight) >= (eff_wnd >> 1);

		if ((est_bw > 0 &&
		     est_bw >= probe_base_bw + (probe_base_bw >> 2)) ||
		    rwnd_growing) {
			if (est_bw > probe_base_bw)
				ca->probe_base_bw64 = efec_bw_pack(est_bw);
			ca->probe_base_loss_pm = ca->loss_pm;
			ca->startup_full_cnt = 0;
		} else if (tp->delivered >= 24 && pipe_active) {
			u32 policer_dp = max_t(u32, (1000U - ca->probe_base_loss_pm) / 5U, 80U);

			if (tp->delivered >= 64 &&
			    probe_base_bw > 0 &&
			    est_bw < probe_base_bw + (probe_base_bw >> 4) &&
			    ca->loss_pm >= ca->probe_base_loss_pm + policer_dp) {
				ca->backfire_streak++;
				if (ca->backfire_streak >= 2) {
					atomic64_inc(&stat_backfires);
					efec_enter_guard(ca, max(est_bw, probe_base_bw),
							 ca->probe_base_loss_pm, now_ms16);
					break;
				}
			}
			ca->startup_full_cnt++;
			if (ca->startup_full_cnt >= full_thresh && est_bw > 0) {
				ca->mode = EFEC_DRAIN;
				ca->state_ts_ms = now_ms16;
				ca->startup_full_cnt = 0;
			}
		}
		break;
	}

	case EFEC_DRAIN: {
		u64 bdp_pkts = div_u64(mul_u64_u32_div(est_bw,
						       efec_rtt_us(ca, tp),
						       USEC_PER_SEC),
				       mss);
		bool drain_timeout = efec_elapsed_ms16(now_ms16, ca->state_ts_ms) >=
				     max(mrtt_ms * 3U, 80U);

		if ((!efec_rtt_is_inflated(ca, tp) && ca->ce_pct < 5U &&
		     tp->packets_out <= max_t(u64, bdp_pkts, 8ULL)) ||
		    drain_timeout) {
			/* Re-anchor min_rtt ONLY when heavy ECMP reordering produced a
			 * bimodal shortcut outlier (min_rtt < 65% of srtt). Never fires
			 * on shared-queue congestion (where reord_seen is near 0).
			 */
			if (drain_timeout && efec_rtt_is_inflated(ca, tp) &&
			    tp->reord_seen > 16U && ca->ce_pct < 5U &&
			    ca->min_rtt_us < div_u64((u64)(tp->srtt_us >> 3) * 65ULL, 100ULL)) {
				ca->min_rtt_us = tp->srtt_us >> 3;
				ca->min_rtt_ts_ms = now_ms16;
				ca->rtt_inflated_cnt = 0;
				ca->guarded = 0;
				if (est_bw > 0 && !rs->is_app_limited) {
					u32 est64 = efec_bw_pack(est_bw);

					ca->probe_base_bw64 = est64;
					ca->probe_base_loss_pm = ca->loss_pm;
					ca->btl_bw_prev64 = est64;
					ca->btl_bw64 = 0;
					ca->bw_epoch_ms = now_ms16;
					ca->probe_rounds = 0;
					ca->mode = EFEC_PROBE;
					ca->state_ts_ms = now_ms16;
					atomic64_inc(&stat_probe_ups);
					break;
				}
			}
			ca->guarded = 0;
			ca->mode = EFEC_CRUISE;
			ca->state_ts_ms = now_ms16;
			ca->probe_base_loss_pm = ca->loss_pm;
		}
		break;
	}

	case EFEC_CRUISE: {
		u32 probe_interval_ms;

		/* Deep-buffer standing queue or ECN AQM marking -> drain & competitive yield.
		 * Uses D-SACK-cleaned ca->loss_pm so spurious reordering never causes cuts.
		 */
		if (round_done && (ca->rtt_inflated_cnt >= 2 || ca->ce_pct >= 10U)) {
			if (ca->rtt_inflated_cnt >= 2 && ca->loss_pm >= 20U) {
				u32 y64 = efec_bw_pack(max_t(u64, div_u64(est_bw * 85ULL, 100ULL),
							     EFEC_MIN_PACING_RATE));

				ca->btl_bw64 = y64;
				ca->btl_bw_prev64 = y64;
				ca->bw_epoch_ms = now_ms16;
			} else if (ca->ce_pct >= 10U) {
				u32 y64 = efec_bw_pack(max_t(u64, div_u64(est_bw * 92ULL, 100ULL),
							     EFEC_MIN_PACING_RATE));

				ca->btl_bw64 = y64;
				ca->btl_bw_prev64 = y64;
				ca->bw_epoch_ms = now_ms16;
			}
			ca->guarded = 1;
			ca->mode = EFEC_DRAIN;
			ca->state_ts_ms = now_ms16;
			break;
		}

		/* Mid-flow sudden capacity collapse detection (scale-invariant) */
		if (round_done && !rs->is_app_limited && dr > 0 && est_bw > 0) {
			u32 sudden_dp = max_t(u32, (1000U - ca->probe_base_loss_pm) / 5U, 80U);

			if (dr < div_u64(est_bw * 65ULL, 100ULL) &&
			    ca->loss_pm >= ca->probe_base_loss_pm + sudden_dp) {
				ca->backfire_streak++;
				if (ca->backfire_streak >= 2) {
					atomic64_inc(&stat_backfires);
					efec_enter_guard(ca, div_u64(dr * 110ULL, 100ULL),
							 ca->probe_base_loss_pm, now_ms16);
					break;
				}
			} else {
				ca->backfire_streak = 0;
			}
		}

		probe_interval_ms = clamp_t(u32, mrtt_ms * 14U, 400U, 3500U);
		if (ca->backfire_streak)
			probe_interval_ms <<= 1;

		if (!rs->is_app_limited && !ecn_congested &&
		    est_bw > 0 &&
		    efec_elapsed_ms16(now_ms16, ca->state_ts_ms) >= probe_interval_ms) {
			u32 est64 = efec_bw_pack(est_bw);

			ca->probe_base_bw64 = est64;
			ca->probe_base_loss_pm = ca->loss_pm;
			ca->btl_bw_prev64 = est64;
			ca->btl_bw64 = 0;
			ca->bw_epoch_ms = now_ms16;
			ca->probe_rounds = 0;
			ca->mode = EFEC_PROBE;
			ca->state_ts_ms = now_ms16;
			atomic64_inc(&stat_probe_ups);
		}
		break;
	}

	case EFEC_PROBE: {
		u8 target_rounds = (ca->probe_base_loss_pm >= 150) ? 3 : 2;
		u64 probe_bw;
		u32 ratio_pm, policer_dp;

		if (round_done)
			ca->probe_rounds++;

		/* Abort probe immediately on ECN marking or deep queue buildup */
		if (ecn_congested || ca->rtt_inflated_cnt >= 2) {
			u64 cur_bw = ca->btl_bw64 ? efec_bw_unpack(ca->btl_bw64) : probe_base_bw;
			u64 safe = min(cur_bw, probe_base_bw);
			u32 safe64;

			if ((ca->rtt_inflated_cnt >= 2 && ca->loss_pm >= 20U) ||
			    ca->ce_pct >= 15U)
				safe = max_t(u64, div_u64(safe * 90ULL, 100ULL),
					     EFEC_MIN_PACING_RATE);
			safe64 = efec_bw_pack(safe);
			ca->btl_bw64 = safe64;
			ca->btl_bw_prev64 = safe64;
			ca->guarded = 1;
			ca->mode = EFEC_DRAIN;
			ca->state_ts_ms = now_ms16;
			break;
		}

		if (ca->probe_rounds < target_rounds &&
		    efec_elapsed_ms16(now_ms16, ca->state_ts_ms) < max(mrtt_ms * 5U, 400U))
			break;

		probe_bw = efec_bw_unpack(ca->btl_bw64);
		ratio_pm = probe_base_bw ?
			   (u32)min_t(u64, div64_u64(probe_bw * 1000ULL, probe_base_bw), 4000ULL) :
			   1000U;

		/* Case 1: Elastic headroom (eta >= 0.32 -> ratio_pm >= 1080) */
		if (ratio_pm >= 1080U) {
			u32 p64 = efec_bw_pack(probe_bw);

			atomic64_inc(&stat_probe_gains);
			ca->backfire_streak = 0;
			ca->guarded = 0;
			ca->btl_bw_prev64 = p64;
			if (ratio_pm >= 1160U && !rs->is_app_limited) {
				ca->probe_base_bw64 = p64;
				ca->probe_base_loss_pm = ca->loss_pm;
				ca->btl_bw64 = 0;
				ca->probe_rounds = 0;
				ca->state_ts_ms = now_ms16;
				atomic64_inc(&stat_probe_ups);
			} else {
				ca->mode = EFEC_CRUISE;
				ca->state_ts_ms = now_ms16;
				ca->probe_base_loss_pm = ca->loss_pm;
			}
			break;
		}

		/* Case 2: Shallow-buffer policer backfire (requires real loss >= 3%) */
		policer_dp = max_t(u32, (1000U - ca->probe_base_loss_pm) / 10U, 40U);
		if (ca->loss_pm >= 30U && ratio_pm < 1050U &&
		    (ca->loss_pm >= ca->probe_base_loss_pm + policer_dp ||
		     (probe_bw > 0 && ratio_pm < 900U))) {
			u64 safe_bw = max(probe_bw,
					  div_u64(probe_base_bw * 88ULL, 100ULL));

			ca->backfire_streak = min_t(u8, ca->backfire_streak + 1, 8);
			atomic64_inc(&stat_backfires);
			efec_enter_guard(ca, safe_bw, ca->probe_base_loss_pm, now_ms16);
			break;
		}

		/* Case 3: Steady bottleneck -> cruise */
		ca->btl_bw64 = efec_bw_pack(max(probe_bw, probe_base_bw));
		ca->btl_bw_prev64 = ca->btl_bw64;
		ca->mode = EFEC_CRUISE;
		ca->state_ts_ms = now_ms16;
		ca->probe_base_loss_pm = ca->loss_pm;
		break;
	}

	case EFEC_GUARD: {
		u32 hold_ms = clamp_t(u32, mrtt_ms * 15U, 500U, 3000U);

		if (efec_elapsed_ms16(now_ms16, ca->state_ts_ms) >= hold_ms) {
			ca->guarded = 0;
			ca->mode = EFEC_CRUISE;
			ca->state_ts_ms = now_ms16;
			ca->probe_base_loss_pm = ca->loss_pm;
		}
		break;
	}
	}
}

/* Model 4: Continuous Queueing-Residence CWND Gain + ECN-proportional Pacing */
static void efec_compute_pacing_and_cwnd(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct efec *ca = inet_csk_ca(sk);
	u64 est_bw = efec_est_bw(ca);
	u32 min_ack_pm = clamp_t(u32, READ_ONCE(min_ack_rate) * 10U, 250U, 1000U);
	u32 eff_loss_pm = ca->loss_pm;
	u32 ack_rate_pm;
	u32 pacing_gain_pm;
	u32 cwnd_gain;
	u64 base_bw, rate, cwnd_bytes, cwnd;
	u32 mss = max_t(u32, tp->mss_cache, 1U);
	u32 rtt_us = efec_rtt_us(ca, tp);
	u32 min_cwnd, max_cwnd, target_cwnd;

	switch (ca->mode) {
	case EFEC_STARTUP:
		pacing_gain_pm = 2000U;
		min_ack_pm = max_t(u32, min_ack_pm, 500U);
		cwnd_gain = clamp_t(u32,
				    25U + (eff_loss_pm * 5U) / max_t(u32, 1000U - eff_loss_pm, 250U),
				    25U, 40U);
		base_bw = max(est_bw, efec_scale_free_init_bw(ca, tp));
		break;

	case EFEC_DRAIN:
		pacing_gain_pm = 750U;
		cwnd_gain = 18U;
		base_bw = max_t(u64, est_bw, EFEC_MIN_PACING_RATE);
		eff_loss_pm = 0U;
		break;

	case EFEC_PROBE:
		pacing_gain_pm = 1250U;
		cwnd_gain = clamp_t(u32,
				    22U + (eff_loss_pm * 5U) / max_t(u32, 1000U - eff_loss_pm, 200U),
				    22U, 45U);
		base_bw = max_t(u64, max(efec_bw_unpack(ca->probe_base_bw64), est_bw),
				EFEC_MIN_PACING_RATE);
		break;

	case EFEC_GUARD:
		pacing_gain_pm = 950U;
		cwnd_gain = 20U;
		base_bw = max_t(u64, est_bw, EFEC_MIN_PACING_RATE);
		eff_loss_pm = min_t(u32, eff_loss_pm, (u32)ca->guard_base_loss_pct * 10U);
		min_ack_pm = max_t(u32, min_ack_pm, 600U);
		break;

	case EFEC_CRUISE:
	default:
		/* Smooth ECN-proportional pacing trim (1.00x -> 0.85x under ECN) */
		pacing_gain_pm = (ca->ce_pct >= 3U) ?
				 max_t(u32, 1000U - (u32)ca->ce_pct * 5U, 850U) :
				 1000U;
		if (efec_rtt_is_inflated(ca, tp) || ca->ce_pct >= 5U)
			eff_loss_pm = 0U;
		cwnd_gain = clamp_t(u32,
				    20U + (eff_loss_pm * 5U) / max_t(u32, 1000U - eff_loss_pm, 150U),
				    20U, 45U);
		base_bw = max_t(u64, est_bw, EFEC_MIN_PACING_RATE);
		break;
	}

	ack_rate_pm = clamp_t(u32, 1000U - min_t(u32, eff_loss_pm, 950U),
			      min_ack_pm, 1000U);

	rate = mul_u64_u32_div(base_bw, pacing_gain_pm, ack_rate_pm);
	rate = efec_apply_rate_cap(sk, rate);

	cwnd_bytes = mul_u64_u32_div(rate, rtt_us, USEC_PER_SEC);
	cwnd = mul_u64_u32_div(cwnd_bytes, cwnd_gain, mss * 10U);

	min_cwnd = (eff_loss_pm >= 100U) ? 10U : 4U;
	max_cwnd = min_t(u32, tp->snd_cwnd_clamp, INT_MAX);
	target_cwnd = (u32)clamp_t(u64, cwnd, min_cwnd, max_cwnd);

	tp->snd_cwnd = max_t(u32, target_cwnd, 1U);
	efec_write_pacing_rate(sk, rate);
}

#ifdef EFEC_HAS_CONG_CONTROL_4ARG
static void efec_main(struct sock *sk, u32 ack, int flag,
		      const struct rate_sample *rs)
#else
static void efec_main(struct sock *sk, const struct rate_sample *rs)
#endif
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct efec *ca = inet_csk_ca(sk);
	u16 now_ms16 = (u16)efec_now_ms();
	u16 sec = efec_sock_sec16(tp);
	u32 dsack_now, dsack_delta;
	u32 rtx_now, rtx_delta;
	u64 dr = 0;
	u16 raw_loss_pm;

	dsack_now = READ_ONCE(tp->dsack_dups);
	dsack_delta = (u16)(dsack_now - ca->last_dsack_dups);
	if (dsack_delta) {
		ca->last_dsack_dups = (u16)dsack_now;
		dsack_delta = min_t(u32, dsack_delta, 4096U);
	}

	rtx_now = READ_ONCE(tp->total_retrans);
	rtx_delta = (u16)(rtx_now - ca->last_total_retrans);
	if (rtx_delta) {
		ca->last_total_retrans = (u16)rtx_now;
		rtx_delta = min_t(u32, rtx_delta, 4096U);
	}

	if (rs->acked_sacked || rtx_delta || dsack_delta)
		efec_account_pkts(ca, sec, rs->acked_sacked, rtx_delta, 0, dsack_delta);

	if (tp->is_sack_reneg)
		return;

	efec_update_min_rtt(ca, tp, rs, now_ms16);
	efec_update_bw(ca, tp, rs, now_ms16, &dr);
	efec_update_ecn(ca, tp, rs);
	efec_update_sparse_score(ca, tp, rs);

	raw_loss_pm = efec_effective_loss_pm(ca, tp);
	if (raw_loss_pm > ca->loss_pm)
		ca->loss_pm = (u16)((ca->loss_pm + raw_loss_pm) >> 1);
	else
		ca->loss_pm = (u16)((ca->loss_pm * 3U + raw_loss_pm) >> 2);

	if (tp->delivered >= EFEC_MIN_LOSS_SAMPLES &&
	    efec_elapsed_ms16(now_ms16, ca->hint_sync_ms) >= 4000U) {
		u64 bw_for_hint = (ca->sparse_score < 5 && tp->delivered >= 64) ?
				  efec_est_bw(ca) : 0;
		u16 mrtt_ms = (u16)min_t(u32, ca->min_rtt_us / USEC_PER_MSEC, U16_MAX);

		efec_hint_update(sk, bw_for_hint, ca->loss_pm, mrtt_ms);
		ca->hint_sync_ms = now_ms16;
	}

	if (!rs->acked_sacked && dr == 0)
		return;

	efec_advance_state_machine(sk, rs, dr, now_ms16);
	efec_compute_pacing_and_cwnd(sk);
}

/* Model 5: Continuous expected burst-loss TSO sizing (N * p <= 0.3) */
#ifdef EFEC_HAS_TSO_SEGS
static u32 efec_tso_segs(struct sock *sk, unsigned int mss_now)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct efec *ca = inet_csk_ca(sk);
	u32 min_tso = max_t(u32, READ_ONCE(sock_net(sk)->ipv4.sysctl_tcp_min_tso_segs), 1U);
#ifdef EFEC_HAS_TCP_TSO_AUTOSIZE
	u32 segs = tcp_tso_autosize(sk, mss_now, min_tso);
#else
	u64 bytes = (u64)READ_ONCE(sk->sk_pacing_rate) >> READ_ONCE(sk->sk_pacing_shift);
	u32 segs = clamp_t(u32, (u32)div_u64(bytes, max_t(u32, mss_now, 1U)), min_tso, 64U);
#endif
	u16 loss_pm = max(ca->loss_pm, ca->hint_loss_pm);
	u32 cap;

	/* Small bursts when policer-guarded reduce token-bucket burst drops */
	if (ca->guarded)
		return min_t(u32, segs, 2U);

	if (loss_pm < 15U)
		return segs;

	if (loss_pm > EFEC_EPS_CRITICAL_PM &&
	    (tp->bytes_acked < (u64)mss_now * 10ULL || tp->packets_out <= 6))
		return 1U;

	cap = max_t(u32, 300U / loss_pm, 1U);
	return min(segs, cap);
}
#else
static u32 efec_min_tso_segs(struct sock *sk)
{
	struct efec *ca = inet_csk_ca(sk);
	u16 loss_pm = max(ca->loss_pm, ca->hint_loss_pm);

	if (ca->guarded || loss_pm >= 15U)
		return 1U;

	return max_t(u32, READ_ONCE(sock_net(sk)->ipv4.sysctl_tcp_min_tso_segs), 1U);
}
#endif

static u32 efec_undo_cwnd(struct sock *sk)
{
	return tcp_sk(sk)->snd_cwnd;
}

static u32 efec_ssthresh(struct sock *sk)
{
	return tcp_sk(sk)->snd_ssthresh;
}

static size_t efec_get_info(struct sock *sk, u32 ext, int *attr,
			    union tcp_cc_info *info)
{
	if (ext & (1 << (INET_DIAG_BBRINFO - 1)) ||
	    ext & (1 << (INET_DIAG_VEGASINFO - 1))) {
		struct efec *ca = inet_csk_ca(sk);
		struct tcp_bbr_info *bi = &info->bbr;
		u64 bw = efec_est_bw(ca);

		memset(bi, 0, sizeof(*bi));
		bi->bbr_bw_lo       = (u32)bw;
		bi->bbr_bw_hi       = (u32)(bw >> 32);
		bi->bbr_min_rtt     = ca->min_rtt_us;
		bi->bbr_pacing_gain = (u32)ca->loss_pm;
		bi->bbr_cwnd_gain   = ca->guarded ? 1U : 0U;
#ifdef EFEC_HAS_BBR_INFO_V3
		{
			u64 pr = (u64)READ_ONCE(sk->sk_pacing_rate);

			bi->bbr_bw_hi_lsb   = (u32)pr;
			bi->bbr_bw_hi_msb   = (u32)(pr >> 32);
			bi->bbr_mode        = ca->mode;
			bi->bbr_phase       = ca->sparse_score;
			bi->bbr_extra_acked = ca->ce_pct;
			bi->bbr_version     = 1;
		}
#endif
		*attr = INET_DIAG_BBRINFO;
		return sizeof(*bi);
	}
	return 0;
}

static struct tcp_congestion_ops tcp_elastic_fec_ops = {
	.flags        = TCP_CONG_NON_RESTRICTED,
	.name         = "elastic_fec",
	.owner        = THIS_MODULE,
	.init         = efec_init,
	.release      = efec_release,
	.cong_control = efec_main,
#ifdef EFEC_HAS_TSO_SEGS
	.tso_segs     = efec_tso_segs,
#else
	.min_tso_segs = efec_min_tso_segs,
#endif
	.undo_cwnd    = efec_undo_cwnd,
	.ssthresh     = efec_ssthresh,
	.get_info     = efec_get_info,
};

/* =========================================================================
 * Model 6 & 7: Binomial Repetition-FEC + Non-Uniform Geometric EDT Diversity
 * ========================================================================= */

#if IS_ENABLED(CONFIG_NETFILTER)
static u32 efec_compute_edt_delay_us(const struct tcp_sock *tp)
{
	u32 dmin_cap = clamp_t(u32, READ_ONCE(dup_delay_min_us), 200U, 20000U);
	u32 dmax_cap = clamp_t(u32, READ_ONCE(dup_delay_max_us), dmin_cap, 50000U);
	u32 srtt = tp->srtt_us >> 3;
	u32 rttvar = tp->mdev_us >> 2;
	u32 lower, upper, target;

	if (!srtt)
		return clamp_t(u32, 5000U, dmin_cap, dmax_cap);

	upper  = max_t(u32, min_t(u32, srtt / 3U, dmax_cap), 200U);
	lower  = clamp_t(u32, min_t(u32, srtt / 6U, dmin_cap), 200U, upper);
	target = max_t(u32, srtt / 12U, rttvar >> 1);
	return clamp_t(u32, target, lower, upper);
}

/* Geometric spacing: k=1 -> 0.75*dt (fast random recovery), k=2 -> 2.5*dt (wide burst survival) */
static u64 efec_copy_offset_ns(u32 k, u32 delay_us, u32 srtt_us)
{
	u32 max_span = srtt_us ? max_t(u32, min_t(u32, srtt_us / 3U, 30000U), 600U) : 25000U;
	u32 off1 = clamp_t(u32, (delay_us * 3U) >> 2, 200U, max_t(u32, max_span >> 1, 200U));
	u32 off_us;

	if (k == 1U)
		off_us = off1;
	else
		off_us = clamp_t(u32, (delay_us * 5U) >> 1, off1 + 200U, max_span);

	return (u64)off_us * NSEC_PER_USEC;
}

static inline u64 efec_base_edt_ns(const struct sk_buff *skb)
{
	u64 now_ns = ktime_get_ns();
	u64 skb_ns = (u64)ktime_to_ns(skb->tstamp);

	/* Guard against realtime or out-of-horizon timestamps (> 1s ahead) */
	if (skb_ns > now_ns && (skb_ns - now_ns) < NSEC_PER_SEC)
		return skb_ns;
	return now_ns;
}

static unsigned int efec_nf_out(void *priv, struct sk_buff *skb,
				const struct nf_hook_state *state)
{
	struct sock *sk;
	struct tcp_sock *tp;
	struct efec *ca;
	struct tcphdr _tcph;
	const struct tcphdr *th;
	unsigned int thoff;
	int payload_len;
	u32 seq, end_seq, mss, delay_us, srtt_us;
	u16 now_ms16, loss_pm;
	bool is_retrans = false, is_hol = false;
	bool is_thin, is_sparse, is_tail, is_early;
	u32 copies = 0, max_c, k;
	u64 base_ns;

	if (!READ_ONCE(dup_enable))
		return NF_ACCEPT;

	sk = state->sk ? state->sk : skb->sk;
	if (!sk)
		return NF_ACCEPT;
	sk = sk_to_full_sk(sk);
	if (!sk || !sk_fullsock(sk) || sk->sk_protocol != IPPROTO_TCP)
		return NF_ACCEPT;
	if (READ_ONCE(inet_csk(sk)->icsk_ca_ops) != &tcp_elastic_fec_ops)
		return NF_ACCEPT;

	if (!state->out || (state->out->flags & IFF_LOOPBACK))
		return NF_ACCEPT;
	if (!skb_dst(skb) || skb_dst(skb)->xfrm)
		return NF_ACCEPT;
	if (skb_is_gso(skb) && skb_shinfo(skb)->gso_segs > 2)
		return NF_ACCEPT;

	if (state->pf == NFPROTO_IPV4) {
		const struct iphdr *iph = ip_hdr(skb);

		if (iph->protocol != IPPROTO_TCP)
			return NF_ACCEPT;
		thoff = iph->ihl * 4U;
	}
#if IS_ENABLED(CONFIG_IPV6)
	else if (state->pf == NFPROTO_IPV6) {
		const struct ipv6hdr *ip6h = ipv6_hdr(skb);

		if (ip6h->nexthdr != IPPROTO_TCP)
			return NF_ACCEPT;
		thoff = sizeof(struct ipv6hdr);
	}
#endif
	else {
		return NF_ACCEPT;
	}

	if (thoff + sizeof(struct tcphdr) > skb->len)
		return NF_ACCEPT;

	th = skb_header_pointer(skb, thoff, sizeof(_tcph), &_tcph);
	if (!th || th->doff < 5)
		return NF_ACCEPT;

	max_c = clamp_t(u32, READ_ONCE(max_dup_copies), 0U, 2U);
	if (!max_c)
		return NF_ACCEPT;

	/* Rate-limited, RTT-adaptive prefix SYN-ACK protection */
	if (READ_ONCE(sk->sk_state) == TCP_LISTEN) {
		u16 hint_loss = 0, hint_rtt_ms = 0;
		u32 syn_delay_us;
		bool matched = false;

		if (!th->syn || !th->ack || th->rst)
			return NF_ACCEPT;
		if (state->pf == NFPROTO_IPV4)
			matched = efec_hint_synack_v4(ip_hdr(skb)->daddr,
						      &hint_loss, &hint_rtt_ms);
#if IS_ENABLED(CONFIG_IPV6)
		else if (state->pf == NFPROTO_IPV6)
			matched = efec_hint_synack_v6(&ipv6_hdr(skb)->daddr,
						      &hint_loss, &hint_rtt_ms);
#endif
		if (!matched)
			return NF_ACCEPT;

		copies = efec_copies_for_target(hint_loss, EFEC_EPS_TAIL_PM, max_c);
		if (!copies)
			return NF_ACCEPT;

		syn_delay_us = hint_rtt_ms ?
			       clamp_t(u32, (u32)hint_rtt_ms * 1000U / 12U, 200U, 12000U) :
			       6000U;
		base_ns = efec_base_edt_ns(skb);
		for (k = 1; k <= copies; k++) {
			struct sk_buff *dup = skb_copy(skb, GFP_ATOMIC);

			if (unlikely(!dup))
				break;
			if (unlikely(!skb_dst_force(dup))) {
				kfree_skb(dup);
				break;
			}
			efec_reset_ct(dup);
			efec_set_edt_ns(dup,
					base_ns + efec_copy_offset_ns(k, syn_delay_us,
								      (u32)hint_rtt_ms * 1000U));
			state->okfn(state->net, NULL, dup);
			atomic64_inc(&stat_synack_dups);
		}
		return NF_ACCEPT;
	}

	if (READ_ONCE(sk->sk_state) != TCP_ESTABLISHED)
		return NF_ACCEPT;
	if (th->syn || th->rst)
		return NF_ACCEPT;

	payload_len = (int)skb->len - (int)(thoff + th->doff * 4U);
	if (payload_len <= 0 && !th->fin)
		return NF_ACCEPT;

	tp = tcp_sk(sk);
	ca = inet_csk_ca(sk);
	if (unlikely(!ca->initialized))
		return NF_ACCEPT;

	seq = ntohl(th->seq);
	is_retrans = before(seq, tp->snd_nxt);
	loss_pm = max(ca->loss_pm, efec_effective_loss_pm(ca, tp));
	/* On a cold flow with zero reordering, protect the very first actual
	 * retransmission even before the next ACK accounts delta(total_retrans).
	 */
	if (is_retrans && tp->reord_seen == 0 && tp->delivered < EFEC_MIN_LOSS_SAMPLES)
		loss_pm = max_t(u16, loss_pm, 150U);
	if (loss_pm <= EFEC_EPS_CRITICAL_PM)
		return NF_ACCEPT;

	end_seq = seq + (u32)max(payload_len, 0);
	now_ms16 = (u16)efec_now_ms();

	if (seq == ca->last_dup_seq && efec_elapsed_ms16(now_ms16, ca->last_dup_ms) < 5U)
		return NF_ACCEPT;

	if (efec_elapsed_ms16(now_ms16, ca->dup_win_ms) >= 1000U) {
		ca->dup_win_ms = now_ms16;
		ca->dup_proactive_win = 0;
		ca->dup_rtx_win = 0;
		ca->dup_hol_win = 0;
	}

	/* Pure FIN|ACK protection */
	if (payload_len <= 0 && th->fin) {
		if (ca->dup_proactive_win < EFEC_SPARSE_DUP_CAP_SEC) {
			copies = efec_copies_for_target(loss_pm, EFEC_EPS_TAIL_PM, 1U);
			if (copies)
				goto do_dup;
		}
		return NF_ACCEPT;
	}

	mss = max_t(u32, tp->mss_cache, 536U);
	is_hol    = (seq == tp->snd_una) ||
		    (is_retrans && before(seq, tp->snd_una + mss));
	is_thin   = tp->packets_out <= 6;
	is_sparse = is_thin || ca->sparse_score >= 6;
	/* True interactive tail only (never trigger on bulk 64KB send() PSH boundaries) */
	is_tail   = th->fin ||
		    ((th->psh || !before(end_seq, tp->write_seq)) &&
		     (tp->packets_out <= 8 || ca->sparse_score >= 4));
	is_early  = tp->bytes_acked < (u64)mss * 10ULL;

	/* Never duplicate congestion/queue-overflow bulk traffic */
	if (!is_sparse && (efec_rtt_is_inflated(ca, tp) || ca->ce_pct >= 20U))
		return NF_ACCEPT;

	if (is_retrans) {
		if (is_hol) {
			if (ca->dup_hol_win >= EFEC_HOL_DUP_CAP_SEC)
				return NF_ACCEPT;
			copies = efec_copies_for_target(loss_pm, EFEC_EPS_CRITICAL_PM,
							ca->guarded ? 1U : max_c);
		} else if (!ca->guarded && !skb_is_gso(skb)) {
			if (ca->dup_rtx_win >= EFEC_RTX_DUP_CAP_SEC)
				return NF_ACCEPT;
			copies = efec_copies_for_target(loss_pm, EFEC_EPS_NONHOL_RTX_PM, 1U);
		}
	} else {
		if (skb_is_gso(skb) || (u32)payload_len > mss)
			return NF_ACCEPT;
		if (!is_sparse && !is_tail && !is_early)
			return NF_ACCEPT;
		if (ca->dup_proactive_win >= EFEC_SPARSE_DUP_CAP_SEC)
			return NF_ACCEPT;

		/* 1-in-10 un-duplicated sentinel on steady sparse flows to calibrate
		 * true forward loss under asymmetric reverse-only ACK drops (skip on
		 * early handshake/short flows where every packet is latency-critical).
		 */
		if (!is_early && !th->fin && ((++ca->sentinel_seq) % 10U == 0U))
			return NF_ACCEPT;

		if (is_thin || is_early)
			copies = efec_copies_for_target(loss_pm, EFEC_EPS_CRITICAL_PM,
							ca->guarded ? 1U : max_c);
		else if (is_sparse || (is_tail && !ca->guarded))
			copies = efec_copies_for_target(loss_pm, EFEC_EPS_TAIL_PM, 1U);
	}

do_dup:
	copies = min(copies, max_c);
	if (!copies)
		return NF_ACCEPT;

	srtt_us = tp->srtt_us >> 3;
	delay_us = efec_compute_edt_delay_us(tp);
	base_ns = efec_base_edt_ns(skb);

	ca->last_dup_seq = seq;
	ca->last_dup_ms = now_ms16;

	for (k = 1; k <= copies; k++) {
		struct sk_buff *dup = skb_copy(skb, GFP_ATOMIC);

		if (unlikely(!dup))
			break;
		if (unlikely(!skb_dst_force(dup))) {
			kfree_skb(dup);
			break;
		}
		efec_reset_ct(dup);
		efec_set_edt_ns(dup,
				base_ns + efec_copy_offset_ns(k, delay_us, srtt_us));
		state->okfn(state->net, NULL, dup);

		efec_account_pkts(ca, efec_sock_sec16(tp), 0, 0, 1, 0);

		if (is_retrans) {
			if (is_hol) {
				if (ca->dup_hol_win < U8_MAX)
					ca->dup_hol_win++;
			} else {
				if (ca->dup_rtx_win < U8_MAX)
					ca->dup_rtx_win++;
			}
			atomic64_inc(&stat_retrans_dups);
		} else {
			if (ca->dup_proactive_win < U8_MAX)
				ca->dup_proactive_win++;
			atomic64_inc(&stat_proactive_dups);
		}
	}

	return NF_ACCEPT;
}

static const struct nf_hook_ops efec_nf_ops[] = {
	{
		.hook     = efec_nf_out,
		.pf       = NFPROTO_IPV4,
		.hooknum  = NF_INET_POST_ROUTING,
		.priority = NF_IP_PRI_LAST,
	},
#if IS_ENABLED(CONFIG_IPV6)
	{
		.hook     = efec_nf_out,
		.pf       = NFPROTO_IPV6,
		.hooknum  = NF_INET_POST_ROUTING,
		.priority = NF_IP6_PRI_LAST,
	},
#endif
};

static int __net_init efec_net_init(struct net *net)
{
	return nf_register_net_hooks(net, efec_nf_ops, ARRAY_SIZE(efec_nf_ops));
}

static void __net_exit efec_net_exit(struct net *net)
{
	nf_unregister_net_hooks(net, efec_nf_ops, ARRAY_SIZE(efec_nf_ops));
}

static struct pernet_operations efec_net_ops = {
	.init = efec_net_init,
	.exit = efec_net_exit,
};
#endif /* CONFIG_NETFILTER */

/* =========================================================================
 * Module Parameters & Live Observability
 * ========================================================================= */

static int efec_set_u32_range(const char *val, const struct kernel_param *kp,
			      u32 min_v, u32 max_v)
{
	u32 tmp;
	int ret = kstrtou32(val, 0, &tmp);

	if (ret)
		return ret;
	if (tmp < min_v || tmp > max_v)
		return -EINVAL;
	WRITE_ONCE(*(u32 *)kp->arg, tmp);
	return 0;
}

static int efec_get_u32(char *buf, const struct kernel_param *kp)
{
	return efec_sysfs_emit(buf, "%u\n", READ_ONCE(*(u32 *)kp->arg));
}

static int efec_set_min_ack_rate(const char *val, const struct kernel_param *kp)
{
	return efec_set_u32_range(val, kp, 25, 100);
}

static int efec_set_max_dup_copies(const char *val, const struct kernel_param *kp)
{
	return efec_set_u32_range(val, kp, 0, 2);
}

static int efec_set_dup_delay(const char *val, const struct kernel_param *kp)
{
	return efec_set_u32_range(val, kp, 200, 50000);
}

static int efec_set_max_rate(const char *val, const struct kernel_param *kp)
{
	u64 tmp;
	int ret = kstrtou64(val, 0, &tmp);

	if (ret)
		return ret;
	if (tmp && tmp < EFEC_MIN_PACING_RATE)
		return -EINVAL;
	WRITE_ONCE(*(u64 *)kp->arg, tmp);
	return 0;
}

static int efec_get_u64(char *buf, const struct kernel_param *kp)
{
	return efec_sysfs_emit(buf, "%llu\n", READ_ONCE(*(u64 *)kp->arg));
}

static int efec_get_stats(char *buf, const struct kernel_param *kp)
{
	return efec_sysfs_emit(buf,
			       "active_flows=%lld proactive_dups=%lld retrans_dups=%lld "
			       "synack_dups=%lld guarded=%lld hint_hits=%lld probes=%lld "
			       "probe_gains=%lld backfires=%lld ecn_events=%lld\n",
			       (long long)atomic64_read(&stat_active_flows),
			       (long long)atomic64_read(&stat_proactive_dups),
			       (long long)atomic64_read(&stat_retrans_dups),
			       (long long)atomic64_read(&stat_synack_dups),
			       (long long)atomic64_read(&stat_guarded_events),
			       (long long)atomic64_read(&stat_hint_hits),
			       (long long)atomic64_read(&stat_probe_ups),
			       (long long)atomic64_read(&stat_probe_gains),
			       (long long)atomic64_read(&stat_backfires),
			       (long long)atomic64_read(&stat_ecn_events));
}

static int efec_reset_stats(const char *val, const struct kernel_param *kp)
{
	atomic64_set(&stat_proactive_dups, 0);
	atomic64_set(&stat_retrans_dups, 0);
	atomic64_set(&stat_synack_dups, 0);
	atomic64_set(&stat_guarded_events, 0);
	atomic64_set(&stat_hint_hits, 0);
	atomic64_set(&stat_probe_ups, 0);
	atomic64_set(&stat_probe_gains, 0);
	atomic64_set(&stat_backfires, 0);
	atomic64_set(&stat_ecn_events, 0);
	return 0;
}

static const struct kernel_param_ops min_ack_rate_ops   = { .set = efec_set_min_ack_rate,   .get = efec_get_u32 };
static const struct kernel_param_ops max_dup_copies_ops = { .set = efec_set_max_dup_copies, .get = efec_get_u32 };
static const struct kernel_param_ops dup_delay_ops      = { .set = efec_set_dup_delay,      .get = efec_get_u32 };
static const struct kernel_param_ops max_rate_ops       = { .set = efec_set_max_rate,       .get = efec_get_u64 };
static const struct kernel_param_ops stats_ops          = { .set = efec_reset_stats,        .get = efec_get_stats };

module_param_cb(min_ack_rate, &min_ack_rate_ops, &min_ack_rate, 0644);
MODULE_PARM_DESC(min_ack_rate, "Minimum ack rate percent for loss compensation (25..100, default: 35)");
module_param_cb(max_dup_copies, &max_dup_copies_ops, &max_dup_copies, 0644);
MODULE_PARM_DESC(max_dup_copies, "Max extra time-diversified copies per critical segment (0..2, default: 2)");
module_param_cb(dup_delay_min_us, &dup_delay_ops, &dup_delay_min_us, 0644);
MODULE_PARM_DESC(dup_delay_min_us, "Lower cap on RTT-scaled EDT spacing in us (default: 2000)");
module_param_cb(dup_delay_max_us, &dup_delay_ops, &dup_delay_max_us, 0644);
MODULE_PARM_DESC(dup_delay_max_us, "Upper cap on RTT-scaled EDT spacing in us (default: 15000)");
module_param_cb(max_rate, &max_rate_ops, &max_rate, 0644);
MODULE_PARM_DESC(max_rate, "Optional hard pacing ceiling in B/s (0 = fully automatic, default: 0)");
module_param_cb(stats, &stats_ops, NULL, 0644);
MODULE_PARM_DESC(stats, "Live module counters (write anything to reset)");

/* =========================================================================
 * Module Lifecycle (100% Safe Dynamic insmod / rmmod)
 * ========================================================================= */

static int __init efec_register(void)
{
	int i, ret;

	BUILD_BUG_ON(sizeof(struct efec) > ICSK_CA_PRIV_SIZE);
	memset(efec_hints, 0, sizeof(efec_hints));
	for (i = 0; i < EFEC_LOCK_STRIPES; i++)
		spin_lock_init(&efec_hints_locks[i]);

#if IS_ENABLED(CONFIG_NETFILTER)
	ret = register_pernet_subsys(&efec_net_ops);
	if (ret)
		return ret;
#endif

	ret = tcp_register_congestion_control(&tcp_elastic_fec_ops);
	if (ret) {
#if IS_ENABLED(CONFIG_NETFILTER)
		unregister_pernet_subsys(&efec_net_ops);
		synchronize_net();
#endif
		return ret;
	}

	pr_info("tcp_elastic_fec: v1.0.0 loaded (priv=%zu/%zu, dup=%d, hint=%d, nf=%d)\n",
		sizeof(struct efec), (size_t)ICSK_CA_PRIV_SIZE,
		dup_enable, hint_enable, IS_ENABLED(CONFIG_NETFILTER));
	return 0;
}

static void __exit efec_unregister(void)
{
#if IS_ENABLED(CONFIG_NETFILTER)
	unregister_pernet_subsys(&efec_net_ops);
	synchronize_net();
#endif
	tcp_unregister_congestion_control(&tcp_elastic_fec_ops);
	pr_info("tcp_elastic_fec: v1.0.0 unloaded cleanly\n");
}

module_init(efec_register);
module_exit(efec_unregister);

MODULE_AUTHOR("Frostwork");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Model-driven elastic TCP congestion control with per-connection Repetition-FEC");
MODULE_VERSION("1.0.0");
