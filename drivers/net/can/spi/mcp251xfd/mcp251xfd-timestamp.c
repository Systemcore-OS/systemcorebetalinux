// SPDX-License-Identifier: GPL-2.0
//
// mcp251xfd - Microchip MCP251xFD Family CAN controller driver
//
// Copyright (c) 2021, 2023 Pengutronix,
//               Marc Kleine-Budde <kernel@pengutronix.de>
//

#include <linux/clocksource.h>
#include <linux/delay.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/workqueue.h>

#include "mcp251xfd.h"

/* mcp251xfd.hwts=0 on the kernel command line turns all of this off: frames
 * are then stamped with the raw host clock when they are handled, and the
 * chip's counter is never read for synchronization.
 */
bool mcp251xfd_timestamp_hw = true;
module_param_named(hwts, mcp251xfd_timestamp_hw, bool, 0444);
MODULE_PARM_DESC(hwts, "Stamp frames with the chip's start-of-frame time (default on)");

#define MCP251XFD_TIMESTAMP_SYNC_INTERVAL HZ
#define MCP251XFD_TIMESTAMP_SYNC_NS NSEC_PER_SEC
#define MCP251XFD_TIMESTAMP_SYNC_READS 6
#define MCP251XFD_TIMESTAMP_SYNC_BURSTS 3
#define MCP251XFD_TIMESTAMP_PAIR_WIDTH_MAX_NS (1000 * NSEC_PER_USEC)
#define MCP251XFD_TIMESTAMP_MONO_PAIR_MAX_NS (2 * NSEC_PER_USEC)
#define MCP251XFD_TIMESTAMP_START_TIGHT_NS (80 * NSEC_PER_USEC)
#define MCP251XFD_TIMESTAMP_SAMPLE_STALE_NS (500 * NSEC_PER_MSEC)
#define MCP251XFD_TIMESTAMP_PIVOT_LEAD_GUARD_NS (50 * NSEC_PER_USEC)
#define MCP251XFD_TIMESTAMP_HOLDOVER_AGE_NS (5 * NSEC_PER_SEC)
#define MCP251XFD_TIMESTAMP_HOLDOVER_CHUNK_NS (30ULL * NSEC_PER_SEC)
#define MCP251XFD_TIMESTAMP_OFFSET_MAX_NS (100 * NSEC_PER_MSEC)
#define MCP251XFD_TIMESTAMP_FREQ_MAX_PPB 2000000LL
#define MCP251XFD_TIMESTAMP_ADJ_MAX_PPB 20000000LL

/* The 32-bit TBC is shifted out LSB first and is not latched, so a
 * counter carry during the transfer leaves stale low bytes next to fresh
 * high bytes.
 *
 * - Byte 0->1 carry (+6.4 us at 40 MHz) requires byte 0 within one SPI
 *   byte-time of 0x100 (~19.2 ticks at 16.67 MHz; rejecting >= 0xd8
 *   gives 40 ticks / 1 us of margin, covering SPI down to 8 MHz).
 * - Byte 1->2 (+1.64 ms), byte 2->3 (+419.4 ms), and 32-bit wrap carries
 *   all require byte 1 == 0xff (or 0xfe under a multi-us inter-byte
 *   stall); rejecting b1 >= 0xfe blocks all higher-byte tears at < 0.8%
 *   rejection cost.
 * - Low bytes 0x00-0x07 and 0x80-0x87 are rejected as well because the
 *   CRC regmap repairs bit 7 on those values (see mcp251xfd-regmap.c).
 */
static inline bool mcp251xfd_timestamp_raw_ok(u32 raw)
{
	u8 b0 = raw & 0xff;
	u8 b1 = (raw >> 8) & 0xff;

	return b0 < 0xd8 && (b0 & 0xf8) != 0x00 && (b0 & 0xf8) != 0x80 &&
	       b1 < 0xfe;
}

int mcp251xfd_get_timestamp_raw_clean(const struct mcp251xfd_priv *priv,
				      u32 *ts_raw)
{
	u32 raw = 0;
	int i, err;

	for (i = 0; i < 4; i++) {
		err = mcp251xfd_get_timestamp_raw(priv, &raw);
		if (err)
			return err;
		if (mcp251xfd_timestamp_raw_ok(raw))
			break;
		if (i == 1)
			udelay(2);
	}

	*ts_raw = raw;
	return 0;
}

