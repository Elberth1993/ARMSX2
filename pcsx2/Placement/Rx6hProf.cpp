// SPDX-FileCopyrightText: 2026 RX6H
// SPDX-License-Identifier: GPL-3.0+

// RX6H: medidor por amostragem (decisions/2026-12-28-rx6h-ps2-alto-nivel.md).
// Liga so quando existe a pasta "rx6h_prof" na pasta de trabalho do emulador.
// Cada thread observada (EE, GS, GS back, VU1, IOP) recebe um sinal a cada 1 ms do
// proprio tempo de CPU; o tratador guarda o PC e o LR do host. Uma thread de escrita grava
// a cada 5 s rx6h_prof/<papel>_<tid>.bin, o /proc/self/maps e o mapa do JIT (perf map),
// para os dados ficarem no cartao mesmo se o emulador for morto (kill -9 do gptokeyb).

#include "Placement/Rx6hProf.h"
#include "Counters.h"
#include "Memory.h"
#include "GS/GSPerfMon.h"
#include "GS/GSUtil.h"
#include "IopThread/IopThreadVm.h"

std::atomic<bool> Rx6hProf::g_counting{false};
std::atomic<unsigned long long> Rx6hProf::g_counters[Rx6hProf::CounterCount] = {};
std::atomic<unsigned long long> Rx6hProf::g_spu_reads[Rx6hProf::kSpuRegHist] = {};

#if defined(__linux__) && defined(__aarch64__)

