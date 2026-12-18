// SPDX-License-Identifier: GPL-2.0
/*
 * Copyright (c) 2026 Harbin Institute of Technology
 */
#include <linux/math64.h>
#include <linux/module.h>
#include <net/tcp.h>

#include "tcp_qcc.h"

static const u32 mytcp_min_queue_budget = 10;
static const u32 mytcp_pipe_budget_us = 1000;
static unsigned int acked_gain = 3;
module_param(acked_gain, uint, 0444);
MODULE_PARM_DESC(acked_gain, "ACK credit gain (clamped to 1..3)");

static void tcp_mytcp_init(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct mytcp *mytcp = inet_csk_ca(sk);

	memset(mytcp, 0, sizeof(*mytcp));
	mytcp->min_queue_within_t = 1000;
	mytcp->min_rtt = 1000000;
	mytcp->beg_snd_nxt = tp->snd_nxt;
	mytcp->cwnd_hold = tcp_snd_cwnd(tp);
	mytcp->time_last = ktime_get_ns();
	tp->mytcp_wmem_last = 0;
	tp->mytcp_wmem = 0;
	tp->mytcp_est_rq = 0;
	tp->mytcp_est_queue = 0;
	tp->mytcp_est_max_queue = 0;
	tp->mytcp_est_max_queue_real = 0;
	tp->mytcp_est_queue_last = 0;
	tp->mytcp_wmem_add_flag = false;
	tp->mytcp_round_flag = false;
	tp->mytcp_ece_flag = false;
	tp->mytcp_bytes_send = 0;
	tp->mytcp_acked_bytes = 0;
	tp->mytcp_acked_seq_last = tp->snd_una;
	tp->exit_slow_start_flag = false;
	tp->my_ip_rtt = 0;
	tp->mytcp_average_rtt = 0;
	tp->mytcp_this_rtt_count = 0;
	tp->mytcp_enable_flag = true;
}

static void tcp_mytcp_release(struct sock *sk)
{
	struct mytcp *mytcp = inet_csk_ca(sk);

	tcp_sk(sk)->mytcp_enable_flag = false;
	if (mytcp->pacing_owned &&
	    cmpxchg(&sk->sk_pacing_status, SK_PACING_NEEDED, SK_PACING_NONE) == SK_PACING_NEEDED &&
	    mytcp->batch_owned && READ_ONCE(sk->sk_pacing_shift) == 8)
		sk_pacing_shift_update(sk, 10);
}

static void tcp_mytcp_in_ack_event(struct sock *sk, u32 flags)
{
	tcp_sk(sk)->mytcp_ece_flag = !!(flags & CA_ACK_ECE);
}

static void tcp_mytcp_pkts_acked(struct sock *sk, const struct ack_sample *sample)
{
	struct mytcp *mytcp = inet_csk_ca(sk);
	struct tcp_sock *tp = tcp_sk(sk);
	u32 kernel_min_rtt;

	if (sample->rtt_us < 0) {
		tp->my_ip_rtt = 0;
		return;
	}
	tp->my_ip_rtt = sample->rtt_us;
	kernel_min_rtt = tcp_min_rtt(tp);
	if (kernel_min_rtt && kernel_min_rtt != U32_MAX)
		mytcp->min_rtt = min(mytcp->min_rtt, kernel_min_rtt);
	mytcp->min_rtt = min_t(u32, mytcp->min_rtt, sample->rtt_us);
}

static u32 tcp_mytcp_ssthresh(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct mytcp *ca = inet_csk_ca(sk);
	u32 target = max_t(u32, div_u64((u64)tcp_snd_cwnd(tp) * 717, 1024), 2);

	ca->cwnd_hold = min(ca->cwnd_hold, target);
	ca->cwnd_first = min(ca->cwnd_first, target);
	return target;
}