/* On top of the per-read byte filter, a sample is only trusted if another
 * read of the same burst agrees with it: counter advance between the two
 * must match elapsed midpoint host time within half the combined bracket
 * width (+ 2 us slack), and the combined bracket width is capped at 1 ms
 * (half-sum <= 500 us << 1.64 ms) so a single SPI-contended read can never
 * confirm a fast torn read.
 */
static int mcp251xfd_timestamp_burst(const struct mcp251xfd_priv *priv,
				     u32 *cyc, u64 *host, u64 *width)
{
	const struct mcp251xfd_timestamp *ts = &priv->timestamp;
	u64 t0[MCP251XFD_TIMESTAMP_SYNC_READS];
	u64 w[MCP251XFD_TIMESTAMP_SYNC_READS];
	u32 raw[MCP251XFD_TIMESTAMP_SYNC_READS];
	bool ok[MCP251XFD_TIMESTAMP_SYNC_READS];
	int i, j, best = -1, err;

	for (i = 0; i < MCP251XFD_TIMESTAMP_SYNC_READS; i++) {
		t0[i] = ktime_get_raw_ns();
		err = mcp251xfd_get_timestamp_raw(priv, &raw[i]);
		w[i] = ktime_get_raw_ns() - t0[i];
		if (err)
			return err;
		ok[i] = mcp251xfd_timestamp_raw_ok(raw[i]);
	}

	for (i = 0; i < MCP251XFD_TIMESTAMP_SYNC_READS; i++) {
		if (!ok[i] || (best >= 0 && w[i] >= w[best]))
			continue;
		if (w[i] > MCP251XFD_TIMESTAMP_PAIR_WIDTH_MAX_NS)
			continue;
		for (j = 0; j < MCP251XFD_TIMESTAMP_SYNC_READS; j++) {
			s64 dt, adv;
			u32 d;

			if (j == i || !ok[j])
				continue;
			if (w[j] > MCP251XFD_TIMESTAMP_PAIR_WIDTH_MAX_NS - w[i])
				continue;
			dt = (t0[j] + w[j] / 2) - (t0[i] + w[i] / 2);
			d = j > i ? raw[j] - raw[i] : raw[i] - raw[j];
			adv = mul_u64_u32_shr(d, ts->mult_nom, ts->shift);
			if (j < i)
				adv = -adv;
			if ((u64)abs(adv - dt) <=
			    (w[i] + w[j]) / 2 + 2 * NSEC_PER_USEC) {
				best = i;
				break;
			}
		}
	}
	if (best < 0)
		return -EAGAIN;

	*cyc = raw[best];
	*host = t0[best] + w[best] / 2;
	*width = w[best];
	return 0;
}

static int mcp251xfd_timestamp_sample(struct mcp251xfd_priv *priv,
				      u32 *cyc, u64 *host, u64 *width)
{
	struct mcp251xfd_timestamp *ts = &priv->timestamp;
	int i, err = -EAGAIN;

	for (i = 0; i < MCP251XFD_TIMESTAMP_SYNC_BURSTS && err == -EAGAIN; i++) {
		if (i > 0)
			udelay(2); /* break 6.4 us low-byte phase-lock */
		err = mcp251xfd_timestamp_burst(priv, cyc, host, width);
		if (err == -EAGAIN) {
			u64 n, p = 1;

			spin_lock(&ts->lock);
			n = ++ts->rejected;
			spin_unlock(&ts->lock);

			/* A rejected burst is retried and harmless. Say so at
			 * the 1st, 10th, 100th, ... so it shows up in the log
			 * without ever becoming a stream. ethtool -S has the
			 * running count.
			 */
			while (p < n)
				p *= 10;
			if (p == n)
				netdev_info(priv->ndev,
					    "timestamp read retried (%llu)\n", n);
		}
	}

	return err;
}

static u32 mcp251xfd_timestamp_ppb_to_mult(const struct mcp251xfd_timestamp *ts,
					   s64 adj_ppb)
{
	adj_ppb = clamp_t(s64, adj_ppb, -MCP251XFD_TIMESTAMP_ADJ_MAX_PPB,
			  MCP251XFD_TIMESTAMP_ADJ_MAX_PPB);
	return ts->mult_nom -
		div_s64((s64)ts->mult_nom * adj_ppb, NSEC_PER_SEC);
}