#include <algorithm>
#include <atomic>
#include <mutex>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <ctime>
#include <pthread.h>
#include <thread>
#include <chrono>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__aarch64__) || defined(_M_ARM64)
extern std::atomic<u8*> g_rx6h_ee_rec_ptr;
extern std::atomic<u8*> g_rx6h_ee_cold_ptr;
u8* Rx6hEeColdBase();
#endif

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
		"spu_hz_playmode", "spu_hz_key", "spu_hz_adma", "spu_hz_idt", "spu_hz_irq_input", "spu_hz_irq_bases", "spu_hz_irq_reverb",
		"spu_hz_irq_voices", "spu_hz_cap", "spu_hz_0", "spu_hz_1_15", "spu_hz_16_127", "spu_hz_128_up", "spu_flush_due",
		"spu_flush_dma",
		"gs_draws",
		"gs_draw_indices",
		"gs_flush_unknown",
		"gs_flush_reset",
		"gs_flush_contextchange",
		"gs_flush_clutchange",
		"gs_flush_gstransfer",
		"gs_flush_uploaddirtytex",
		"gs_flush_uploaddirtyframe",
		"gs_flush_uploaddirtyzbuf",
		"gs_flush_localtolocalmove",
		"gs_flush_downloadfifo",
		"gs_flush_savestate",
		"gs_flush_loadstate",
		"gs_flush_autoflush",
		"gs_flush_vsync",
		"gs_flush_gsreopen",
		"gs_flush_vertexcount",
		"gs_dirty_alpha",
		"gs_dirty_clamp",
		"gs_dirty_colclamp",
		"gs_dirty_dimx",
		"gs_dirty_dthe",
		"gs_dirty_fba",
		"gs_dirty_fogcol",
		"gs_dirty_frame",
		"gs_dirty_miptbp1",
		"gs_dirty_miptbp2",
		"gs_dirty_pabe",
		"gs_dirty_prim",
		"gs_dirty_scanmsk",
		"gs_dirty_scissor",
		"gs_dirty_test",
		"gs_dirty_tex0",
		"gs_dirty_tex1",
		"gs_dirty_texa",
		"gs_dirty_xyoffset",
		"gs_dirty_zbuf",
		"gs_dirty_none",
		"gs_lot_1_6",
		"gs_lot_7_60",
		"gs_lot_61_600",
		"gs_lot_601_up",
		"gs_prim_point",
		"gs_prim_line",
		"gs_prim_tri",
		"gs_prim_sprite"};

	// Colunas que vem de fora do medidor, lidas na hora da escrita (cada uma tem um so escritor; o valor e aproximado,
	// mas so cresce): o medidor do GS (pedidos a Mali), o numero do quadro, a espera do EE pela IOP e as regras do limite.
	constexpr const char* kIopNames[] = {"iop_lag_spins", "iop_lag_stall_ns", "iop_lag_spins_parked", "iop_lag_parked_stall_ns",
		"iop_lag_spins_idle", "iop_lag_idle_stall_ns", "iop_emu_holds", "iop_emu_hold_stall_ns", "iop_near_wait_ns",
		"iop_ee_event_tests", "iop_parks", "iop_idle_ns", "iop_slices", "iop_items_applied", "iop_idle_waits", "iop_sif_ee_pumps",
		"iop_sif_deferred", "iop_hold_requests", "iop_spin_lt20us", "iop_spin_20_100us", "iop_spin_100_500us", "iop_spin_ge500us",
		"iop_hold_entries", "iop_hold_behind_cycles", "iop_hold_catchup_ns",
		"iop_ee_ff_wait_loop", "iop_ee_ff_timeout_loop", "iop_ee_ff_interpreter", "iop_ev_behind_cycles", "iop_ev_behind_samples",
		"iop_rule_window", "iop_rule_idle_out", "iop_rule_idle_any", "iop_rule_stream", "iop_rule_boot", "iop_rule_mailbox",
		"iop_rule_poll", "iop_rule_none", "iop_lag_spins_ff", "iop_lag_stall_ns_ff", "iop_sifstop_partial", "iop_sifstop_full",
		"iop_sifstop_saved_cycles", "iop_sifstop_mc_full"};
	constexpr const char* kRuleNames[IopThread::LagRule::kCount] = {"window", "idle_out", "idle_any", "stream", "boot", "mailbox", "poll"};

	void WriteExtraHeader(FILE* f)
	{
		std::fprintf(f, ",frame");
		for (int i = 0; i < GSPerfMon::CounterLast; i++)
		{
			std::fprintf(f, ",pm_");
			for (const char* c = GSUtil::GetPerfMonCounterName(static_cast<GSPerfMon::counter_t>(i), true); c && *c; c++)
				std::fputc((*c == ' ' || *c == ',') ? '_' : *c, f);
			std::fprintf(f, "_%d", i);
		}
		for (const char* n : kIopNames)
			std::fprintf(f, ",%s", n);
		std::fprintf(f, ",rules_mask,rules_tight,rules_tests,rules_cycles");
		for (const char* n : kRuleNames)
			std::fprintf(f, ",rule_%s_tests,rule_%s_cycles,rule_%s_on", n, n, n);
	}

	void WriteExtraValues(FILE* f)
	{
		std::fprintf(f, ",%u", static_cast<unsigned>(g_FrameCount));
		for (int i = 0; i < GSPerfMon::CounterLast; i++)
			std::fprintf(f, ",%llu", static_cast<unsigned long long>(g_perfmon.GetCounter(static_cast<GSPerfMon::counter_t>(i))));
		const IopThread::Stats s = IopThread::GetStats();
		const u64 iop[] = {s.lag_spins, s.lag_stall_ns, s.lag_spins_parked, s.lag_parked_stall_ns, s.lag_spins_idle,
			s.lag_idle_stall_ns, s.emu_hold_requests, s.emu_hold_stall_ns, s.near_wait_ns, s.ee_event_tests, s.parks, s.idle_ns,
			s.slices, s.items_applied, s.idle_waits, s.sif_ee_pumps, s.sif_deferred, s.hold_requests, s.rx6h_lag_spin_us[0],
			s.rx6h_lag_spin_us[1], s.rx6h_lag_spin_us[2], s.rx6h_lag_spin_us[3],
			s.rx6h_hold_entries, s.rx6h_hold_behind_cycles, s.rx6h_hold_catchup_ns,
			s.ee_ff_wait_loop, s.ee_ff_timeout_loop, s.ee_ff_interpreter, s.rx6h_ev_behind_cycles, s.rx6h_ev_behind_samples,
			s.rx6h_rule[0], s.rx6h_rule[1], s.rx6h_rule[2], s.rx6h_rule[3], s.rx6h_rule[4], s.rx6h_rule[5], s.rx6h_rule[6],
			s.rx6h_rule[7], s.rx6h_lag_spins_ff, s.rx6h_lag_stall_ns_ff, s.rx6h_sifstop_partial, s.rx6h_sifstop_full,
			s.rx6h_sifstop_saved_cycles, s.rx6h_sifstop_mc_full};
		static_assert(std::size(s.rx6h_rule) == 8);
		static_assert(std::size(iop) == std::size(kIopNames));
		for (const u64 v : iop)
			std::fprintf(f, ",%llu", static_cast<unsigned long long>(v));
		const IopThread::LagRulesStats r = IopThread::GetLagRulesStats();
		const IopThread::LagRulesConfig c = IopThread::GetLagRulesConfig();
		std::fprintf(f, ",%u,%d,%llu,%llu", c.mask, static_cast<int>(c.tight), static_cast<unsigned long long>(r.total_event_tests),
			static_cast<unsigned long long>(r.total_cycles));
		for (u32 i = 0; i < IopThread::LagRule::kCount; i++)
			std::fprintf(f, ",%llu,%llu,%llu", static_cast<unsigned long long>(r.event_tests[i]),
				static_cast<unsigned long long>(r.cycles[i]), static_cast<unsigned long long>(r.activations[i]));
	}

	// Uma linha por escrita (a cada 5 s): tempo e os contadores acumulados.
	void WriteCounters()
	{
		char path[64];
		std::snprintf(path, sizeof(path), "%s/contadores.csv", kDir);
		// O cabecalho sai na primeira escrita de cada execucao (o arquivo pode vir de uma versao com outras colunas; quem
		// le usa o ultimo cabecalho).
		static bool s_header_done = false;
		FILE* f = std::fopen(path, "a");
		if (!f)
			return;
		if (!std::exchange(s_header_done, true))
		{
			std::fprintf(f, "t_ms");
			for (const char* n : kCounterNames)
				std::fprintf(f, ",%s", n);
			WriteExtraHeader(f);
			std::fprintf(f, "\n");
		}
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		std::fprintf(f, "%lld", static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000);
		for (int i = 0; i < Rx6hProf::CounterCount; i++)
			std::fprintf(f, ",%llu", Rx6hProf::g_counters[i].load(std::memory_order_relaxed));
		WriteExtraValues(f);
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

	// jit_ee.bin, once per session 4 minutes in (Writer), for reading the hot blocks on the PC: per span, a header of the
	// span's run-time address and length (two u64, little endian) and then its bytes: the EE code cache in use
	// [GetEERec(), recPtr) and the cold arena [cold base, cold ptr). Runs without s_write_mutex. The code is read with
	// process_vm_readv on this process, 1 MB at a time: a region released meanwhile (the VM shutting down) makes the read
	// fail with EFAULT instead of a fault, and the dump stops. Blocks added or patched during the copy may come out torn,
	// which only matters for reading.
	void DumpEeCode()
	{
#if defined(__aarch64__) || defined(_M_ARM64)
		u8* const hot0 = SysMemory::GetEERec();
		u8* const hot1 = g_rx6h_ee_rec_ptr.load(std::memory_order_relaxed);
		u8* const cold0 = Rx6hEeColdBase();
		u8* const cold1 = g_rx6h_ee_cold_ptr.load(std::memory_order_relaxed);
		if (!hot1 || hot1 <= hot0)
			return;
		constexpr size_t kChunk = 1u << 20;
		u8* const buf = static_cast<u8*>(std::malloc(kChunk));
		if (!buf)
			return;
		char path[64];
		std::snprintf(path, sizeof(path), "%s/jit_ee.tmp", kDir);
		FILE* f = std::fopen(path, "wb");
		bool ok = f != nullptr;
		const auto span = [&](const u8* a, const u8* b) {
			const unsigned long long h[2] = {reinterpret_cast<unsigned long long>(a), static_cast<unsigned long long>(b - a)};
			ok = ok && std::fwrite(h, sizeof(h), 1, f) == 1;
			for (const u8* p = a; ok && p < b; p += kChunk)
			{
				const size_t n = std::min<size_t>(kChunk, static_cast<size_t>(b - p));
				struct iovec local = {buf, n};
				struct iovec remote = {const_cast<u8*>(p), n};
				ok = process_vm_readv(getpid(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(n) &&
				     std::fwrite(buf, 1, n, f) == n;
			}
		};
		span(hot0, hot1);
		if (cold0 && cold1 && cold1 > cold0)
			span(cold0, cold1);
		if (f)
			std::fclose(f);
		std::free(buf);
		char final_path[64];
		std::snprintf(final_path, sizeof(final_path), "%s/jit_ee.bin", kDir);
		if (ok)
			std::rename(path, final_path);
		else
			std::remove(path);
#endif
	}

	// Marcas de tempo: a cada escrita, quantas amostras cada thread tinha gravado, para fatiar o perfil por tempo. Um par de
	// colunas por posicao de s_slots (vazio se a posicao nao esta em uso); o nome e o do arquivo .bin, sem a extensao.
	void WriteMarks()
	{
		char path[64];
		std::snprintf(path, sizeof(path), "%s/marcas.csv", kDir);
		static bool s_header_done = false;
		FILE* f = std::fopen(path, "a");
		if (!f)
			return;
		if (!std::exchange(s_header_done, true))
		{
			std::fprintf(f, "t_ms,frame");
			for (int i = 0; i < kSlots; i++)
				std::fprintf(f, ",nome_%d,count_%d", i, i);
			std::fprintf(f, "\n");
		}
		struct timespec ts;
		clock_gettime(CLOCK_MONOTONIC, &ts);
		std::fprintf(f, "%lld,%u", static_cast<long long>(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000,
			static_cast<unsigned>(g_FrameCount));
		for (const Slot& s : s_slots)
		{
			if (s.used.load(std::memory_order_acquire))
				std::fprintf(f, ",%s_%ld,%zu", s.name, s.tid, s.written);
			else
				std::fprintf(f, ",,");
		}
		std::fprintf(f, "\n");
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
		WriteMarks();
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
			// RX6H: the EE's code once, 4 minutes in (48 flushes of 5 s), with the jit.map of the flush just done.
			static unsigned s_flushes = 0;
			if (++s_flushes == 48)
				DumpEeCode();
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
