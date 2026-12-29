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
		// Por que uma voz parada nao pode dormir (contado quando a voz e processada e ficaria parada).
		SpuSleepIrq, // o endereco de IRQ de um core e o bloco que a voz le a cada tick
		SpuSleepMod, // voz modulada
		SpuSleepVol, // volume deslizando
		SpuSleepRisky, // bloco numa area que o mixer escreve (0x400-0x1FFF, reverb)
		SpuSleepNow, // a voz le palavra nova ja no proximo tick
		SpuSleepOk, // dormiu
		SpuBlocks, // blocos calculados voz por voz
		SpuBlockTicks, // ticks dentro desses blocos
		SpuDeferred, // chamadas da IOP adiadas (nada calculado)
		SpuReadsNoMix, // leituras de registro respondidas sem calcular
		SpuWalkTicks, // ticks de vozes paradas feitos de leitura em leitura
		SpuWalkStops, // vezes que a voz parada teve de voltar ao tick a tick no meio do bloco
		// Horizonte do som em blocos: quem deu o menor valor a cada calculo, e quanto deu.
		SpuHzPlayMode, // PlayMode com bit 2, 4 ou 8, ou arcade
		SpuHzAdma, // troca de metade do anel de auto-DMA
		SpuHzIdt, // fim da transferencia simulada
		SpuHzIrqInput, // IRQA na entrada
		SpuHzIrqBases, // IRQA nas saidas do mixer
		SpuHzIrqReverb, // IRQA no reverb
		SpuHzIrqVoices, // IRQA ao alcance de alguma voz
		SpuHzCap, // o teto
		SpuHz0, // horizonte 0
		SpuHz1to15,
		SpuHz16to127,
		SpuHz128up,
		SpuFlushDue, // SPU2async/leitura que passou do horizonte
		SpuFlushDma, // fim de DMA devido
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
		{
			// Um so escritor (a thread que roda a IOP): carregar e gravar sai bem mais barato que um somar atomico.
			auto& a = g_spu_reads[(mem & 0xFFFu) >> 1];
			a.store(a.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
		}
	}

	inline void Count(Counter c, unsigned long long n = 1)
	{
		if (g_counting.load(std::memory_order_relaxed))
		{
			// Cada contador tem um so escritor (os do GS na thread do GS, os do SPU2 na thread que roda a IOP): carregar e
			// gravar sai bem mais barato que um somar atomico (que custou 2,3% da EE).
			g_counters[c].store(g_counters[c].load(std::memory_order_relaxed) + n, std::memory_order_relaxed);
		}
	}
} // namespace Rx6hProf