static u32
mcp251xfd_timestamp_ns_to_cyc_upper(const struct mcp251xfd_timestamp *ts,
				    u64 dur_ns)
{
	u64 padded;

	dur_ns = min_t(u64, dur_ns, MCP251XFD_TIMESTAMP_HOLDOVER_CHUNK_NS);
	/* +1/256 (~+0.39%) covers +-2000 ppm crystal + NTP with ~2x headroom */
	padded = dur_ns + (dur_ns >> 8);
	return (u32)div64_u64(padded << ts->shift, ts->mult_nom) + 64;
}

static void mcp251xfd_timestamp_holdover_locked(struct mcp251xfd_timestamp *ts,
						u64 now)
{
	bool stalled = false;
	u64 elapsed;

	ts->holdover++;
	if (now <= ts->last_host)
		return;

	elapsed = now - ts->last_host;

	/* A long stall first: advance the pivot along the current slope in
	 * 30 s chunks (avoiding dt << shift overflow for arbitrary stalls)
	 * while leaving a cushion behind real TBC so ts->cyc can never
	 * overtake hardware TBC.
	 */
	if (elapsed >= MCP251XFD_TIMESTAMP_HOLDOVER_AGE_NS) {
		u64 cushion = clamp_t(u64, elapsed / 200,
				      2 * NSEC_PER_SEC, 15 * NSEC_PER_SEC);
		u64 step_ns = elapsed - cushion;
		u64 rem, q, cyc_chunk, cyc_rem, ns_chunk, ns_rem, ns_new;
		u32 cyc_new;

		q = div64_u64_rem(step_ns,
				  MCP251XFD_TIMESTAMP_HOLDOVER_CHUNK_NS, &rem);
		cyc_chunk = div64_u64(MCP251XFD_TIMESTAMP_HOLDOVER_CHUNK_NS <<
				      ts->shift, ts->mult_freq);
		cyc_rem = div64_u64(rem << ts->shift, ts->mult_freq);
		ns_chunk = mul_u64_u32_shr(cyc_chunk, ts->mult, ts->shift);
		ns_rem = mul_u64_u32_shr(cyc_rem, ts->mult, ts->shift);

		ns_new = ts->ns + q * ns_chunk + ns_rem;
		cyc_new = ts->cyc + (u32)(q * cyc_chunk + cyc_rem);

		write_seqcount_begin(&ts->seq);
		WRITE_ONCE(ts->ns, ns_new);
		WRITE_ONCE(ts->cyc, cyc_new);
		WRITE_ONCE(ts->mult_prev, ts->mult);
		write_seqcount_end(&ts->seq);

		ts->last_host += step_ns;
		elapsed = cushion;
		stalled = true;
	}

	/* If a temporary proportional slew is active, project a pivot strictly
	 * ahead of real TBC(now) and drop back to the learned frequency there,
	 * so monotonicity holds and the slew cannot keep running through a
	 * blackout of any length. After a stall last_host is an estimate, off
	 * by at most the crystal tolerance over the stall, which half the
	 * cushion again covers.
	 */
	if (ts->mult != ts->mult_freq) {
		u64 lead_ns = elapsed + MCP251XFD_TIMESTAMP_PIVOT_LEAD_GUARD_NS +
			(stalled ? elapsed / 2 : 0);
		u32 cycles = mcp251xfd_timestamp_ns_to_cyc_upper(ts, lead_ns);
		u64 ns_new = ts->ns +
			mul_u64_u32_shr(cycles, ts->mult, ts->shift);

		write_seqcount_begin(&ts->seq);
		WRITE_ONCE(ts->ns, ns_new);
		WRITE_ONCE(ts->cyc, ts->cyc + cycles);
		WRITE_ONCE(ts->mult_prev, ts->mult);
		WRITE_ONCE(ts->mult, ts->mult_freq);
		write_seqcount_end(&ts->seq);

		ts->last_host += mul_u64_u32_shr(cycles, ts->mult_freq,
						 ts->shift);
	}
}

