// SPDX-FileCopyrightText: 2026 RX6H
// SPDX-License-Identifier: GPL-3.0+

// RX6H: medidor por amostragem (decisions/2026-12-28-rx6h-ps2-alto-nivel.md).
// Liga so quando existe a pasta "rx6h_prof" na pasta de trabalho do emulador.
// Cada thread observada (EE, GS, GS back, VU1, IOP) recebe um sinal a cada 1 ms do
// proprio tempo de CPU; o tratador guarda o PC e o LR do host. Uma thread de escrita grava
// a cada 5 s rx6h_prof/<papel>_<tid>.bin, o /proc/self/maps e o mapa do JIT (perf map),
// para os dados ficarem no cartao mesmo se o emulador for morto (kill -9 do gptokeyb).

#include "Placement/Rx6hProf.h"

std::atomic<bool> Rx6hProf::g_counting{false};
std::atomic<unsigned long long> Rx6hProf::g_counters[Rx6hProf::CounterCount] = {};
std::atomic<unsigned long long> Rx6hProf::g_spu_reads[Rx6hProf::kSpuRegHist] = {};

#if defined(__linux__) && defined(__aarch64__)

#include <atomic>
#include <mutex>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <pthread.h>
#include <thread>
#include <chrono>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>

namespace
{
	constexpr const char* kDir = "rx6h_prof";
	constexpr long kIntervalNs = 1000000; // 1 ms de CPU da thread
	constexpr size_t kCap = 400000; // amostras por thread (6,4 MB); para ao encher

	struct Sample
	{
		unsigned long long pc;
		unsigned long long lr;
	};

	struct Slot
	{
		Sample* buf = nullptr;
		std::atomic<size_t> count{0};
		std::atomic<unsigned long long> lost{0};
		size_t written = 0;
		timer_t timer{};
		std::atomic<bool> active{false};
		std::atomic<bool> used{false};
		long tid = 0;
		char name[16] = {};
		char path[128] = {};
	};

	constexpr int kSlots = 8;
	Slot s_slots[kSlots];
	thread_local Slot* t_slot = nullptr;
	std::atomic<int> s_enabled{-1};
	std::atomic<bool> s_handler{false};
	std::atomic<bool> s_writer{false};
	std::mutex s_write_mutex;

	bool Enabled()
	{
		int e = s_enabled.load(std::memory_order_relaxed);
		if (e < 0)
		{
			struct stat st;
			e = (stat(kDir, &st) == 0 && S_ISDIR(st.st_mode)) ? 1 : 0;
			s_enabled.store(e, std::memory_order_relaxed);
			Rx6hProf::g_counting.store(e == 1, std::memory_order_relaxed);
		}
		return e == 1;
	}

	void Handler(int, siginfo_t*, void* uc)
	{
		Slot* s = t_slot;
		if (!s || !s->active.load(std::memory_order_relaxed))
			return;
		const size_t n = s->count.load(std::memory_order_relaxed);
		if (n >= kCap)
		{
			s->lost.fetch_add(1, std::memory_order_relaxed);
			return;
		}
		const mcontext_t& m = static_cast<ucontext_t*>(uc)->uc_mcontext;
		s->buf[n].pc = m.pc;
		s->buf[n].lr = m.regs[30];
		s->count.store(n + 1, std::memory_order_release);
	}

	void CopyFile(const char* from, const char* to)
	{
		FILE* in = std::fopen(from, "rb");
		if (!in)
			return;
		FILE* out = std::fopen(to, "wb");
		if (out)
		{
			char b[65536];
			size_t n;
			while ((n = std::fread(b, 1, sizeof(b), in)) > 0)
				std::fwrite(b, 1, n, out);
			std::fclose(out);
		}
		std::fclose(in);
	}

	// Acrescenta ao arquivo da thread as amostras novas e regrava o cabecalho.
	void Flush(Slot& s)
	{
		const size_t n = s.count.load(std::memory_order_acquire);
		FILE* f = std::fopen(s.path, s.written == 0 ? "wb" : "r+b");
		if (!f)
			return;
		// cabecalho: "RX6P", versao 1, intervalo em ns, amostras, perdidas
		const unsigned int magic = 0x50365852u, ver = 1;
		const unsigned long long interval = kIntervalNs, count = n, lost = s.lost.load();
		std::fwrite(&magic, 4, 1, f);
		std::fwrite(&ver, 4, 1, f);
		std::fwrite(&interval, 8, 1, f);
		std::fwrite(&count, 8, 1, f);
		std::fwrite(&lost, 8, 1, f);
		if (n > s.written)
		{
			std::fseek(f, 32 + static_cast<long>(s.written * sizeof(Sample)), SEEK_SET);
			std::fwrite(s.buf + s.written, sizeof(Sample), n - s.written, f);
			s.written = n;
		}
		std::fclose(f);
	}

	constexpr const char* kCounterNames[Rx6hProf::CounterCount] = {"gs_clear_calls", "gs_clear_fast_pages",
		"gs_clear_slow_calls", "gs_clear_slow_offset", "gs_clear_slow_px32", "gs_clear_slow_px24", "gs_clear_slow_px16", "gs_clear_checks", "gs_clear_check_bad", "spu_voices_playing", "spu_voices_stopped", "spu_lazy_skipped", "spu_lazy_checks", "spu_lazy_bad",
		"spu_time_async", "spu_time_read", "spu_time_write", "spu_time_dma", "spu_ticks", "spu_irq",
		"spu_sleep_irq", "spu_sleep_mod", "spu_sleep_vol", "spu_sleep_risky", "spu_sleep_now", "spu_sleep_ok",
		"spu_blocks", "spu_block_ticks", "spu_deferred", "spu_reads_nomix", "spu_walk_ticks", "spu_walk_stops",
		"spu_hz_playmode", "spu_hz_adma", "spu_hz_idt", "spu_hz_irq_input", "spu_hz_irq_bases", "spu_hz_irq_reverb",
		"spu_hz_irq_voices", "spu_hz_cap", "spu_hz_0", "spu_hz_1_15", "spu_hz_16_127", "spu_hz_128_up", "spu_flush_due",
		"spu_flush_dma"};

