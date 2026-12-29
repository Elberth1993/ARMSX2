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
		GsClearChecks,
		GsClearCheckBad,
		SpuVoicesPlaying,
		SpuVoicesStopped,
		SpuLazySkipped,
		SpuLazyChecks,
		SpuLazyBad,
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

	// Histograma das leituras de registro do SPU2 (indice = endereco & 0xFFF, em palavras de 16 bits).
	constexpr int kSpuRegHist = 2048;
	extern std::atomic<unsigned long long> g_spu_reads[kSpuRegHist];
	inline void CountSpuRead(unsigned int mem)
	{
		if (g_counting.load(std::memory_order_relaxed))
			g_spu_reads[(mem & 0xFFFu) >> 1].fetch_add(1, std::memory_order_relaxed);
	}

	inline void Count(Counter c, unsigned long long n = 1)
	{
		if (g_counting.load(std::memory_order_relaxed))
			g_counters[c].fetch_add(n, std::memory_order_relaxed);
	}
} // namespace Rx6hProf