static void mcp251xfd_timestamp_reanchor_locked(struct mcp251xfd_timestamp *ts,
						u32 cyc, u64 host, u32 lead_cyc)
{
	u64 lead_ns = mul_u64_u32_shr(lead_cyc, ts->mult_freq, ts->shift);
	u64 max_emitted = ts->ns +
		mul_u64_u32_shr(BIT_ULL(31), ts->mult, ts->shift) + 1;
	u64 ns_reanchor = max(host + lead_ns, max_emitted);

	write_seqcount_begin(&ts->seq);
	WRITE_ONCE(ts->mult_prev, ts->mult);
	WRITE_ONCE(ts->mult, ts->mult_freq);
	WRITE_ONCE(ts->cyc, cyc + lead_cyc);
	WRITE_ONCE(ts->ns, ns_reanchor);
	write_seqcount_end(&ts->seq);

	ts->last_host = host + lead_ns;
	ts->last_sync_host = host;
	ts->reanchored++;
}

/* PI servo against CLOCK_MONOTONIC_RAW, the clock time synchronization never
 * steers, so the servo only ever sees one crystal against the other. Stamps
 * are moved to CLOCK_MONOTONIC afterwards, see mcp251xfd_timestamp_raw2mono().
 *
 * The model offset is evaluated at the
 * exact measured sample (cyc, host), while the slope-change pivot is
 * projected strictly ahead of real TBC(now) along the old slope so that
 * concurrent RX conversions remain strictly monotonic even across burst
 * tail latency or RT preemption.
 */
static void mcp251xfd_timestamp_sync(struct mcp251xfd_priv *priv)
{
	struct mcp251xfd_timestamp *ts = &priv->timestamp;
	u64 host, width, now, elapsed, lead_ns, model, ns_pivot, dt_integ;
	s64 raw_offset, offset, bar, rate_i, p_ppb;
	u32 cyc, raw_delta, lead_cyc, pivot_delta, new_mult;
	bool can_preset;
	int err;

	err = mcp251xfd_timestamp_sample(priv, &cyc, &host, &width);

	spin_lock(&ts->lock);
	/* The pivot below is placed ahead of real TBC(now). ts->lock does not
	 * keep a PREEMPT_RT kernel from preempting between reading the clock
	 * and publishing the pivot, which would let the counter run past it.
	 */
	preempt_disable();
	ts->syncs++;
	now = ktime_get_raw_ns();

	if (err || now < host ||
	    now - host > MCP251XFD_TIMESTAMP_SAMPLE_STALE_NS) {
		mcp251xfd_timestamp_holdover_locked(ts, now);
		preempt_enable();
		spin_unlock(&ts->lock);
		return;
	}

	ts->width_ns = width;
	ts->width_min = min(ts->width_min, width);
	bar = (width - ts->width_min) / 2;

	elapsed = host >= ts->last_host ? host - ts->last_host : 0;
	lead_ns = (now - host) + width / 2 +
		MCP251XFD_TIMESTAMP_PIVOT_LEAD_GUARD_NS;
	lead_cyc = mcp251xfd_timestamp_ns_to_cyc_upper(ts, lead_ns);

	if (elapsed >= ts->reanchor_age_ns) {
		mcp251xfd_timestamp_reanchor_locked(ts, cyc, host, lead_cyc);
		preempt_enable();
		spin_unlock(&ts->lock);
		return;
	}

	raw_delta = cyc - ts->cyc;
	if (elapsed < ts->half_period_ns - 5 * NSEC_PER_SEC) {
		if ((s32)raw_delta <= 0) {
			preempt_enable();
			spin_unlock(&ts->lock);
			return;
		}
	} else {
		u64 adv_nom = mul_u64_u32_shr(raw_delta, ts->mult_nom,
					      ts->shift);

		if ((u64)abs((s64)(adv_nom - elapsed)) >
		    elapsed / 10 + 5 * NSEC_PER_SEC) {
			mcp251xfd_timestamp_reanchor_locked(ts, cyc, host,
							    lead_cyc);
			preempt_enable();
			spin_unlock(&ts->lock);
			return;
		}
	}

	model = ts->ns + mul_u64_u32_shr(raw_delta, ts->mult, ts->shift);
	pivot_delta = raw_delta + lead_cyc;
	ns_pivot = ts->ns + mul_u64_u32_shr(pivot_delta, ts->mult, ts->shift);

	raw_offset = (s64)(model - host);
	ts->offset_ns = raw_offset;

	/* only the part of the offset outside the sample's error bar is real */
	offset = clamp_t(s64, raw_offset, -MCP251XFD_TIMESTAMP_OFFSET_MAX_NS,
			 MCP251XFD_TIMESTAMP_OFFSET_MAX_NS);
	if (offset > bar)
		offset -= bar;
	else if (offset < -bar)
		offset += bar;
	else
		offset = 0;

	dt_integ = host > ts->last_sync_host ? host - ts->last_sync_host : 0;
	dt_integ = max_t(u64, dt_integ, 100 * NSEC_PER_MSEC);
	ts->last_sync_host = host;

	rate_i = div64_s64(offset * NSEC_PER_SEC, dt_integ);
	p_ppb = div64_s64(offset * NSEC_PER_SEC,
			  2ULL * MCP251XFD_TIMESTAMP_SYNC_NS);

	can_preset = !ts->synced && ts->anchored &&
		ts->start_width <= MCP251XFD_TIMESTAMP_START_TIGHT_NS &&
		width <= MCP251XFD_TIMESTAMP_START_TIGHT_NS &&
		dt_integ >= 500 * NSEC_PER_MSEC &&
		abs(rate_i) <= MCP251XFD_TIMESTAMP_FREQ_MAX_PPB;
	if (can_preset)
		ts->freq_ppb = rate_i;
	else
		ts->freq_ppb += div_s64(rate_i, 8);
	ts->synced = true;
	ts->anchored = true;
	ts->freq_ppb = clamp_t(s64, ts->freq_ppb,
			       -MCP251XFD_TIMESTAMP_FREQ_MAX_PPB,
			       MCP251XFD_TIMESTAMP_FREQ_MAX_PPB);

	ts->mult_freq = mcp251xfd_timestamp_ppb_to_mult(ts, ts->freq_ppb);
	new_mult = mcp251xfd_timestamp_ppb_to_mult(ts, ts->freq_ppb + p_ppb);

	write_seqcount_begin(&ts->seq);
	WRITE_ONCE(ts->mult_prev, ts->mult);
	WRITE_ONCE(ts->cyc, ts->cyc + pivot_delta);
	WRITE_ONCE(ts->ns, ns_pivot);
	WRITE_ONCE(ts->mult, new_mult);
	write_seqcount_end(&ts->seq);

	ts->last_host = host +
		mul_u64_u32_shr(lead_cyc, ts->mult_nom, ts->shift);
	preempt_enable();
	spin_unlock(&ts->lock);
}

