// RX6H: teste do som em blocos no PC. Roda um "programa" aleatorio (semente) contra o SPU2 de verdade e imprime
// impressoes digitais de tudo o que se ve de fora: cada leitura de registro, cada amostra de saida, as interrupcoes
// por evento, e a memoria e o estado no fim. Rodado com o som em blocos ligado e desligado, as saidas tem de ser iguais.
#include "SPU2/defs.h"
#include "SPU2/spu2.h"
#include "SPU2/regs.h"
#include "R3000A.h"
#include "IopHw.h"
#include "IopMem.h"
#include "SaveState.h"
#include "Placement/Rx6hProf.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <csignal>
#include <execinfo.h>
#include <unistd.h>
#include "SPU2/defs.h"
static void rx6h_segv(int){ for (int c = 0; c < 2; c++) std::fprintf(stderr, "c%d ptr %p prog %u left %u idt %u adma %x pos %u\n", c, (void*)Cores[c].DMAPtr, Cores[c].InputDataProgress, Cores[c].InputDataLeft, Cores[c].InputDataTransferred, Cores[c].AutoDMACtrl, Cores[c].InputPosWrite); void* b[32]; int n = backtrace(b, 32); backtrace_symbols_fd(b, n, 2); _exit(139); }

extern uint64_t g_h_irq[3];
extern int g_h_lazy, g_h_blocks;

static uint64_t s_out_hash = 1469598103934665603ull, s_out_n = 0;
void Rx6hHarnessOut(s32 l, s32 r)
{
	s_out_hash = (s_out_hash ^ static_cast<u32>(l)) * 1099511628211ull;
	s_out_hash = (s_out_hash ^ static_cast<u32>(r)) * 1099511628211ull;
	s_out_n++;
}

static uint64_t s_rng;
static u32 rnd()
{
	s_rng ^= s_rng << 13;
	s_rng ^= s_rng >> 7;
	s_rng ^= s_rng << 17;
	return static_cast<u32>(s_rng >> 11);
}
static u32 rr(u32 n) { return n ? rnd() % n : 0; }

static uint64_t h_mix(uint64_t h, uint64_t v) { return (h ^ v) * 1099511628211ull; }

static void W(u32 core, u32 reg, u16 v)
{
	u32 mem;
	if (reg >= 0x760)
		mem = reg + core * 0x28;
	else
		mem = reg + core * 0x400;
	SPU2write(0x1f900000 | mem, v);
}
static u16 R(u32 core, u32 reg)
{
	u32 mem = (reg >= 0x760) ? reg + core * 0x28 : reg + core * 0x400;
	return SPU2read(0x1f900000 | mem);
}
static void WA(u32 core, u32 reg, u32 addr) // registro de endereco em duas metades
{
	W(core, reg, static_cast<u16>((addr >> 16) & 0xF));
	W(core, reg + 2, static_cast<u16>(addr & 0xFFFF));
}

struct Profile
{
	int irq_pct; // chance de ligar IRQ
	int hazard_pct; // chance de vozes lendo areas do mixer / reverb
	int fx_pct; // reverb ligado
	int mod_pct; // modulacao / ruido
	int read_pct;
	int dma_pct;
	int max_step; // ciclos da IOP entre eventos
	int async_pm; // por mil: chamadas SPU2async
	int read_pm; // por mil: leituras
};