static bool mytcp_remote_queue_mode(struct sock *sk)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct mytcp *ca = inet_csk_ca(sk);
	u32 srtt_us = tp->srtt_us >> 3;

	return ca->min_rtt >= mytcp_pipe_budget_us && (u64)srtt_us > (u64)ca->min_rtt * 8U &&
	       srtt_us - ca->min_rtt > 20000U && ca->min_queue == 0 && !tp->lost_out &&
	       inet_csk(sk)->icsk_ca_state == TCP_CA_Open;
}

static bool mytcp_lossy_history(const struct tcp_sock *tp)
{
	return tp->delivered >= 32U && tp->total_retrans >= 4U &&
	       (u64)tp->total_retrans * 64U >= (u64)tp->delivered;
}

static bool mytcp_needs_queue_probe(struct sock *sk)
{
	const struct tcp_sock *tp = tcp_sk(sk);

	return mytcp_lossy_history(tp) || tp->snd_cwnd <= 64U;
}

static void mytcp_adjust_local_cwnd(struct sock *sk, bool cwnd_limited, bool ai_used)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct mytcp *mytcp = inet_csk_ca(sk);
	u32 fresh_local_rq, local_reduction_rq;

	if (mytcp->min_queue_within_t > 0 && mytcp->min_queue_within_t < mytcp->threshold) {
		mytcp->cwnd_first = tcp_snd_cwnd(tp);
		return;
	}

	fresh_local_rq = refcount_read(&sk->sk_wmem_alloc) / TCP_MYTCP_QUEUE_UNIT_BYTES;
	local_reduction_rq = min(mytcp->min_queue_within_t, fresh_local_rq);
	if (local_reduction_rq > mytcp->threshold) {
		u32 more_cwnd = local_reduction_rq - mytcp->threshold;

		if (mytcp->throughput_now && tp->mss_cache &&
		    tp->mytcp_average_rtt > mytcp->min_rtt &&
		    tp->mytcp_average_rtt - mytcp->min_rtt > 20000) {
			u32 more_rtt = tp->mytcp_average_rtt - mytcp->min_rtt - 20000;
			u64 extra = div64_u64((u64)mytcp->throughput_now * 2 * more_rtt,
					      (u64)tp->mss_cache * 8);
			u32 more_cwnd_in_air = min_t(u64, extra, U32_MAX);

			if (mytcp->cwnd_last > more_cwnd_in_air / 2)
				mytcp->cwnd_last = max(mytcp->cwnd_last - more_cwnd_in_air / 2,
						       mytcp->cwnd_last / 2);
		}
		if (more_cwnd < mytcp->cwnd_last)
			tp->snd_cwnd = max(mytcp->cwnd_last - more_cwnd, 10U);
		else
			tp->snd_cwnd = tp->snd_cwnd > 10 ? tp->snd_cwnd - 10 : 10;
	}

	if (!mytcp->min_queue_within_t && cwnd_limited && !ai_used) {
		u32 probe_step = mytcp->threshold;

		if (tp->mytcp_average_rtt > mytcp->min_rtt &&
		    tp->mytcp_average_rtt - mytcp->min_rtt > 20000)
			probe_step = 8;
		tp->snd_cwnd = min_t(u64, (u64)mytcp->cwnd_last + probe_step, tp->snd_cwnd_clamp);
	}
}