	// Uma linha por escrita (a cada 5 s): tempo e os contadores acumulados.
	void WriteCounters()
	{
		char path[64];
		std::snprintf(path, sizeof(path), "%s/contadores.csv", kDir);
		struct stat st;
		const bool fresh = stat(path, &st) != 0;
		FILE* f = std::fopen(path, "a");
		if (!f)
			return;
		if (fresh)
		{
			std::fprintf(f, "t_ms");
			for (const char* n : kCounterNames)
				std::fprintf(f, ",%s", n);
			std::fprintf(f, "\n");
		}
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		std::fprintf(f, "%lld", static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000);
		for (int i = 0; i < Rx6hProf::CounterCount; i++)
			std::fprintf(f, ",%llu", Rx6hProf::g_counters[i].load(std::memory_order_relaxed));
		std::fprintf(f, "\n");
		std::fclose(f);
	}

	// Leituras de registro do SPU2: endereco (mem & 0xFFF) e total acumulado, so os que foram lidos.
	void WriteSpuReads()
	{
		char path[64];
		std::snprintf(path, sizeof(path), "%s/spu_leituras.csv", kDir);
		FILE* f = std::fopen(path, "w");
		if (!f)
			return;
		std::fprintf(f, "mem,leituras\n");
		for (int i = 0; i < Rx6hProf::kSpuRegHist; i++)
		{
			const unsigned long long n = Rx6hProf::g_spu_reads[i].load(std::memory_order_relaxed);
			if (n)
				std::fprintf(f, "0x%03x,%llu\n", i << 1, n);
		}
		std::fclose(f);
	}

	void FlushAll()
	{
		std::unique_lock lock(s_write_mutex);
		WriteCounters();
		WriteSpuReads();
		for (Slot& s : s_slots)
			if (s.used.load(std::memory_order_acquire))
				Flush(s);
		char path[64];
		std::snprintf(path, sizeof(path), "%s/maps.txt", kDir);
		CopyFile("/proc/self/maps", path);
		char jit[64];
		std::snprintf(jit, sizeof(jit), "/tmp/perf-%d.map", static_cast<int>(getpid()));
		std::snprintf(path, sizeof(path), "%s/jit.map", kDir);
		CopyFile(jit, path);
	}

	void Writer()
	{
		pthread_setname_np(pthread_self(), "RX6H prof");
		for (;;)
		{
			std::this_thread::sleep_for(std::chrono::seconds(5));
			FlushAll();
		}
	}
} // namespace

void Rx6hProf::ThreadStart(const char* name)
{
	if (!Enabled() || t_slot)
		return;

	if (!s_handler.exchange(true))
	{
		struct sigaction sa = {};
		sa.sa_sigaction = Handler;
		sa.sa_flags = SA_SIGINFO | SA_RESTART;
		sigemptyset(&sa.sa_mask);
		sigaction(SIGPROF, &sa, nullptr);
	}

	Slot* s = nullptr;
	{
		std::unique_lock lock(s_write_mutex);
		for (Slot& c : s_slots)
		{
			if (!c.used.load() && !c.buf)
			{
				s = &c;
				break;
			}
		}
		if (!s)
			return;
		s->buf = static_cast<Sample*>(std::calloc(kCap, sizeof(Sample)));
		if (!s->buf)
			return;
		s->count.store(0);
		s->lost.store(0);
		s->written = 0;
		s->tid = static_cast<long>(syscall(SYS_gettid));
		std::snprintf(s->name, sizeof(s->name), "%s", name);
		std::snprintf(s->path, sizeof(s->path), "%s/%s_%ld.bin", kDir, s->name, s->tid);
	}

	clockid_t clk;
	if (pthread_getcpuclockid(pthread_self(), &clk) != 0)
		clk = CLOCK_THREAD_CPUTIME_ID;

	struct sigevent sev = {};
	sev.sigev_notify = SIGEV_THREAD_ID;
	sev.sigev_signo = SIGPROF;
	sev._sigev_un._tid = static_cast<pid_t>(s->tid);
	if (timer_create(clk, &sev, &s->timer) != 0)
	{
		std::unique_lock lock(s_write_mutex);
		std::free(s->buf);
		s->buf = nullptr;
		return;
	}
	t_slot = s;
	s->active.store(true);
	s->used.store(true, std::memory_order_release);

	if (!s_writer.exchange(true))
		std::thread(Writer).detach();

	struct itimerspec its = {};
	its.it_interval.tv_nsec = kIntervalNs;
	its.it_value.tv_nsec = kIntervalNs;
	timer_settime(s->timer, 0, &its, nullptr);
}

void Rx6hProf::ThreadStop()
{
	Slot* s = t_slot;
	if (!s)
		return;
	s->active.store(false);
	timer_delete(s->timer);
	t_slot = nullptr;

	std::unique_lock lock(s_write_mutex);
	Flush(*s);
	s->used.store(false);
	std::free(s->buf);
	s->buf = nullptr;
}

#else

void Rx6hProf::ThreadStart(const char*)
{
}

void Rx6hProf::ThreadStop()
{
}

#endif
