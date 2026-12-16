/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Copyright (c) 2026 Harbin Institute of Technology
 */
#ifndef _TCP_MYTCP_H
#define _TCP_MYTCP_H

#include <linux/types.h>

struct mytcp {
	u64 time_last;
	u64 time_now;
	u32 beg_snd_nxt;
	u32 cwnd_last;
	u32 one_full_ronund_send;
	u32 threshold;
	u32 cwnd_hold;
	u32 full_flag_1;
	u32 full_flag_2;
	u32 full_flag_3;
	u32 throughput_now;
	u32 max_queue_within_t;
	u32 min_queue_within_t;
	u32 max_local_queue;
	u32 cwnd_first;
	u32 min_queue;
	u32 min_rtt;
	u8 cong_flag;
	bool pacing_owned;
	bool batch_owned;
};

#endif /* _TCP_MYTCP_H */