static void tcp_mytcp_cong_avoid(struct sock *sk, u32 ack, u32 acked)
{
	struct tcp_sock *tp = tcp_sk(sk);
	struct mytcp *mytcp = inet_csk_ca(sk);
	bool cwnd_limited = tcp_is_cwnd_limited(sk);
	bool ai_used = false;

	mytcp->cwnd_last = tp->snd_cwnd;

	mytcp->max_local_queue = tp->mytcp_est_max_queue_real;

	if (mytcp->max_local_queue > mytcp->max_queue_within_t)
		mytcp->max_queue_within_t = mytcp->max_local_queue;

	mytcp->min_queue_within_t = tp->mytcp_est_rq;

	mytcp->min_queue = tp->mytcp_est_rq;

	if (mytcp->min_queue_within_t > 0 &&
	    mytcp->max_queue_within_t > mytcp->min_queue_within_t) {
		mytcp->one_full_round_send = mytcp->max_queue_within_t - mytcp->min_queue_within_t;
		mytcp->threshold = (mytcp->one_full_round_send * 5) / 100;

		if (mytcp_min_queue_budget > mytcp->threshold)
			mytcp->threshold = mytcp_min_queue_budget;
	} else {
		mytcp->threshold = mytcp_min_queue_budget;
	}

	if (mytcp->min_rtt >= 25000U && (tp->srtt_us >> 3) >= mytcp->min_rtt &&
	    tp->delivered >= 32U) {
		u32 pacing_before = READ_ONCE(sk->sk_pacing_status);

		if (pacing_before == SK_PACING_NONE) {
			pacing_before =
				cmpxchg(&sk->sk_pacing_status, SK_PACING_NONE, SK_PACING_NEEDED);
			if (pacing_before == SK_PACING_NONE)
				mytcp->pacing_owned = true;
		}

		if (pacing_before == SK_PACING_NONE && READ_ONCE(sk->sk_pacing_shift) == 10) {
			sk_pacing_shift_update(sk, 8);
			mytcp->batch_owned = true;
		}
	}

	if (cwnd_limited && mytcp_remote_queue_mode(sk) &&
	    (tp->exit_slow_start_flag == 1 || !tcp_in_slow_start(tp))) {
		u32 gain = clamp_t(u32, READ_ONCE(acked_gain), 1U, 3U);
		u32 credits;

		if (mytcp->min_rtt >= 30000U && mytcp_needs_queue_probe(sk))
			gain = 10U;
		credits = min_t(u64, (u64)acked * gain, U32_MAX);
		tcp_cong_avoid_ai(tp, tp->snd_cwnd, credits);
		mytcp->cwnd_last = tp->snd_cwnd;
		mytcp->cwnd_hold = tp->snd_cwnd;
		ai_used = true;
	}

	if (tcp_in_slow_start(tp) && tp->exit_slow_start_flag != 1) {
		if (cwnd_limited)
			tcp_slow_start(tp, acked);
		mytcp->cwnd_hold = tp->snd_cwnd;
	}

	if (tp->mytcp_average_rtt > mytcp->min_rtt &&
	    tp->mytcp_average_rtt - mytcp->min_rtt > 20000) {
		tp->exit_slow_start_flag = 1;
	}

	if (!tp->mytcp_ece_flag) {
		if (tp->mytcp_round_flag >= 1 && tcp_in_slow_start(tp) &&
		    tp->exit_slow_start_flag != 1) {
			tp->mytcp_round_flag = 0;
			if (tcp_in_slow_start(tp)) {
				int flag_count = 0;

				mytcp->full_flag_3 = mytcp->full_flag_2;
				mytcp->full_flag_2 = mytcp->full_flag_1;
				mytcp->min_queue_within_t = tp->mytcp_est_rq;
				mytcp->full_flag_1 = mytcp->min_queue_within_t;

				if (mytcp->full_flag_1 > mytcp->threshold)
					flag_count++;
				if (mytcp->full_flag_2 > mytcp->threshold)
					flag_count++;
				if (mytcp->full_flag_3 > mytcp->threshold)
					flag_count++;

				if ((tp->mytcp_average_rtt > mytcp->min_rtt &&
				     tp->mytcp_average_rtt - mytcp->min_rtt > 20000) ||
				    (flag_count >= 3 && tp->mytcp_est_max_queue_real > 50) ||
				    mytcp->full_flag_1 > 80) {
					mytcp->cwnd_first = tp->snd_cwnd;

					tp->snd_ssthresh = mytcp->cwnd_first / 2;
					mytcp->time_last = ktime_get_ns();
					mytcp->beg_snd_nxt = tp->snd_nxt;
					tp->mytcp_bytes_send = 0;
					tp->mytcp_acked_seq_last = ack;
					tp->exit_slow_start_flag = 1;
				}
			}

			mytcp->max_queue_within_t = 0;
			tp->mytcp_est_queue_last = 0;
			tp->mytcp_est_max_queue = 0;
			tp->mytcp_est_max_queue_real = 0;

			mytcp->cwnd_hold = tp->snd_cwnd;
		} else if (tp->mytcp_round_flag >= 1 &&
			   (tp->exit_slow_start_flag == 1 || !tcp_in_slow_start(tp))) {
			tp->mytcp_round_flag = 0;

			if (mytcp->cong_flag == 3) {
				if (tp->exit_slow_start_flag == 1 && mytcp->cwnd_first > 0)
					tp->snd_cwnd = mytcp->cwnd_first;

				mytcp->cong_flag = 99;
			} else if (mytcp->cong_flag < 3) {
				if (tp->exit_slow_start_flag == 1 && mytcp->cwnd_first > 0)
					tp->snd_cwnd = mytcp->cwnd_first;
				mytcp->cong_flag++;
			} else {
				mytcp_adjust_local_cwnd(sk, cwnd_limited, ai_used);
			}

			mytcp->max_queue_within_t = 0;
			tp->mytcp_est_queue_last = 0;
			tp->mytcp_est_max_queue = 0;
			tp->mytcp_est_max_queue_real = 0;

			if (tp->snd_cwnd < 10)
				tp->snd_cwnd = 10;
			else if (tp->snd_cwnd > tp->snd_cwnd_clamp)
				tp->snd_cwnd = tp->snd_cwnd_clamp;

			mytcp->cwnd_hold = tp->snd_cwnd;
		} else {
			tp->snd_cwnd = mytcp->cwnd_hold;
		}
	}

	if (after(ack, mytcp->beg_snd_nxt)) {
		mytcp->beg_snd_nxt = tp->snd_nxt;
		tp->mytcp_this_rtt_count = 0;
		if (tp->exit_slow_start_flag == 1 || !tcp_in_slow_start(tp)) {
			int packets_in_air = 0;
			int rq_wire;
			int extra_cwnd;

			u32 wire_cwnd_before = tp->snd_cwnd;

			u64 interval_us, pipe_packets = 0;
			u64 pipe_bytes;
			u32 srtt_us = tp->srtt_us >> 3;
			u32 pipe_rtt_us = max_t(u32, mytcp->min_rtt, mytcp_pipe_budget_us);

			mytcp->time_now = ktime_get_ns();

			tp->mytcp_acked_bytes = ack - tp->mytcp_acked_seq_last;
			interval_us = div_u64(mytcp->time_now - mytcp->time_last, NSEC_PER_USEC);
			if (!interval_us)
				goto reset_round;
			mytcp->throughput_now =
				min_t(u64, div64_u64((u64)tp->mytcp_bytes_send * 8, interval_us),
				      U32_MAX);

			pipe_bytes = tp->mytcp_bytes_send;

			if (mytcp->min_rtt >= 25000U && srtt_us >= mytcp->min_rtt &&
			    tp->mytcp_acked_bytes && !mytcp_remote_queue_mode(sk)) {
				pipe_bytes = tp->mytcp_acked_bytes;
			}

			if (mytcp_remote_queue_mode(sk)) {
				pipe_rtt_us = srtt_us;

				if (mytcp->min_rtt >= 30000U && !mytcp_needs_queue_probe(sk))
					pipe_rtt_us = min_t(u32, srtt_us, mytcp->min_rtt + 20000U);

				pipe_bytes = tp->mytcp_acked_bytes;
			}

			if (interval_us && tp->mss_cache)
				pipe_packets = div64_u64(pipe_bytes * 2 * pipe_rtt_us,
							 interval_us * tp->mss_cache);

			if (tp->mytcp_bytes_send && interval_us && tp->mss_cache > 0) {
				packets_in_air = min_t(u64, pipe_packets, INT_MAX);

				rq_wire = max_t(s64,
						(s64)tp->packets_out - mytcp->min_queue -
							packets_in_air,
						0);
			} else {
				rq_wire = 0;
			}

			if (rq_wire > mytcp->threshold)
				extra_cwnd = rq_wire - mytcp->threshold;
			else
				extra_cwnd = 0;

			tp->snd_cwnd = max(mytcp->cwnd_last > (u32)extra_cwnd ?
						   mytcp->cwnd_last - (u32)extra_cwnd :
						   0U,
					   tp->snd_cwnd / 2);

			if (extra_cwnd == 0 && wire_cwnd_before > mytcp->cwnd_last &&
			    tp->mytcp_average_rtt >= mytcp->min_rtt &&
			    tp->mytcp_average_rtt - mytcp->min_rtt <= 20000 && !tp->lost_out &&
			    inet_csk(sk)->icsk_ca_state == TCP_CA_Open) {
				tp->snd_cwnd = wire_cwnd_before;
			}

			{
				u64 cap_packets_in_air = pipe_packets;
				u64 bdp_cap;

				if (mytcp->min_rtt >= 1000U)
					bdp_cap = cap_packets_in_air / 2 + mytcp->threshold;
				else
					bdp_cap = cap_packets_in_air * 2;

				if (tp->mytcp_average_rtt >= mytcp->min_rtt &&
				    tp->mytcp_average_rtt - mytcp->min_rtt <= 20000 &&
				    !tp->lost_out && inet_csk(sk)->icsk_ca_state == TCP_CA_Open)
					bdp_cap += 2;

				if (tp->snd_cwnd > bdp_cap)
					tp->snd_cwnd = min_t(u64, bdp_cap, U32_MAX);
			}
reset_round:
			if (tp->snd_cwnd < 10)
				tp->snd_cwnd = 10;

			tp->mytcp_bytes_send = 0;
			tp->mytcp_acked_seq_last = ack;
			mytcp->time_last = mytcp->time_now;
			mytcp->cwnd_hold = tp->snd_cwnd;
		} else {
			tp->snd_cwnd = mytcp->cwnd_hold;
		}
	} else {
		if (tp->my_ip_rtt) {
			u64 samples = (u64)tp->mytcp_this_rtt_count + 1;
			u64 rtt_sum = (u64)tp->mytcp_average_rtt * tp->mytcp_this_rtt_count +
				      tp->my_ip_rtt;

			tp->mytcp_average_rtt = div64_u64(rtt_sum, samples);
			tp->mytcp_this_rtt_count = min_t(u64, samples, U32_MAX);
		}

		tp->snd_cwnd = mytcp->cwnd_hold;
	}
}

static struct tcp_congestion_ops tcp_mytcp __read_mostly = {
	.init = tcp_mytcp_init,
	.ssthresh = tcp_mytcp_ssthresh,
	.undo_cwnd = tcp_reno_undo_cwnd,
	.cong_avoid = tcp_mytcp_cong_avoid,
	.pkts_acked = tcp_mytcp_pkts_acked,
	.in_ack_event = tcp_mytcp_in_ack_event,
	.release = tcp_mytcp_release,

	.owner = THIS_MODULE,
	.name = "mytcp",
};

static int __init tcp_mytcp_register(void)
{
	BUILD_BUG_ON(sizeof(struct mytcp) > ICSK_CA_PRIV_SIZE);
	return tcp_register_congestion_control(&tcp_mytcp);
}

static void __exit tcp_mytcp_unregister(void)
{
	tcp_unregister_congestion_control(&tcp_mytcp);
}

module_init(tcp_mytcp_register);
module_exit(tcp_mytcp_unregister);

MODULE_AUTHOR("LLG");
MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("TCP mytcp");
MODULE_VERSION("D60");