/* One reading of CLOCK_MONOTONIC bracketed by two of CLOCK_MONOTONIC_RAW.
 * Preemption is disabled only across the three clock reads (~150 ns per try)
 * so a higher-priority task can preempt between tries while a hardirq inside
 * the reads costs a retry rather than accuracy.
 */
static u64 mcp251xfd_timestamp_mono_pair(u64 *raw, u64 *mono)
{
	u64 r0, r1, m, best;
	int i;

	preempt_disable();
	r0 = ktime_get_raw_ns();
	*mono = ktime_get_ns();
	r1 = ktime_get_raw_ns();
	preempt_enable();
	best = r1 - r0;
	*raw = r0 + best / 2;

	for (i = 1; i < 4 && best > 500; i++) {
		preempt_disable();
		r0 = ktime_get_raw_ns();
		m = ktime_get_ns();
		r1 = ktime_get_raw_ns();
		preempt_enable();
		if (r1 - r0 < best) {
			best = r1 - r0;
			*raw = r0 + best / 2;
			*mono = m;
		}
	}

	return best;
}

static void mcp251xfd_timestamp_mono_push(struct mcp251xfd_timestamp *ts,
					  u64 raw, u64 mono)
{
	ts->mono_head = (ts->mono_head + 1) % MCP251XFD_TIMESTAMP_MONO_HIST;
	ts->mono_hist[ts->mono_head].raw = raw;
	ts->mono_hist[ts->mono_head].mono = mono;
	if (ts->mono_count < MCP251XFD_TIMESTAMP_MONO_HIST)
		ts->mono_count++;
}