int main(int argc, char** argv)
{
	if (argc < 4)
	{
		std::fprintf(stderr, "uso: t <semente> <blocos 0/1> <lazy 0/1> [eventos] [perfil 0-3]\n");
		return 2;
	}
	s_rng = std::strtoull(argv[1], nullptr, 10) * 0x9E3779B97F4A7C15ull + 1;
	g_h_blocks = std::atoi(argv[2]);
	g_h_lazy = std::atoi(argv[3]);
	const int events = argc > 4 ? std::atoi(argv[4]) : 20000;
	const int prof = argc > 5 ? std::atoi(argv[5]) : static_cast<int>(rr(4));
	const bool x8 = prof == 4;
	const int save_at = argc > 6 ? std::atoi(argv[6]) : -1; // salva e carrega o estado do SPU2 neste evento
	const bool rev = prof == 6 || prof == 7; // 7: o mesmo sem IRQ e com passos longos (para entrar em bloco), reverb sempre em 0x400-0xFFF
	const bool rev_irq = prof == 6; // os casos do revisor: IRQ no StartA depois de KeyOn, MADR lido, reverb desligado com ESA baixo, troca para PS1
	const int ps1_at = rev ? static_cast<int>(1 + (std::strtoull(argv[1], nullptr, 10) * 2654435761u) % static_cast<u32>(events)) : -1; // troca para PS1 (HwWrite)
	static const Profile profs[8] = {
		{0, 0, 0, 0, 30, 2, 1500, 550, 120}, // tranquilo: sem IRQ, sem perigo
		{30, 10, 50, 5, 40, 5, 3000, 550, 160}, // misto
		{70, 30, 70, 15, 50, 10, 800, 550, 200}, // agressivo
		{10, 5, 30, 0, 80, 1, 20000, 550, 320}, // leituras frequentes, passos longos
		{0, 0, 30, 0, 100, 0, 1536, 985, 13}, // parecido com o X8: IOP a cada tick, poucas escritas
		{0, 0, 0, 0, 100, 0, 1536, 985, 13}, // o mesmo, sem reverb (amostras fora da area do reverb, como num jogo)
		{60, 10, 30, 0, 60, 3, 1536, 700, 150}, // revisor
		{0, 10, 50, 0, 60, 3, 8000, 300, 150}, // revisor, em bloco
	};
	const Profile& P = profs[prof];

	std::signal(SIGSEGV, rx6h_segv);
	Rx6hProf::g_counting.store(true);
	SPU2::Reset(false);
	psxRegs.cycle = 1000;
	lClocks = 1000;

	// Memoria: blocos ADPCM aleatorios na area de usuario e alguns na area do mixer.
	for (u32 a = 0x2800; a < 0x100000; a += 8)
	{
		u16* m = reinterpret_cast<u16*>(&_spu2mem[a]);
		const u32 f = rr(100);
		u8 flags = 0;
		if (f < 3)
			flags = 4; // loop start
		else if (f < 5)
			flags = 3; // loop end + repeat
		else if (f < 6)
			flags = 1; // end
		m[0] = static_cast<u16>((flags << 8) | (rr(5) << 4) | rr(13));
		for (int i = 1; i < 8; i++)
			m[i] = static_cast<u16>(rnd());
	}

	const auto rand_addr = [&]() -> u32 {
		if (rr(100) < static_cast<u32>(P.hazard_pct))
			return (0x400 + rr(0x2400)) & ~7u;
		return (0x2800 + rr(0x100000 - 0x2800)) & ~7u;
	};

	// Estado inicial dos cores: ligados, volumes, gates.
	for (u32 c = 0; c < 2; c++)
	{
		W(c, REG_C_ATTR, 0x8000 | (rr(64) << 8));
		W(c, REG_P_MVOLL, 0x3fff);
		W(c, REG_P_MVOLR, 0x3fff);
		W(c, REG_P_EVOLL, 0x2000);
		W(c, REG_P_EVOLR, 0x2000);
		W(c, REG_P_MMIX, 0xFFF);
		W(c, REG_S_VMIXL, 0xFFFF);
		W(c, REG_S_VMIXL + 2, 0xFF);
		W(c, REG_S_VMIXR, 0xFFFF);
		W(c, REG_S_VMIXR + 2, 0xFF);
		W(c, REG_S_VMIXEL, 0xFFFF);
		W(c, REG_S_VMIXEL + 2, 0xFF);
		W(c, REG_S_VMIXER, 0xFFFF);
		W(c, REG_S_VMIXER + 2, 0xFF);
		// revisor: metade das vezes o reverb cai em 0x400-0xFFF (ligado ou nao; EVOL continua 0x2000)
		const u32 esa = (prof == 7 || (rev && rr(2))) ? ((0x400 + rr(0xC00)) & ~7u) : ((0x40000 + rr(0x80000)) & ~7u);
		WA(c, REG_A_ESA, esa);
		WA(c, REG_A_EEA, (esa + 0x1FFFF) | 0x1FFFF);
		for (u32 v = 0; v < 24; v++)
		{
			W(c, (v << 4) | REG_VP_VOLL, static_cast<u16>(rr(0x3fff)));
			W(c, (v << 4) | REG_VP_VOLR, static_cast<u16>(rr(0x3fff)));
			W(c, (v << 4) | REG_VP_PITCH, static_cast<u16>(rr(0x4000)));
			W(c, (v << 4) | REG_VP_ADSR1, static_cast<u16>(rnd()));
			W(c, (v << 4) | REG_VP_ADSR2, static_cast<u16>(rnd()));
			WA(c, REG_VA_SSA + v * 12, rand_addr());
		}
	}

	// SPDIF: o X8 liga o PCM (PlayMode 1); alguns programas ligam o bypass (PlayMode 2/4), que desliga os blocos.
	{
		u16 spdif = 0;
		const u32 q = rr(100);
		if (prof >= 4 || q < 50)
			spdif = SPDIF_OUT_PCM;
		else if (q < 60)
			spdif = SPDIF_OUT_BYPASS;
		SPU2write(0x1f900000 | SPDIF_OUT, spdif);
	}

	uint64_t h_reads = 1469598103934665603ull, h_irq = 1469598103934665603ull;
	u32 nreads = 0;
	static u16 alloc[1 << 22]; // como a RAM da IOP: o SPU2 pode ler alem do pedaco mandado
	for (int i = 0; i < (1 << 22); i++)
		alloc[i] = static_cast<u16>(rnd());

	// Streaming por DMA automatico (como o X8): liga o ADMAS e manda um pedaco; o proximo vai quando chega a
	// interrupcao daquele DMA (o que o jogo ve).
	bool stream[2] = {false, false};
	uint64_t fed_irq[2] = {0, 0};
	const auto feed = [&](u32 c) {
		const u32 n = 0x100 * (1 + rr(4));
		if (c == 0)
			SPU2writeDMA4Mem(alloc + rr(1024), n);
		else
			SPU2writeDMA7Mem(alloc + rr(1024), n);
	};
	for (u32 c = 0; c < 2; c++)
	{
		const bool on = (prof >= 4) ? (c == 0 || rr(2)) : (rr(100) < 30);
		if (!on)
			continue;
		stream[c] = true;
		psxRegs.cycle += 10;
		W(c, REG_S_ADMAS, static_cast<u16>(c + 1));
		psxRegs.cycle += 10;
		feed(c);
		fed_irq[c] = g_h_irq[1 + c];
	}

	for (int e = 0; e < events; e++)
	{
		if (e == save_at)
		{
			freezeData fd{0, nullptr};
			SPU2freeze(FreezeAction::Size, &fd);
			std::vector<u8> buf(fd.size);
			fd.data = buf.data();
			SPU2freeze(FreezeAction::Save, &fd);
			// baguncar o que o estado deve repor, para provar que o carregar repoe
			psxRegs.cycle += 0;
			freezeData vb{0, nullptr};
			SPU2freezeVoiceBlocks(FreezeAction::Size, &vb);
			std::vector<u8> vbuf(vb.size);
			vb.data = vbuf.data();
			SPU2freezeVoiceBlocks(FreezeAction::Save, &vb);
			SPU2freeze(FreezeAction::Load, &fd);
			SPU2freezeVoiceBlocks(FreezeAction::Load, &vb);
		}
		if (e == ps1_at && !std::getenv("RX6H_NOPS1"))
		{
			// Como HwWrite.cpp na troca para PS1: poe em dia, psxReset (zera o relogio), SPU2::Reset(true), relogio de volta.
			SPU2::Rx6hCatchUp();
			const u32 cyc = psxRegs.cycle;
			psxRegs.cycle = 0;
			SPU2::Reset(true);
			psxRegs.cycle = cyc;
			h_reads = h_mix(h_reads, 0xB5u);
		}
		for (u32 c = 0; c < 2; c++)
		{
			if (stream[c] && g_h_irq[1 + c] != fed_irq[c])
			{
				psxRegs.cycle += 1 + rr(200);
				feed(c);
				fed_irq[c] = g_h_irq[1 + c];
			}
		}
		psxRegs.cycle += 1 + rr(P.max_step);
		const u32 c = rr(2);
		const u32 v = rr(24);
		const u32 k = rr(1000);
		if (std::getenv("RX6H_EV") && e >= std::atoi(std::getenv("RX6H_EV"))) std::fprintf(stderr, "ev %d k=%u c=%u v=%u cyc=%llu\n", e, k, c, v, (unsigned long long)psxRegs.cycle);
		if (k < static_cast<u32>(P.async_pm))
		{
			SPU2async();
			if (rev)
				h_reads = h_mix(h_reads, (static_cast<uint64_t>(HW_DMA4_MADR) << 32) | HW_DMA7_MADR); // a IOP le o MADR direto
		}
		else if (k < static_cast<u32>(P.async_pm + P.read_pm))
		{
			// leitura: ENVX na maioria, o resto variado
			const u32 q = rr(100);
			u16 val;
			if (q < 60)
				val = R(c, (v << 4) | REG_VP_ENVX);
			else if (q < 65)
				val = R(c, REG_S_ENDX + 2 * rr(2));
			else if (q < 72)
				val = R(c, REG_VA_NAX + v * 12 + 2 * rr(2));
			else if (q < 76)
				val = R(c, REG_VA_LSAX + v * 12 + 2 * rr(2));
			else if (q < 78)
				val = R(c, REG_P_STATX);
			else if (q < 80)
				val = R(c, REG_S_ADMAS);
			else if (q < 85)
				val = R(c, (v << 4) | (REG_VP_VOLXL + 2 * rr(2)));
			else if (q < 88)
				val = R(c, REG_P_MVOLXL);
			else if (q < 90)
				val = R(c, 0x180 + 2 * rr(13)); // PMON, NON, VMIX, MMIX
			else if (q < 95)
				val = R(c, REG_VA_SSA + v * 12 + 2 * rr(2));
			else
				val = R(c, (v << 4) | (rr(5) * 2)); // VOLL..ADSR2
			h_reads = h_mix(h_reads, (static_cast<uint64_t>(e) << 16) | val);
			if (std::getenv("RX6H_READS")) std::fprintf(stderr, "e=%d q=%u c=%u v=%u val=%04x cyc=%llu\n", e, q, c, v, val, (unsigned long long)psxRegs.cycle);
			nreads++;
		}
		else
		{
			const u32 w = rr(100);
			if (rev_irq && w < 10)
			{
				// IRQ no StartA de uma voz e KeyOn nela, e logo um SPU2async no mesmo tick (0 ticks devidos)
				const u32 ssa = (static_cast<u32>(R(c, REG_VA_SSA + v * 12) & 0xF) << 16) | R(c, REG_VA_SSA + v * 12 + 2);
				W(c, REG_C_ATTR, static_cast<u16>(0x8000 | (rr(64) << 8) | (rr(2) ? 0x80 : 0) | 0x40));
				WA(c, REG_A_IRQA, ssa + rr(3) * 8 * rr(2));
				W(c, REG_S_KON + 2 * (v >> 4), static_cast<u16>(1u << (v & 15)));
				psxRegs.cycle += 1 + rr(40);
				SPU2async();
			}
			else if (w < 25)
			{
				u32 bits = rnd() & rnd() & rnd();
				if (prof == 5)
					bits &= rnd() & rnd() & rnd(); // como no X8: poucas vozes tocando
				W(c, REG_S_KON + 2 * rr(2), static_cast<u16>(bits));
			}
			else if (w < 40)
				W(c, REG_S_KOFF + 2 * rr(2), static_cast<u16>(rnd() & rnd()));
			else if (w < 50)
				W(c, (v << 4) | REG_VP_PITCH, static_cast<u16>(rr(0x4000)));
			else if (w < 55)
				W(c, (v << 4) | (REG_VP_ADSR1 + 2 * rr(2)), static_cast<u16>(rnd()));
			else if (w < 62)
				WA(c, REG_VA_SSA + v * 12, rand_addr() + (rr(10) == 0 ? rr(8) : 0));
			else if (w < 66)
				WA(c, REG_VA_LSAX + v * 12, rand_addr());
			else if (w < 70)
				W(c, (v << 4) | (REG_VP_VOLL + 2 * rr(2)), static_cast<u16>(rr(100) < 20 ? (0x8000 | rnd()) : rr(0x3fff)));
			else if (w < 75)
			{
				const bool irq = rr(100) < static_cast<u32>(P.irq_pct);
				const bool fx = rr(100) < static_cast<u32>(P.fx_pct);
				W(c, REG_C_ATTR, static_cast<u16>(0x8000 | (rr(64) << 8) | (fx ? 0x80 : 0) | (irq ? 0x40 : 0)));
			}
			else if (w < 80)
			{
				u32 a;
				if (rr(100) < 50)
					a = rand_addr() + rr(8);
				else
				{
					// como um jogo faria: le o NAX de uma voz pelo registro
					const u32 rc = rr(2), rv = rr(24);
					const u32 nax = (static_cast<u32>(R(rc, REG_VA_NAX + rv * 12) & 0xF) << 16) | R(rc, REG_VA_NAX + rv * 12 + 2);
					a = (nax + rr(64)) & 0xFFFFF;
				}
				WA(c, REG_A_IRQA, a);
			}
			else if (w < 83 && rr(100) < static_cast<u32>(P.mod_pct) * 5)
				W(c, (rr(2) ? REG_S_PMON : REG_S_NON) + 2 * rr(2), static_cast<u16>(rnd() & rnd()));
			else if (w < 88 && rr(100) < static_cast<u32>(P.dma_pct) * 10 && !(Cores[c].AutoDMACtrl & (c + 1)))
			{
				// (num core em auto-DMA um DMA solto de tamanho qualquer faz o SPU2 original ler sem fim: um jogo nao faz)
				// DMA de escrita pequena num endereco aleatorio
				WA(c, REG_A_TSA, rand_addr());
				const u32 n = 8 + rr(256);
				if (c == 0)
					SPU2writeDMA4Mem(alloc + rr(1024), n);
				else
					SPU2writeDMA7Mem(alloc + rr(1024), n);
			}
			else if (w < 92)
				W(c, REG_P_MVOLL + 2 * rr(2), static_cast<u16>(rr(100) < 20 ? (0x8000 | rnd()) : rr(0x3fff)));
			else
				W(c, REG_S_VMIXL + 4 * rr(4) + 2 * rr(2), static_cast<u16>(rnd()));
		}
		h_irq = h_mix(h_irq, (g_h_irq[0] << 40) ^ (g_h_irq[1] << 20) ^ g_h_irq[2]);
		if (std::getenv("RX6H_DMALOG") && e >= 170 && e <= 194)
			std::fprintf(stderr, "  e=%d k=%u cyc=%llu c1 DMAI=%d Last=%llu ReadSize=%u adma=%x lC=%llu Cyc=%u\n", e, k, (unsigned long long)psxRegs.cycle,
				Cores[1].DMAICounter, (unsigned long long)Cores[1].LastClock, Cores[1].ReadSize, Cores[1].AutoDMACtrl, (unsigned long long)lClocks, Cycles);
		if (std::getenv("RX6H_V"))
		{
			const V_Voice& tv = Cores[1].Voices[2];
			std::fprintf(stderr, "e=%d k=%u Cyc=%u NextA %05x LSA %05x ph %d LM %d flags %02x\n", e, k, Cycles, tv.NextA, tv.LoopStartA, tv.ADSR.Phase, tv.LoopMode, (u8)tv.LoopFlags);
		}
		if (std::getenv("RX6H_IRQLOG"))
		{
			static uint64_t last[3];
			if (std::memcmp(last, g_h_irq, sizeof(last)))
			{
				std::fprintf(stderr, "e=%d k=%u cyc=%llu irq %llu/%llu/%llu\n", e, k, (unsigned long long)psxRegs.cycle,
					(unsigned long long)g_h_irq[0], (unsigned long long)g_h_irq[1], (unsigned long long)g_h_irq[2]);
				std::memcpy(last, g_h_irq, sizeof(last));
			}
		}
	}
	// fim: uma escrita qualquer poe tudo em dia
	psxRegs.cycle += 100;
	W(0, REG_P_MVOLL, 0x1000);

	uint64_t h_mem = 1469598103934665603ull;
	for (u32 i = 0; i < 0x100000; i++)
		h_mem = h_mix(h_mem, static_cast<u16>(_spu2mem[i]));
	uint64_t h_st = 1469598103934665603ull;
	for (u32 c = 0; c < 2; c++)
	{
		h_st = h_mix(h_st, Cores[c].Regs.ENDX);
		for (u32 v = 0; v < 24; v++)
		{
			const V_Voice& vc = Cores[c].Voices[v];
			if (std::getenv("RX6H_DUMP"))
				std::fprintf(stderr, "c%u v%02u NextA %05x LSA %05x SP %d R %u W %u ADSR %d/%d flags %02x pitch %04x mod %d\n", c, v, vc.NextA, vc.LoopStartA, vc.SP,
					vc.DecPosRead, vc.DecPosWrite, vc.ADSR.Value, vc.ADSR.Phase, (u8)vc.LoopFlags, vc.Pitch, vc.Modulated);
			h_st = h_mix(h_st, vc.NextA);
			h_st = h_mix(h_st, vc.LoopStartA);
			h_st = h_mix(h_st, static_cast<u32>(vc.SP));
			h_st = h_mix(h_st, vc.DecPosRead);
			h_st = h_mix(h_st, vc.DecPosWrite);
			h_st = h_mix(h_st, static_cast<u32>(vc.ADSR.Value));
			h_st = h_mix(h_st, vc.ADSR.Phase);
		}
	}
	std::printf("perfil %d amostras %llu leituras %u irq %llu/%llu/%llu | saida %016llx leit %016llx irq %016llx mem %016llx estado %016llx\n",
		prof, (unsigned long long)s_out_n, nreads, (unsigned long long)g_h_irq[0], (unsigned long long)g_h_irq[1],
		(unsigned long long)g_h_irq[2], (unsigned long long)s_out_hash, (unsigned long long)h_reads,
		(unsigned long long)h_irq, (unsigned long long)h_mem, (unsigned long long)h_st);
	std::printf("  blocos %llu ticks_em_bloco %llu adiadas %llu leituras_sem_calculo %llu ticks %llu dormiu %llu\n",
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuBlocks].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuBlockTicks].load(),
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuDeferred].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuReadsNoMix].load(),
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuTicks].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuLazySkipped].load());
	std::printf("  tocando %llu paradas %llu\n", (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuVoicesPlaying].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuVoicesStopped].load());
	std::printf("  hz playmode %llu adma %llu idt %llu irq_in %llu irq_bases %llu irq_rev %llu irq_voz %llu teto %llu | 0:%llu 1-15:%llu 16-127:%llu 128+:%llu\n",
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHzPlayMode].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHzAdma].load(),
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHzIdt].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHzIrqInput].load(),
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHzIrqBases].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHzIrqReverb].load(),
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHzIrqVoices].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHzCap].load(),
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHz0].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHz1to15].load(),
		(unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHz16to127].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuHz128up].load());
	std::printf("  andou %llu paradas_no_meio %llu\n", (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuWalkTicks].load(), (unsigned long long)Rx6hProf::g_counters[Rx6hProf::SpuWalkStops].load());
	return 0;
}
