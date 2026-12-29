// SPDX-FileCopyrightText: 2026 RX6H
// SPDX-License-Identifier: GPL-3.0+

#pragma once

#include <atomic>

// RX6H: medidor por amostragem das threads do emulador e contadores (ver Rx6hProf.cpp).
namespace Rx6hProf
{
	void ThreadStart(const char* name);
	void ThreadStop();

	enum Counter : int
	{
		GsClearCalls,
		GsClearFastPages,
		GsClearSlowCalls,
		GsClearSlowOffset,
		GsClearSlowPx32,
		GsClearSlowPx24,
		GsClearSlowPx16,
		SpuTimeAsync,
		SpuTimeRead,
		SpuTimeWrite,
		SpuTimeDma,
		SpuTicks,
		SpuIrq,
		CounterCount
	};

	// Ligados so quando o medidor esta ligado (pasta rx6h_prof).
	extern std::atomic<bool> g_counting;
	extern std::atomic<unsigned long long> g_counters[CounterCount];

	inline void Count(Counter c, unsigned long long n = 1)
	{
		if (g_counting.load(std::memory_order_relaxed))
			g_counters[c].fetch_add(n, std::memory_order_relaxed);
	}
} // namespace Rx6hProf