/* CLOCK_MONOTONIC_RAW time of a frame to the CLOCK_MONOTONIC time of the same
 * instant.
 *
 * Time synchronization steers CLOCK_MONOTONIC against the raw clock, at up to
 * a few percent right after a first NTP sync. A servo that tracks
 * CLOCK_MONOTONIC directly has to follow that steering and trails it. Here the
 * relation between the two clocks is read while frames are handled: a pair of
 * both clocks is added whenever a frame is newer than the newest pair, and a
 * frame's time is interpolated between the two points around it. A frame is
 * about one interrupt latency old when it is handled, so the steering it can
 * miss is the change in rate over that long.
 *
 * Points are only ever added, and every value returned lies on the line
 * through them. The line between two points is final once the newer one
 * exists, so a frame converts to the same value whenever it is handled, and
 * the result rises strictly with the frame's raw time.
 */
u64 mcp251xfd_timestamp_raw2mono(struct mcp251xfd_priv *priv, u64 raw_ns)
{
	struct mcp251xfd_timestamp *ts = &priv->timestamp;
	unsigned int i, idx, newer;
	u64 ns, back;

	spin_lock(&ts->mono_lock);

	if (!ts->mono_count || raw_ns > ts->mono_hist[ts->mono_head].raw) {
		u64 raw, mono, best, lead;

		best = mcp251xfd_timestamp_mono_pair(&raw, &mono);
		if (!ts->mono_count ||
		    ((best <= MCP251XFD_TIMESTAMP_MONO_PAIR_MAX_NS ||
		      raw_ns - ts->mono_hist[ts->mono_head].raw >
		      MCP251XFD_TIMESTAMP_MONO_LEAD_MAX_NS) &&
		     raw > ts->mono_hist[ts->mono_head].raw &&
		     mono > ts->mono_hist[ts->mono_head].mono))
			mcp251xfd_timestamp_mono_push(ts, raw, mono);

		/* Still past the newest point: the servo's estimate of the
		 * frame leads the host by its own error, microseconds at most.
		 * Make the frame a point of the line, carried from the newest
		 * one at the raw rate, so a later frame is interpolated through
		 * the value returned here and can never come out below it.
		 */
		idx = ts->mono_head;
		if (raw_ns > ts->mono_hist[idx].raw) {
			lead = raw_ns - ts->mono_hist[idx].raw;
			ns = ts->mono_hist[idx].mono + lead;
			if (lead <= MCP251XFD_TIMESTAMP_MONO_LEAD_MAX_NS)
				mcp251xfd_timestamp_mono_push(ts, raw_ns, ns);
			goto out;
		}
	}

	newer = ts->mono_head;
	if (raw_ns == ts->mono_hist[newer].raw) {
		ns = ts->mono_hist[newer].mono;
		goto out;
	}

	for (i = 1; i < ts->mono_count; i++) {
		idx = (ts->mono_head + MCP251XFD_TIMESTAMP_MONO_HIST - i) %
			MCP251XFD_TIMESTAMP_MONO_HIST;
		if (raw_ns >= ts->mono_hist[idx].raw) {
			ns = ts->mono_hist[idx].mono +
				mul_u64_u64_div_u64(raw_ns - ts->mono_hist[idx].raw,
						    ts->mono_hist[newer].mono -
						    ts->mono_hist[idx].mono,
						    ts->mono_hist[newer].raw -
						    ts->mono_hist[idx].raw);
			goto out;
		}
		newer = idx;
	}

	/* older than every point: carry the oldest one back at the raw rate */
	back = ts->mono_hist[newer].raw - raw_ns;
	ns = back < ts->mono_hist[newer].mono ?
		ts->mono_hist[newer].mono - back : 0;
out:
	spin_unlock(&ts->mono_lock);

	return ns;
}

static void mcp251xfd_timestamp_work(struct work_struct *work)
{
	struct mcp251xfd_priv *priv;

	priv = container_of(to_delayed_work(work), struct mcp251xfd_priv,
			    timestamp.work);
	mcp251xfd_timestamp_sync(priv);

	queue_delayed_work(system_unbound_wq, &priv->timestamp.work,
			   MCP251XFD_TIMESTAMP_SYNC_INTERVAL);
}

void mcp251xfd_timestamp_reset(struct mcp251xfd_priv *priv)
{
	struct mcp251xfd_timestamp *ts = &priv->timestamp;

	spin_lock(&ts->lock);
	write_seqcount_begin(&ts->seq);
	WRITE_ONCE(ts->cyc, 0);
	WRITE_ONCE(ts->ns, 0);
	WRITE_ONCE(ts->mult, ts->mult_nom);
	WRITE_ONCE(ts->mult_prev, ts->mult_nom);
	write_seqcount_end(&ts->seq);

	ts->mult_freq = ts->mult_nom;
	ts->last_host = 0;
	ts->last_sync_host = 0;
	ts->freq_ppb = 0;
	ts->width_min = U64_MAX;
	ts->start_width = U64_MAX;
	ts->synced = false;
	ts->anchored = false;
	ts->syncs = 0;
	ts->rejected = 0;
	ts->holdover = 0;
	ts->reanchored = 0;
	ts->offset_ns = 0;
	ts->width_ns = 0;
	spin_unlock(&ts->lock);
}

void mcp251xfd_timestamp_init(struct mcp251xfd_priv *priv)
{
	struct mcp251xfd_timestamp *ts = &priv->timestamp;

	/* a full 32-bit wrap, with headroom for the slope adjustment */
	clocks_calc_mult_shift(&ts->mult_nom, &ts->shift, priv->can.clock.freq,
			       NSEC_PER_SEC,
			       4 * (U32_MAX / priv->can.clock.freq));
	ts->half_period_ns = mul_u64_u32_shr(BIT_ULL(31), ts->mult_nom,
					     ts->shift);
	ts->reanchor_age_ns = ts->half_period_ns + 5 * NSEC_PER_SEC;

	spin_lock_init(&ts->lock);
	seqcount_spinlock_init(&ts->seq, &ts->lock);
	spin_lock_init(&ts->mono_lock);
	ts->mono_head = 0;
	ts->mono_count = 0;
	INIT_DELAYED_WORK(&ts->work, mcp251xfd_timestamp_work);

	mcp251xfd_timestamp_reset(priv);
}

/* Called right after the chip's TBC is enabled: anchor the map there. */
void mcp251xfd_timestamp_start(struct mcp251xfd_priv *priv)
{
	struct mcp251xfd_timestamp *ts = &priv->timestamp;
	unsigned long delay;
	u64 host, width;
	u32 cyc;
	int err;

	if (!mcp251xfd_timestamp_hw)
		return;

	err = mcp251xfd_timestamp_sample(priv, &cyc, &host, &width);
	if (err) {
		netdev_err(priv->ndev,
			   "Error %d while reading timestamp. HW timestamps may be inaccurate.",
			   err);
		cyc = 0;
		host = ktime_get_raw_ns();
	}

	spin_lock(&ts->lock);
	ts->mult_freq = mcp251xfd_timestamp_ppb_to_mult(ts, ts->freq_ppb);
	if (err) {
		ts->anchored = false;
		ts->start_width = U64_MAX;
	} else {
		ts->anchored = true;
		ts->start_width = width;
		ts->width_min = min(ts->width_min, width);
	}

	write_seqcount_begin(&ts->seq);
	WRITE_ONCE(ts->cyc, cyc);
	WRITE_ONCE(ts->ns, host);
	WRITE_ONCE(ts->mult, ts->mult_freq);
	WRITE_ONCE(ts->mult_prev, ts->mult_freq);
	write_seqcount_end(&ts->seq);

	ts->last_host = host;
	ts->last_sync_host = host;
	spin_unlock(&ts->lock);

	/* Stagger initial sync across up to 5 interfaces so controllers on a
	 * shared SPI bus do not burst in lockstep.
	 */
	delay = MCP251XFD_TIMESTAMP_SYNC_INTERVAL +
		(priv->ndev->ifindex % 5) *
		(MCP251XFD_TIMESTAMP_SYNC_INTERVAL / 5);
	queue_delayed_work(system_unbound_wq, &ts->work, delay);
}

void mcp251xfd_timestamp_stop(struct mcp251xfd_priv *priv)
{
	cancel_delayed_work_sync(&priv->timestamp.work);
}
