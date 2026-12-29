// SPDX-FileCopyrightText: 2002-2026 PCSX2 Dev Team
// SPDX-License-Identifier: GPL-3.0+

#include "Host/AudioStream.h"
#include "Host.h"
#include "Placement/Rx6hProf.h"
#include <cstdio>
#include <cstring>
#include "common/ARCADE.h"
#include "SPU2/Debug.h"
#include "SPU2/defs.h"
#include "SPU2/spu2.h"
#include "SPU2/interpolate_table.h"

#include "common/Assertions.h"

#if defined(__aarch64__)
#include <arm_neon.h>
#endif

// LOOP/END sets the ENDX bit and sets NAX to LSA, and the voice is muted if LOOP is not set
// LOOP seems to only have any effect on the block with LOOP/END set, where it prevents muting the voice
// (the documented requirement that every block in a loop has the LOOP bit set is nonsense according to tests)
// LOOP/START sets LSA to NAX unless LSA was written manually since sound generation started
// (see LoopMode, the method by which this is achieved on the real SPU2 is unknown)
#define XAFLAG_LOOP_END (1ul << 0)
#define XAFLAG_LOOP (1ul << 1)
#define XAFLAG_LOOP_START (1ul << 2)


MULTI_ISA_UNSHARED_START

static const s32 tbl_XA_Factor[16][2] =
	{
		{0, 0},
		{60, 0},
		{115, -52},
		{98, -55},
		{122, -60}};

static void __forceinline XA_decode_block(s16* buffer, const s16* block, s32& prev1, s32& prev2)
{
	const s32 header = *block;
	const s32 shift = (header & 0xF) + 16;
	const int id = header >> 4 & 0xF;
	if (id > 4 && SPU2::MsgToConsole())
		SPU2::ConLog("* SPU2: Unknown ADPCM coefficients table id %d\n", id);
	const s32 pred1 = tbl_XA_Factor[id][0];
	const s32 pred2 = tbl_XA_Factor[id][1];

	const s8* blockbytes = (s8*)&block[1];
	const s8* blockend = &blockbytes[13];

	for (; blockbytes <= blockend; ++blockbytes)
	{
		s32 data = ((*blockbytes) << 28) & 0xF0000000;
		s32 pcm = (data >> shift) + (((pred1 * prev1) + (pred2 * prev2) + 32) >> 6);

		pcm = std::clamp<s32>(pcm, -0x8000, 0x7fff);
		*(buffer++) = pcm;

		data = ((*blockbytes) << 24) & 0xF0000000;
		s32 pcm2 = (data >> shift) + (((pred1 * pcm) + (pred2 * prev1) + 32) >> 6);

		pcm2 = std::clamp<s32>(pcm2, -0x8000, 0x7fff);
		*(buffer++) = pcm2;

		prev2 = pcm;
		prev1 = pcm2;
	}
}

// The address each core raises its SPU2 IRQ on, for the mix in progress: IRQA while the core's IRQ is enabled, and an address
// no voice position can have while it is not. IRQA and IRQEnable are guest registers and nothing inside spu2Mix writes them
// (SetIrqCall sets a bit of Spdif.Info and raises an IOP interrupt flag), so reading them once per mix serves every voice and
// turns the enable test and the address compare into one compare per core.
struct IrqWatch
{
	u32 a[2];

	IrqWatch()
		: a{Cores[0].IRQEnable ? Cores[0].IRQA : 0xFFFFFFFFu, Cores[1].IRQEnable ? Cores[1].IRQA : 0xFFFFFFFFu}
	{
	}

	// Both cores signal IRQ when an address is read, regardless of which core's voice reads it.
	__forceinline void Check(u32 addr) const
	{
		if (addr == a[0])
			SetIrqCall(0);
		if (addr == a[1])
			SetIrqCall(1);
	}
};

static void __forceinline IncrementNextA(V_Core& thiscore, uint voiceidx, const IrqWatch& irq)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	// Important!  Both cores signal IRQ when an address is read, regardless of
	// which core actually reads the address.
	irq.Check(vc.NextA);

	vc.NextA++;
	vc.NextA &= 0xFFFFF;
}

static __forceinline void GetNextDataBuffered(V_Core& thiscore, uint voiceidx)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	if (vc.SBuffer == nullptr)
	{
		vc.SBuffer = VoiceSamples[thiscore.Index][voiceidx];
		XA_decode_block(vc.SBuffer, GetMemPtr(vc.NextA & 0xFFFF8), vc.Prev1, vc.Prev2);
	}

	// Get the sample index for NextA, we have to subtract 1 to ignore the loop header
	int sampleIdx = ((vc.NextA % pcm_WordsPerBlock) - 1) * 4;
	for (int i = 0; i < 4; i++)
	{
		vc.DecodeFifo[(vc.DecPosWrite + i) % 32] = vc.SBuffer[sampleIdx + i];
	}
}

/////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////
//                                                                                     //

static __forceinline s32 ApplyVolume(s32 data, s32 volume)
{
	return (volume * data) >> 15;
}

#if defined(__aarch64__)
// NEON helper: lanewise `(volume * data) >> 15` on s32x2. Bit-exact with the
// scalar code's `mul w*, w*` + `asr 15` — narrow the s64 product to s32 first
// (matching scalar's implicit s32 truncation) then arithmetic-shift right 15.
static __forceinline int32x2_t ApplyVolumeStereoNEON(int32x2_t data, int32x2_t volume)
{
	const int64x2_t prod = vmull_s32(data, volume);
	const int32x2_t lo32 = vmovn_s64(prod);
	return vshr_n_s32(lo32, 15);
}
#endif

static __forceinline StereoOut32 ApplyVolume(const StereoOut32& data, const V_VolumeLR& volume)
{
#if defined(__aarch64__)
	const int32x2_t d = vld1_s32(&data.Left);
	const int32x2_t v = vld1_s32(&volume.Left);
	StereoOut32 out;
	vst1_s32(&out.Left, ApplyVolumeStereoNEON(d, v));
	return out;
#else
	return StereoOut32(
		ApplyVolume(data.Left, volume.Left),
		ApplyVolume(data.Right, volume.Right));
#endif
}

static __forceinline StereoOut32 ApplyVolume(const StereoOut32& data, const V_VolumeSlideLR& volume)
{
#if defined(__aarch64__)
	// V_VolumeSlide is 12 bytes; .Value is the s32 at offset 8 (Reg_VOL u16 + pad,
	// then u32 Counter, then s32 Value). Build {Left.Value, Right.Value} via two
	// scalar loads — cheaper than a gather, no aliasing constraints.
	static_assert(sizeof(V_VolumeSlide) == 12, "V_VolumeSlide layout assumed by NEON ApplyVolume");
	const int32x2_t d = vld1_s32(&data.Left);
	const int32x2_t v = { volume.Left.Value, volume.Right.Value };
	StereoOut32 out;
	vst1_s32(&out.Left, ApplyVolumeStereoNEON(d, v));
	return out;
#else
	return StereoOut32(
		ApplyVolume(data.Left, volume.Left.Value),
		ApplyVolume(data.Right, volume.Right.Value));
#endif
}

static __forceinline void UpdateBlockHeader(V_Core& thiscore, uint voiceidx, const IrqWatch& irq)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	irq.Check(vc.NextA & 0xFFFF8);

	s16* memptr = GetMemPtr(vc.NextA & 0xFFFF8);
	vc.LoopFlags = *memptr >> 8; // grab loop flags from the upper byte.

	if ((vc.LoopFlags & XAFLAG_LOOP_START) && !vc.LoopMode)
	{
		vc.LoopStartA = vc.NextA & 0xFFFF8;
	}
}

static __forceinline void DecodeSamples(uint coreidx, uint voiceidx, const IrqWatch& irq)
{
	V_Core& thiscore(Cores[coreidx]);
	V_Voice& vc(thiscore.Voices[voiceidx]);

	// Update the block header on every audio frame
	UpdateBlockHeader(thiscore, voiceidx, irq);

	// When a voice is started at 0 pitch, NAX quickly advances to SSA + 5
	// So that would mean the decode buffer holds around 12 samples
	if (((int)(vc.DecPosWrite - vc.DecPosRead)) > 12) {
		// Sufficient data buffered
		return;
	}

	if (vc.ADSR.Phase > V_ADSR::PHASE_STOPPED)
	{
		GetNextDataBuffered(thiscore, voiceidx);
	}

	vc.DecPosWrite += 4;

	IncrementNextA(thiscore, voiceidx, irq);
	if ((vc.NextA & 7) == 0)
	{
		if (vc.LoopFlags & XAFLAG_LOOP_END)
		{
			thiscore.Regs.ENDX |= (1 << voiceidx);
			vc.NextA = vc.LoopStartA;
			if (!(vc.LoopFlags & XAFLAG_LOOP))
			{
				vc.Stop();

				if (IsDevBuild)
				{
					if (SPU2::MsgVoiceOff())
						SPU2::ConLog("* SPU2: Voice Off by EndPoint: %d \n", voiceidx);
				}
			}
		}

		IncrementNextA(thiscore, voiceidx, irq);
		vc.SBuffer = nullptr;
	}
}

static void __forceinline UpdatePitch(uint coreidx, uint voiceidx)
{
	V_Voice& vc(Cores[coreidx].Voices[voiceidx]);
	s32 pitch;

	// [Air] : re-ordered comparisons: Modulated is much more likely to be zero than voice,
	//   and so the way it was before it's have to check both voice and modulated values
	//   most of the time.  Now it'll just check Modulated and short-circuit past the voice
	//   check (not that it amounts to much, but eh every little bit helps).
	if ((vc.Modulated == 0) || (voiceidx == 0))
		pitch = vc.Pitch;
	else
		pitch = std::clamp((vc.Pitch * (32768 + Cores[coreidx].Voices[voiceidx - 1].OutX)) >> 15, 0, 0x3fff);

	pitch = std::min(pitch, 0x3FFF);
	vc.SP += pitch;
}

static __forceinline void CalculateADSR(V_Core& thiscore, uint voiceidx)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	if (vc.ADSR.Phase == V_ADSR::PHASE_STOPPED)
	{
		vc.ADSR.Value = 0;
		return;
	}

	if (!vc.ADSR.Calculate(thiscore.Index | (voiceidx << 1)))
	{
		if (IsDevBuild)
		{
			if (SPU2::MsgVoiceOff())
				SPU2::ConLog("* SPU2: Voice Off by ADSR: %d \n", voiceidx);
		}
		vc.Stop();
	}

	pxAssume(vc.ADSR.Value >= 0); // ADSR should never be negative...
}

static __forceinline void ConsumeSamples(V_Core& thiscore, uint voiceidx)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	int consumed = vc.SP >> 12;
	vc.SP &= 0xfff;
	vc.DecPosRead += consumed;
}

static __forceinline s32 GetVoiceValues(V_Core& thiscore, uint voiceidx)
{
	V_Voice& vc(thiscore.Voices[voiceidx]);

	int phase = (vc.SP & 0x0ff0) >> 4;

#if defined(__aarch64__)
	// Four taps, each shifted down before they are summed, as in the scalar code below. The four FIFO entries are
	// contiguous unless the position is within three of the end of the 32-entry ring.
	const u32 pos = vc.DecPosRead & 31;
	int32x4_t samples;
	if (pos <= 28) [[likely]]
	{
		samples = vld1q_s32(&vc.DecodeFifo[pos]);
	}
	else
	{
		samples = vdupq_n_s32(vc.DecodeFifo[pos]);
		samples = vsetq_lane_s32(vc.DecodeFifo[(pos + 1) & 31], samples, 1);
		samples = vsetq_lane_s32(vc.DecodeFifo[(pos + 2) & 31], samples, 2);
		samples = vsetq_lane_s32(vc.DecodeFifo[(pos + 3) & 31], samples, 3);
	}
	const int32x4_t coefs = vmovl_s16(vld1_s16(interpTable[phase].data()));
	return vaddvq_s32(vshrq_n_s32(vmulq_s32(coefs, samples), 15));
#else
	s32 out = 0;
	out += (interpTable[phase][0] * vc.DecodeFifo[(vc.DecPosRead + 0) % 32]) >> 15;
	out += (interpTable[phase][1] * vc.DecodeFifo[(vc.DecPosRead + 1) % 32]) >> 15;
	out += (interpTable[phase][2] * vc.DecodeFifo[(vc.DecPosRead + 2) % 32]) >> 15;
	out += (interpTable[phase][3] * vc.DecodeFifo[(vc.DecPosRead + 3) % 32]) >> 15;

	return out;
#endif
}

// This is Dr. Hell's noise algorithm as implemented in pcsxr
// Supposedly this is 100% accurate
static __forceinline void UpdateNoise(V_Core& thiscore)
{
	static const uint8_t noise_add[64] = {
		1, 0, 0, 1, 0, 1, 1, 0,
		1, 0, 0, 1, 0, 1, 1, 0,
		1, 0, 0, 1, 0, 1, 1, 0,
		1, 0, 0, 1, 0, 1, 1, 0,
		0, 1, 1, 0, 1, 0, 0, 1,
		0, 1, 1, 0, 1, 0, 0, 1,
		0, 1, 1, 0, 1, 0, 0, 1,
		0, 1, 1, 0, 1, 0, 0, 1};

	static const uint16_t noise_freq_add[5] = {
		0, 84, 140, 180, 210};


	u32 level = 0x8000 >> (thiscore.NoiseClk >> 2);
	level <<= 16;

	thiscore.NoiseCnt += 0x10000;

	thiscore.NoiseCnt += noise_freq_add[thiscore.NoiseClk & 3];
	if ((thiscore.NoiseCnt & 0xffff) >= noise_freq_add[4])
	{
		thiscore.NoiseCnt += 0x10000;
		thiscore.NoiseCnt -= noise_freq_add[thiscore.NoiseClk & 3];
	}

	if (thiscore.NoiseCnt >= level)
	{
		while (thiscore.NoiseCnt >= level)
			thiscore.NoiseCnt -= level;

		thiscore.NoiseOut = (thiscore.NoiseOut << 1) | noise_add[(thiscore.NoiseOut >> 10) & 63];
	}
}

static __forceinline s32 GetNoiseValues(V_Core& thiscore)
{
	return (s16)thiscore.NoiseOut;
}

/////////////////////////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////////////////////////
//                                                                                     //

// writes a signed value to the SPU2 ram
// Performs no cache invalidation -- use only for dynamic memory ranges
// of the SPU2 (between 0x0000 and SPU2_DYN_MEMLINE)
static __forceinline void spu2M_WriteFast(u32 addr, s16 value, const IrqWatch& irq)
{
	// Fixes some of the oldest hangs in pcsx2's history! :p
	irq.Check(addr);
// throw an assertion if the memory range is invalid:
#ifndef DEBUG_FAST
	pxAssume(addr < SPU2_DYN_MEMLINE);
#endif
	*GetMemPtr(addr) = value;
}


// Mixes one voice for one output sample. Returns false when the voice is not playing, which contributes nothing to the sum;
// otherwise the voice's stereo output is stored in voiceOut.
static __forceinline bool MixVoice(uint coreidx, uint voiceidx, const IrqWatch& irq, StereoOut32& voiceOut)
{
	V_Core& thiscore(Cores[coreidx]);
	V_Voice& vc(thiscore.Voices[voiceidx]);

	// Most games don't use much volume slide effects.  So only call the UpdateVolume
	// methods when needed by checking the flag outside the method here...
	// (Note: Ys 6 : Ark of Nephistm uses these effects)

	vc.Volume.Update();

	DecodeSamples(coreidx, voiceidx, irq);

	bool playing = false;
	s32 Value = 0;

	if (vc.ADSR.Phase > V_ADSR::PHASE_STOPPED)
	{
		playing = true;
		if (vc.Noise)
			Value = GetNoiseValues(thiscore);
		else
			Value = GetVoiceValues(thiscore, voiceidx);

		// Update and Apply ADSR  (applies to normal and noise sources)

		CalculateADSR(thiscore, voiceidx);
		Value = ApplyVolume(Value, vc.ADSR.Value);
		vc.OutX = Value;

		if (IsDevBuild)
			DebugCores[coreidx].Voices[voiceidx].displayPeak = std::max(DebugCores[coreidx].Voices[voiceidx].displayPeak, (s32)vc.OutX);

		voiceOut = ApplyVolume(StereoOut32(Value, Value), vc.Volume);
	}

	// SPU2 Note: The spu2 continues to process voices for eternity, always, so we
	// have to run through all the motions of updating the voice regardless of it's
	// audible status.  Otherwise IRQs might not trigger and emulation might fail.

	UpdatePitch(coreidx, voiceidx);

	ConsumeSamples(thiscore, voiceidx);

	// Write-back of raw voice data (post ADSR applied)
	if (voiceidx == 1)
		spu2M_WriteFast(((0 == coreidx) ? 0x400 : 0xc00) + OutPos, Value, irq);
	else if (voiceidx == 3)
		spu2M_WriteFast(((0 == coreidx) ? 0x600 : 0xe00) + OutPos, Value, irq);

	return playing;
}


// ---------------------------------------------------------------------------------------------------------------
// RX6H: vozes paradas preguicosas (decisions/2026-12-28-rx6h-ps2-som-e-limpeza.md).
// Uma voz parada continua andando pela memoria (MixVoice), mas so muda algo que o jogo ve (NAX, ENDX, LoopStartA,
// LoopFlags) quando le uma palavra nova: o tick em que (DecPosWrite - DecPosRead) cai para 12 ou menos. Entre esses
// ticks so SP e DecPosRead andam, e isso tem conta fechada. Entao a voz so e processada nesse tick (com a memoria do
// proprio tick, o mesmo codigo de sempre) e nos outros e pulada. Nao vale com IRQ ligado em qualquer core, voz
// modulada, volume deslizando, ou bloco atual numa area que o mixer escreve a cada tick (0x400-0x1FFF e o reverb);
// qualquer escrita de registro ou DMA (SPU2write, Dma.cpp) materializa tudo e o proximo tick volta ao normal.
// Chaves: [EmuCore/SPU2] Rx6hLazyVoices (padrao ligada) e Rx6hLazyVoicesCheck (processa tudo como antes e confere
// o modelo a cada tick, contando as diferencas).
namespace
{
	struct LazyVoice
	{
		bool valid;
		bool never; // pitch 0 com buffer cheio: nada acontece ate a proxima escrita
		u32 t0; // tick em cujo inicio valem sp0 e rd0
		u32 next; // proximo tick em que a voz le uma palavra nova
		u64 sp0;
		u32 rd0;
	};
	LazyVoice s_lazy[2][V_Core::NumVoices];
	int s_lazy_mode = -1; // 0 desligado, 1 ligado, 2 conferencia
	u32 s_lazy_done = 0; // ultimo tick com as vozes dos dois cores ja mixadas

	// As primeiras diferencas da conferencia, com o que for preciso para achar a causa.
	void LazyNote(const char* kind, uint c, uint v, const V_Voice& vc, const LazyVoice& L, u32 t, u32 nexta0)
	{
		static int s_notes = 0;
		if (s_notes >= 64 || !Rx6hProf::g_counting.load(std::memory_order_relaxed))
			return;
		s_notes++;
		if (FILE* f = std::fopen("rx6h_prof/spu_lazy_bad.txt", "a"))
		{
			std::fprintf(f, "%s tick=%u core=%u voz=%u t-t0=%u next-t=%d never=%d NextA=%05x->%05x W-R=%d pitch=%04x LoopFlags=%02x\n", kind, t, c, v,
				t - L.t0, static_cast<s32>(L.next - t), L.never ? 1 : 0, nexta0, vc.NextA,
				static_cast<s32>(vc.DecPosWrite - vc.DecPosRead), vc.Pitch, static_cast<u8>(vc.LoopFlags));
			std::fclose(f);
		}
	}

	__forceinline u32 LazyPitch(const V_Voice& vc)
	{
		return std::min<u32>(vc.Pitch, 0x3FFF);
	}

	// SP e DecPosRead no inicio do tick t.
	__forceinline void LazyAt(const V_Voice& vc, const LazyVoice& L, u32 t, s32& sp, u32& rd)
	{
		const u64 total = L.sp0 + static_cast<u64>(LazyPitch(vc)) * static_cast<u32>(t - L.t0);
		sp = static_cast<s32>(total & 0xfff);
		rd = L.rd0 + static_cast<u32>(total >> 12);
	}

	__forceinline bool LazyRisky(u32 block)
	{
		if (block >= 0x400 && block < 0x2000)
			return true;
		for (int c = 0; c < 2; c++)
			if (Cores[c].FxEnable && block >= (Cores[c].EffectsStartA & 0xFFFF8) && block <= Cores[c].EffectsEndA)
				return true;
		return false;
	}

	// Depois de processar o tick t-1: se a voz pode dormir, guarda a base (inicio do tick t) e o proximo tick em que ela
	// le uma palavra nova, e devolve true. Tudo o que decide isso so muda por escrita de registro ou DMA (que acordam
	// todas as vozes) ou no proprio tick de leitura (em que a voz e processada inteira), entao vale ate o despertar.
	//  - ADSR parado: a voz nao toca e o envelope nao anda.
	//  - Sem modulacao e sem volume deslizando: nada mais anda a cada tick.
	//  - IRQ: a cada tick a voz confere so o cabecalho do bloco atual (NextA & ~7); as outras leituras sao no tick de
	//    leitura. Basta esse endereco nao ser o de IRQ de nenhum core.
	//  - O bloco atual fora das areas que o mixer escreve a cada tick (o cabecalho e relido a cada tick).
	__forceinline bool LazySleep(const V_Voice& vc, LazyVoice& L, u32 t, const IrqWatch& irq)
	{
		L.valid = false;
		if (vc.ADSR.Phase > V_ADSR::PHASE_STOPPED)
			return false;
		const u32 head = vc.NextA & 0xFFFF8;
		if (vc.Modulated)
		{
			Rx6hProf::Count(Rx6hProf::SpuSleepMod);
			return false;
		}
		if (vc.Volume.Left.Enable || vc.Volume.Right.Enable)
		{
			Rx6hProf::Count(Rx6hProf::SpuSleepVol);
			return false;
		}
		if (head == irq.a[0] || head == irq.a[1])
		{
			Rx6hProf::Count(Rx6hProf::SpuSleepIrq);
			return false;
		}
		if (vc.SP < 0 || LazyRisky(head))
		{
			Rx6hProf::Count(Rx6hProf::SpuSleepRisky);
			return false;
		}
		// O cabecalho do bloco atual e lido no inicio de cada tick. Se o tick que acabou de passar trocou de bloco, o
		// cabecalho novo ainda nao foi lido (LoopFlags e LoopStartA); a voz faz mais um tick antes de dormir.
		{
			const s8 flags = *GetMemPtr(head) >> 8;
			if (flags != vc.LoopFlags || ((flags & XAFLAG_LOOP_START) && !vc.LoopMode && vc.LoopStartA != head))
			{
				Rx6hProf::Count(Rx6hProf::SpuSleepNow);
				return false;
			}
		}
		const s32 need = static_cast<s32>(vc.DecPosWrite - vc.DecPosRead) - 12;
		const u32 p = LazyPitch(vc);
		if (need <= 0)
		{
			Rx6hProf::Count(Rx6hProf::SpuSleepNow);
			return false;
		}
		L.never = (p == 0);
		L.t0 = t;
		L.sp0 = static_cast<u64>(static_cast<u32>(vc.SP));
		L.rd0 = vc.DecPosRead;
		L.next = L.never ? t : t + static_cast<u32>((static_cast<u64>(need) * 4096 - L.sp0 + p - 1) / p);
		if (!L.never && L.next == t)
		{
			Rx6hProf::Count(Rx6hProf::SpuSleepNow);
			return false;
		}
		L.valid = true;
		Rx6hProf::Count(Rx6hProf::SpuSleepOk);
		return true;
	}

	// Voz parada: anda pela memoria sem tocar. Faz os ticks [ta, tb) de uma vez, exatamente como MixVoice faria tick a
	// tick (cabecalho do bloco a cada tick, uma palavra nova quando o buffer cai para 12 ou menos, fim de bloco com loop e
	// ENDX, SP e DecPosRead), mas pulando de leitura em leitura em vez de tick em tick. Para antes de qualquer tick em que
	// a voz bateria num endereco de IRQ ou leria um cabecalho numa area que o mixer escreve, e devolve esse tick (o
	// estado fica exato no inicio dele, para o tick a tick continuar). Devolve tb se fez tudo.
	// Vale so para voz parada, sem modulacao, sem volume deslizando e com SP >= 0 (StoppedWalkOk).
	__forceinline bool StoppedWalkOk(const V_Voice& vc)
	{
		return vc.ADSR.Phase == V_ADSR::PHASE_STOPPED && !vc.Modulated && !vc.Volume.Left.Enable && !vc.Volume.Right.Enable &&
			   vc.SP >= 0 && vc.SP < 0x40000000;
	}

	u32 StoppedWalk(V_Core& core, uint v, u32 ta, u32 tb, const IrqWatch& irq)
	{
		V_Voice& vc = core.Voices[v];
		const u64 p = std::min<u32>(vc.Pitch, 0x3FFF);
		const u64 sp0 = static_cast<u64>(vc.SP);
		const u32 rd0 = vc.DecPosRead;
		u32 t = ta;
		while (t != tb)
		{
			// Cabecalho do bloco atual, lido no inicio de cada tick.
			const u32 head = vc.NextA & 0xFFFF8;
			if (head == irq.a[0] || head == irq.a[1] || LazyRisky(head))
			{
				break;
			}
			vc.LoopFlags = *GetMemPtr(head) >> 8;
			if ((vc.LoopFlags & XAFLAG_LOOP_START) && !vc.LoopMode)
				vc.LoopStartA = head;

			// Proximo tick (>= t) em que o buffer cai para 12 ou menos.
			const s64 need = static_cast<s32>(vc.DecPosWrite - rd0) - 12;
			u32 td = t;
			if (need > 0)
			{
				const s64 num = need * 4096 - static_cast<s64>(sp0);
				if (num > 0)
				{
					if (p == 0)
					{
						t = tb;
						break;
					}
					const u64 k = (static_cast<u64>(num) + p - 1) / p;
					if (k >= static_cast<u32>(tb - ta))
					{
						t = tb;
						break;
					}
					if (static_cast<s32>(ta + static_cast<u32>(k) - t) > 0)
						td = ta + static_cast<u32>(k);
				}
			}
			if (static_cast<s32>(td - tb) >= 0)
			{
				t = tb;
				break;
			}

			// A leitura do tick td: os enderecos que ela confere com o IRQ, antes de mudar qualquer coisa.
			const u32 a1 = vc.NextA;
			const u32 n1 = (a1 + 1) & 0xFFFFF;
			bool hit = (a1 == irq.a[0] || a1 == irq.a[1]);
			if ((n1 & 7) == 0)
			{
				const u32 a2 = (vc.LoopFlags & XAFLAG_LOOP_END) ? vc.LoopStartA : n1;
				hit = hit || a2 == irq.a[0] || a2 == irq.a[1];
			}
			if (hit)
			{
				t = td;
				break;
			}
			vc.DecPosWrite += 4;
			vc.NextA = n1;
			if ((n1 & 7) == 0)
			{
				if (vc.LoopFlags & XAFLAG_LOOP_END)
				{
					core.Regs.ENDX |= (1 << v);
					vc.NextA = vc.LoopStartA;
					if (!(vc.LoopFlags & XAFLAG_LOOP))
						vc.Stop();
				}
				vc.NextA = (vc.NextA + 1) & 0xFFFFF;
				vc.SBuffer = nullptr;
			}
			t = td + 1;
		}
		if (t != ta)
		{
			const u64 total = sp0 + p * static_cast<u32>(t - ta);
			vc.SP = static_cast<s32>(total & 0xfff);
			vc.DecPosRead = rd0 + static_cast<u32>(total >> 12);
		}
		return t;
	}
} // namespace

void Rx6hSpuLazySyncImpl()
{
	for (int c = 0; c < 2; c++)
	{
		for (int v = 0; v < V_Core::NumVoices; v++)
		{
			LazyVoice& L = s_lazy[c][v];
			if (!L.valid)
				continue;
			if (s_lazy_mode == 1)
			{
				V_Voice& vc = Cores[c].Voices[v];
				LazyAt(vc, L, s_lazy_done + 1, vc.SP, vc.DecPosRead);
			}
			L.valid = false;
		}
	}
}

void Rx6hSpuLazyResetImpl()
{
	for (auto& core : s_lazy)
		for (LazyVoice& L : core)
			L.valid = false;
}

// Devolve true se a voz foi tratada aqui (dormindo e pulada, ou processada).
static __forceinline bool LazyMixVoice(uint coreidx, uint voiceidx, const IrqWatch& irq, StereoOut32& voiceOut, bool& playing)
{
	if (s_lazy_mode <= 0) [[unlikely]]
	{
		if (s_lazy_mode < 0)
			s_lazy_mode = Host::GetBaseBoolSettingValue("EmuCore/SPU2", "Rx6hLazyVoices", true) ?
							  (Host::GetBaseBoolSettingValue("EmuCore/SPU2", "Rx6hLazyVoicesCheck", false) ? 2 : 1) : 0;
		if (s_lazy_mode == 0)
			return false;
	}

	V_Core& thiscore(Cores[coreidx]);
	V_Voice& vc(thiscore.Voices[voiceidx]);
	LazyVoice& L = s_lazy[coreidx][voiceidx];
	const u32 t = Cycles;
	const bool quiet = L.valid && (L.never || static_cast<s32>(t - L.next) < 0);

	if (s_lazy_mode == 2) [[unlikely]]
	{
		// Conferencia: o codigo de sempre manda; o modelo tem de bater com ele.
		const u32 nexta = vc.NextA, lsa = vc.LoopStartA, wr = vc.DecPosWrite, endx = thiscore.Regs.ENDX;
		const s8 flags = vc.LoopFlags;
		if (L.valid)
		{
			Rx6hProf::Count(Rx6hProf::SpuLazyChecks);
			s32 sp;
			u32 rd;
			LazyAt(vc, L, t, sp, rd);
			if (sp != vc.SP || rd != vc.DecPosRead)
			{
				Rx6hProf::Count(Rx6hProf::SpuLazyBad);
				LazyNote("sp/rd", coreidx, voiceidx, vc, L, t, nexta);
			}
		}
		playing = MixVoice(coreidx, voiceidx, irq, voiceOut);
		if (quiet && (vc.NextA != nexta || vc.LoopStartA != lsa || vc.DecPosWrite != wr || thiscore.Regs.ENDX != endx ||
						 vc.LoopFlags != flags))
		{
			Rx6hProf::Count(Rx6hProf::SpuLazyBad);
			LazyNote(vc.LoopFlags != flags ? "flags" : (vc.NextA != nexta ? "nexta" : "outro"), coreidx, voiceidx, vc, L, t, nexta);
		}
		if (!quiet)
			LazySleep(vc, L, t + 1, irq);
		return true;
	}

	if (quiet)
	{
		// Dormindo: nada que o jogo ve muda neste tick; so a copia da voz 1 e 3 na memoria, que e 0 numa voz parada.
		Rx6hProf::Count(Rx6hProf::SpuLazySkipped);
		if (voiceidx == 1)
			spu2M_WriteFast(((0 == coreidx) ? 0x400 : 0xc00) + OutPos, 0, irq);
		else if (voiceidx == 3)
			spu2M_WriteFast(((0 == coreidx) ? 0x600 : 0xe00) + OutPos, 0, irq);
		playing = false;
		return true;
	}

	// Tick de leitura (ou voz acordada): poe SP e DecPosRead em dia, processa como sempre e ve se volta a dormir.
	if (L.valid)
	{
		LazyAt(vc, L, t, vc.SP, vc.DecPosRead);
		L.valid = false;
	}
	playing = MixVoice(coreidx, voiceidx, irq, voiceOut);
	if (!playing)
		LazySleep(vc, L, t + 1, irq);
	return true;
}

static __forceinline void MixCoreVoices(VoiceMixSet& dest, const uint coreidx, const IrqWatch& irq)
{
	V_Core& thiscore(Cores[coreidx]);

#if defined(__aarch64__)
	// dest is {Dry.L, Dry.R, Wet.L, Wet.R} = 4 contiguous s32, and each V_VoiceGates entry is the same
	// {DryL, DryR, WetL, WetR}. The two halves are summed in two s32x2 registers, which the loop can keep in the
	// callee-saved halves of v8-v15 across the calls it makes (SetIrqCall), instead of spilling a 128-bit accumulator
	// after every voice. A voice that is not playing adds (0 & gate) = 0, so it is skipped.
	// Bit-identical to the scalar version below.
	int32x2_t dry = vld1_s32(&dest.Dry.Left);
	int32x2_t wet = vld1_s32(&dest.Wet.Left);
	for (uint voiceidx = 0; voiceidx < V_Core::NumVoices; ++voiceidx)
	{
		StereoOut32 VVal;
		bool playing;
		if (!LazyMixVoice(coreidx, voiceidx, irq, VVal, playing)) // RX6H: vozes paradas preguicosas
			playing = MixVoice(coreidx, voiceidx, irq, VVal);
		if (!playing)
		{
			Rx6hProf::Count(Rx6hProf::SpuVoicesStopped); // RX6H: medidor
			continue;
		}
		Rx6hProf::Count(Rx6hProf::SpuVoicesPlaying); // RX6H: medidor
		const int32x2_t lr = vld1_s32(&VVal.Left);
		const V_VoiceGates& gate = thiscore.VoiceGates[voiceidx];
		dry = vadd_s32(dry, vand_s32(lr, vld1_s32(&gate.DryL)));
		wet = vadd_s32(wet, vand_s32(lr, vld1_s32(&gate.WetL)));
	}
	vst1_s32(&dest.Dry.Left, dry);
	vst1_s32(&dest.Wet.Left, wet);
	if (coreidx == 1)
		s_lazy_done = Cycles; // RX6H: vozes paradas preguicosas
#else
	for (uint voiceidx = 0; voiceidx < V_Core::NumVoices; ++voiceidx)
	{
		StereoOut32 VVal;
		bool playing;
		if (!LazyMixVoice(coreidx, voiceidx, irq, VVal, playing)) // RX6H: vozes paradas preguicosas
			playing = MixVoice(coreidx, voiceidx, irq, VVal);
		if (!playing)
			continue;

		// Note: Results from MixVoice are ranged at 16 bits.

		dest.Dry.Left += VVal.Left & thiscore.VoiceGates[voiceidx].DryL;
		dest.Dry.Right += VVal.Right & thiscore.VoiceGates[voiceidx].DryR;
		dest.Wet.Left += VVal.Left & thiscore.VoiceGates[voiceidx].WetL;
		dest.Wet.Right += VVal.Right & thiscore.VoiceGates[voiceidx].WetR;
	}
#endif
#if !defined(__aarch64__)
	if (coreidx == 1)
		s_lazy_done = Cycles; // RX6H: vozes paradas preguicosas
#endif
}

static __forceinline StereoOut32 MixCore(const uint coreidx, const VoiceMixSet& inVoices, const StereoOut32& Input, const StereoOut32& Ext, const IrqWatch& irq)
{
	V_Core& thiscore(Cores[coreidx]);

	thiscore.MasterVol.Update();
	UpdateNoise(thiscore);

	// Saturate final result to standard 16 bit range.
	const VoiceMixSet Voices(clamp_mix(inVoices.Dry), clamp_mix(inVoices.Wet));

	// Write Mixed results To Output Area
	spu2M_WriteFast(((0 == thiscore.Index) ? 0x1000 : 0x1800) + OutPos, Voices.Dry.Left, irq);
	spu2M_WriteFast(((0 == thiscore.Index) ? 0x1200 : 0x1A00) + OutPos, Voices.Dry.Right, irq);
	spu2M_WriteFast(((0 == thiscore.Index) ? 0x1400 : 0x1C00) + OutPos, Voices.Wet.Left, irq);
	spu2M_WriteFast(((0 == thiscore.Index) ? 0x1600 : 0x1E00) + OutPos, Voices.Wet.Right, irq);

	// Write mixed results to logfile (if enabled)

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(thiscore.Index, CoreSrc_DryVoiceMix, Voices.Dry);
	WaveDump::WriteCore(thiscore.Index, CoreSrc_WetVoiceMix, Voices.Wet);
#endif

	// Mix in the Input data

	StereoOut32 TD(
		Input.Left & thiscore.DryGate.InpL,
		Input.Right & thiscore.DryGate.InpR);

	// Mix in the Voice data
	TD.Left += Voices.Dry.Left & thiscore.DryGate.SndL;
	TD.Right += Voices.Dry.Right & thiscore.DryGate.SndR;

	// Mix in the External (nothing/core0) data
	TD.Left += Ext.Left & thiscore.DryGate.ExtL;
	TD.Right += Ext.Right & thiscore.DryGate.ExtR;

	// ----------------------------------------------------------------------------
	//    Reverberation Effects Processing
	// ----------------------------------------------------------------------------
	// SPU2 has an FxEnable bit which seems to disable all reverb processing *and*
	// output, but does *not* disable the advancing buffers.  IRQs are not triggered
	// and reverb is rendered silent.
	//
	// Technically we should advance the buffers even when fx are disabled.  However
	// there are two things that make this very unlikely to matter:
	//
	//  1. Any SPU2 app wanting to avoid noise or pops needs to clear the reverb buffers
	//     when adjusting settings anyway; so the read/write positions in the reverb
	//     buffer after FxEnabled is set back to 1 doesn't really matter.
	//
	//  2. Writes to ESA (and possibly EEA) reset the buffer pointers to 0.
	//
	// On the other hand, updating the buffer is cheap and easy, so might as well. ;)

	StereoOut32 TW;

	// Mix Input, Voice, and External data:

	TW.Left = Input.Left & thiscore.WetGate.InpL;
	TW.Right = Input.Right & thiscore.WetGate.InpR;

	TW.Left += Voices.Wet.Left & thiscore.WetGate.SndL;
	TW.Right += Voices.Wet.Right & thiscore.WetGate.SndR;
	TW.Left += Ext.Left & thiscore.WetGate.ExtL;
	TW.Right += Ext.Right & thiscore.WetGate.ExtR;

	// Lightweight audio mode (low-end Android CPU lever): keep wet-routed voices
	// audible but skip the considerably heavier SPU2 reverb pipeline (the
	// ReverbDownsample/Upsample FIR resamplers + comb/all-pass network in
	// DoReverb). Trades all echo/spatial reverb for CPU; off by default.
	if (EmuConfig.SPU2.LightweightMode)
		return TD + TW;

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(thiscore.Index, CoreSrc_PreReverb, TW);
#endif

	StereoOut32 RV = thiscore.DoReverb(TW);

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(thiscore.Index, CoreSrc_PostReverb, RV);
#endif

	// Mix Dry + Wet
	// (master volume is applied later to the result of both outputs added together).
	return TD + ApplyVolume(RV, thiscore.FxVol);
}

// RX6H: a parte de cada tick antes das vozes (leitura das entradas), separada para o som em blocos.
static __forceinline void MixTickInput(const bool arcade_spdif, StereoOut32& RawInput0, StereoOut32 InputData[2])
{
	// Note: Playmode 4 is SPDIF, which overrides other inputs.
	// An arcade board's SPDIF (Time Crisis 4's EXSOUND board) consumes core 0's input at the HiFi rate,
	// two samples per read, and has no transmitter we emulate: its raw ADMA input is mixed directly,
	// bypassing InpVol (PCSX2x6). A console's SPDIF stays silent here.
	if (arcade_spdif)
	{
		const StereoOut32 hifi = Cores[0].ReadInput_HiFi();
		RawInput0.Left = static_cast<s16>(hifi.Left & 0xFFFF);
		RawInput0.Right = static_cast<s16>(hifi.Left >> 16);
	}
	else
	{
		RawInput0 = Cores[0].ReadInput();
	}
	const StereoOut32 data[2] =
		{
			// SPDIF is on Core 0:
			// Fixme:
			// 1. We do not have an AC3 decoder for the bitstream.
			// 2. Games usually provide a normal ADMA stream as well and want to see it getting read!
			/*(PlayMode&4) ? StereoOut32::Empty : */ ApplyVolume(RawInput0, Cores[0].InpVol),

			// CDDA is on Core 1:
			(PlayMode & 8) ? StereoOut32::Empty : ApplyVolume(Cores[1].ReadInput(), Cores[1].InpVol)};
	InputData[0] = data[0];
	InputData[1] = data[1];

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(0, CoreSrc_Input, InputData[0]);
	WaveDump::WriteCore(1, CoreSrc_Input, InputData[1]);
#endif

}

// RX6H: a parte de cada tick depois das vozes (cores, reverb, saida, OutPos), separada para o som em blocos.
static __forceinline void MixTickFinish(const bool arcade_spdif, const StereoOut32& RawInput0, const StereoOut32 InputData[2],
	const VoiceMixSet VoiceData[2], const IrqWatch& irq)
{
	StereoOut32 Ext(MixCore(0, VoiceData[0], InputData[0], StereoOut32::Empty, irq));

	if (arcade_spdif)
	{
		Ext.Left += RawInput0.Left;
		Ext.Right += RawInput0.Right;
	}

	if ((!Arcade::IsActive() && (PlayMode & 4)) || (Cores[0].Mute != 0))
		Ext = StereoOut32::Empty;
	else
	{
		Ext = ApplyVolume(clamp_mix(Ext), Cores[0].MasterVol);
	}

	// Commit Core 0 output to ram before mixing Core 1:
	spu2M_WriteFast(0x800 + OutPos, Ext.Left, irq);
	spu2M_WriteFast(0xA00 + OutPos, Ext.Right, irq);

#ifdef PCSX2_DEVBUILD
	WaveDump::WriteCore(0, CoreSrc_External, Ext);
#endif

	Ext = ApplyVolume(Ext, Cores[1].ExtVol);
	StereoOut32 Out(MixCore(1, VoiceData[1], InputData[1], Ext, irq));

	if (PlayMode & 8)
	{
		// Experimental CDDA support
		// The CDDA overrides all other mixer output.  It's a direct feed!

		Out = Cores[1].ReadInput_HiFi();
		//WaveLog::WriteCore( 1, "CDDA-32", OutL, OutR );
	}
	else
	{
		Out = ApplyVolume(clamp_mix(Out), Cores[1].MasterVol);
	}

#ifdef PCSX2_DEVBUILD
	// Log final output to wavefile.
	WaveDump::WriteCore(1, CoreSrc_External, Out);
#endif

	// Optional stereo L<->R swap for devices forced into reverse-landscape (flipped
	// speakers). Applied to the final mixed sample, so it covers every output path.
	if (SPU2::IsSwapChannels())
	{
		const s32 tmp = Out.Left;
		Out.Left = Out.Right;
		Out.Right = tmp;
	}

	spu2Output(Out);

	// Update AutoDMA output positioning
	OutPos++;
	if (OutPos >= 0x200)
		OutPos = 0;
}

void spu2Mix()
{
	// Note: Playmode 4 is SPDIF, which overrides other inputs.
	// An arcade board's SPDIF (Time Crisis 4's EXSOUND board) consumes core 0's input at the HiFi rate,
	// two samples per read, and has no transmitter we emulate: its raw ADMA input is mixed directly,
	// bypassing InpVol (PCSX2x6). A console's SPDIF stays silent here.
	const bool arcade_spdif = Arcade::IsActive() && (PlayMode & 4);
	StereoOut32 RawInput0;
	StereoOut32 InputData[2];
	MixTickInput(arcade_spdif, RawInput0, InputData);

	// Todo: Replace me with memzero initializer!
	VoiceMixSet VoiceData[2] = {{StereoOut32(), StereoOut32()}, {StereoOut32(), StereoOut32()}}; // mixed voice data for each core.

	const IrqWatch irq;
	MixCoreVoices(VoiceData[0], 0, irq);
	MixCoreVoices(VoiceData[1], 1, irq);

	MixTickFinish(arcade_spdif, RawInput0, InputData, VoiceData, irq);
}


// ---------------------------------------------------------------------------------------------------------------------
// RX6H: som em blocos (decisions/2026-12-29-rx6h-ps2-som-em-blocos-completo.md).
//
// Duas partes, as duas exatas (o jogo ve os mesmos valores, nos mesmos momentos da IOP, que no tick a tick):
//
// 1. Adiar: o SPU2 nao e calculado a cada chamada da IOP (SPU2async, ~1 por tick), mas so quando algo de fora
//    precisa dele: escrita de registro, DMA, leitura de registro que o mixer muda, ou um tick que faz algo para
//    fora (interrupcao, fim de DMA, troca de metade do anel de auto-DMA). Rx6hSpuSafeTicks diz quantos ticks
//    seguidos, a partir do ultimo calculado, nao fazem nada para fora; enquanto os ticks devidos couberem ai, a
//    chamada so anda o DMA (CheckDMAProgress, que nao depende do mixer) e volta. As leituras de registros que o
//    mixer nao muda (volumes escritos, pitch, ADSR1/2, SSA, e o ENVX de voz parada) sao respondidas na hora.
//
// 2. Calcular em bloco: quando os ticks devidos sao varios e nenhuma voz le memoria que o proprio bloco escreve
//    (saidas 0x400-0x27FF, reverb), cada voz e calculada pelo bloco inteiro de uma vez (as que dormem pulam o bloco),
//    e depois os cores tick a tick (entrada, reverb, saida), na ordem de sempre. Voz modulada ou ruido: tick a tick.
// ---------------------------------------------------------------------------------------------------------------------
namespace
{
	constexpr u32 kBlockMax = 1024;
	VoiceMixSet s_block_mix[2][kBlockMax];

	// Intervalo circular [start, start + len) na memoria de 0x100000 palavras.
	__forceinline bool RangeHits(u32 start, u32 len, u32 lo, u32 hi) // [lo, hi)
	{
		start &= 0xFFFFF;
		if (len >= 0x100000)
			return true;
		const u32 end = start + len;
		if (end <= 0x100000)
			return start < hi && lo < end;
		return (start < hi && lo < 0x100000) || (0 < hi && lo < (end & 0xFFFFF));
	}

	__forceinline bool RangeHasAddr(u32 start, u32 len, u32 a)
	{
		return RangeHits(start, len, a & 0xFFFFF, (a & 0xFFFFF) + 1);
	}

	// Palavras que uma voz pode ler em n ticks. Consome no maximo (SP + n*pitch)/4096 amostras (SP < 4096 depois de
	// qualquer tick; antes do primeiro, o SP da voz); o buffer decodificado vai no maximo 16 amostras a frente; cada
	// palavra sao 4 amostras e cada bloco de 8 palavras tem 1 de cabecalho. Com folga. As leituras partem do bloco
	// atual ou do LoopStartA (e de pontos ja lidos depois deles). Voz modulada: pitch maximo.
	__forceinline u32 VoiceWords(const V_Voice& vc, u32 n)
	{
		const u64 p = vc.Modulated ? 0x3FFF : std::min<u32>(vc.Pitch, 0x3FFF);
		const u64 sp = 4096 + (vc.SP > 0 ? static_cast<u64>(vc.SP) : 0); // o SP de uma voz dormindo esta atrasado (< 4096)
		const u64 samples = (sp + p * n) / 4096 + 1 + 16;
		const u64 data = samples / 4 + 2;
		const u64 w = data + data / 7 + 16;
		return static_cast<u32>(std::min<u64>(w, 0x100000));
	}

	// A voz dorme o resto do bloco inteiro (do tick t0 ate t0 + n - 1)?
	__forceinline bool SleepsThrough(uint c, uint v, u32 t0, u32 n)
	{
		const LazyVoice& L = s_lazy[c][v];
		return s_lazy_mode == 1 && L.valid && (L.never || static_cast<s32>(L.next - (t0 + n)) >= 0);
	}

	// Alguma voz le, nos proximos n ticks, uma das faixas [lo, hi)?
	bool VoicesRead(u32 n, u32 lo, u32 hi)
	{
		for (uint c = 0; c < 2; c++)
		{
			for (uint v = 0; v < V_Core::NumVoices; v++)
			{
				const V_Voice& vc = Cores[c].Voices[v];
				if (SleepsThrough(c, v, Cycles + 1, n))
				{
					if (RangeHits(vc.NextA & 0xFFFF8, 8, lo, hi))
						return true;
					continue;
				}
				const u32 w = VoiceWords(vc, n);
				if (RangeHits(vc.NextA & 0xFFFF8, w, lo, hi) || RangeHits(vc.LoopStartA & 0xFFFF8, w, lo, hi))
					return true;
			}
		}
		return false;
	}

	bool VoicesReadAddr(u32 n, u32 a)
	{
		return VoicesRead(n, a & 0xFFFFF, (a & 0xFFFFF) + 1);
	}
} // namespace

// Quantos ticks seguidos, depois do ultimo calculado, nao fazem nada que se veja de fora do SPU2.
static u32 SafeTicks(u32 cap, Rx6hProf::Counter& why)
{
	// PlayMode 1 (PCM clone) nao muda nada no SPU2 (so os bits 2, 4 e 8 sao usados); o Mega Man X8 usa o 1.
	if ((PlayMode & ~1) != 0 || Arcade::IsActive())
	{
		why = Rx6hProf::SpuHzPlayMode;
		return 0;
	}
	// KeyOn/KeyOff escrito e ainda nao aplicado (TimeUpdate com 0 ticks devidos): a voz parte do StartA no proximo
	// tick, e as contas abaixo olham o NextA de agora; o IRQ no StartA sairia tarde. Nada se adia.
	for (uint c = 0; c < 2; c++)
		if (Cores[c].KeyOn || Cores[c].KeyOff)
		{
			why = Rx6hProf::SpuHzKey;
			return 0;
		}
	u32 safe = cap;
	why = Rx6hProf::SpuHzCap;
	const u32 pos = OutPos; // OutPos do proximo tick
	const auto cut = [&safe, &why](u32 v, Rx6hProf::Counter r) {
		if (v < safe)
		{
			safe = v;
			why = r;
		}
	};
	const auto upto = [&cut, pos](u32 out_target, Rx6hProf::Counter r) { // o tick cujo OutPos e out_target nao pode ser adiado
		cut((out_target - pos) & 0x1FF, r);
	};
	for (uint c = 0; c < 2; c++)
	{
		const V_Core& core = Cores[c];
		// Troca de metade do anel do auto-DMA (ReadInput: OutPos 0, 0x80, 0x100, 0x180).
		if (core.InputDataLeft >= 0x100 || (core.AutoDMACtrl & (c + 1)))
			cut((0x80 - (pos & 0x7F)) & 0x7F, Rx6hProf::SpuHzAdma);
		// Transferencia simulada em curso (ReadInput): a cada tick soma no MADR (HW_DMA4/7_MADR, que a IOP le
		// direto, sem passar pelo SPU2read) e, quando chega a 0, a interrupcao do DMA. Nada se adia.
		if (core.InputDataTransferred)
			cut(0, Rx6hProf::SpuHzIdt);
	}
	for (uint i = 0; i < 2; i++)
	{
		if (!Cores[i].IRQEnable)
			continue;
		const u32 a = Cores[i].IRQA & 0xFFFFF;
		// ReadInput confere o endereco da entrada lida (com o bit 0x200 apagado).
		for (uint c = 0; c < 2; c++)
		{
			const u32 off = (Cores[i].IRQA & 0xfffffdff) - (0x2000 + (c << 10));
			if (off < 0x200)
				upto(off, Rx6hProf::SpuHzIrqInput);
		}
		// Escritas do mixer (base + OutPos).
		static constexpr u32 kBases[] = {0x400, 0x600, 0xC00, 0xE00, 0x800, 0xA00, 0x1000, 0x1200, 0x1400, 0x1600, 0x1800,
			0x1A00, 0x1C00, 0x1E00};
		for (const u32 b : kBases)
			if (a - b < 0x200)
				upto(a - b, Rx6hProf::SpuHzIrqBases);
		// Reverb (DoReverb confere o IRQA com os enderecos do reverb a cada tick, com esta mesma condicao).
		for (uint c = 0; c < 2; c++)
			if (Cores[c].FxEnable && Cores[i].IRQA >= Cores[c].EffectsStartA && Cores[i].IRQA <= Cores[c].EffectsEndA)
				cut(0, Rx6hProf::SpuHzIrqReverb);
		// Vozes.
		if (safe > 0 && VoicesReadAddr(safe, a))
			cut(0, Rx6hProf::SpuHzIrqVoices);
	}
	return safe;
}

u32 Rx6hSpuSafeTicksImpl(u32 cap)
{
	Rx6hProf::Counter why;
	const u32 safe = SafeTicks(cap, why);
	Rx6hProf::Count(why);
	Rx6hProf::Count(safe == 0 ? Rx6hProf::SpuHz0 : (safe < 16 ? Rx6hProf::SpuHz1to15 : (safe < 128 ? Rx6hProf::SpuHz16to127 : Rx6hProf::SpuHz128up)));
	return safe;
}

// O bloco de n ticks pode ser calculado voz por voz?
static bool BlockOk(u32 n)
{
	if (n < 2 || (PlayMode & ~1) != 0 || Arcade::IsActive() || s_lazy_mode == 2)
		return false;
	for (uint c = 0; c < 2; c++)
	{
		const V_Core& core = Cores[c];
		for (uint v = 0; v < V_Core::NumVoices; v++)
		{
			const V_Voice& vc = core.Voices[v];
			if (vc.Modulated || (vc.Noise && vc.ADSR.Phase > V_ADSR::PHASE_STOPPED))
				return false;
		}
		// O reverb le a sua area a cada tick, ligado ou nao (so a escrita depende do FxEnable, e o RV entra na
		// saida sempre); se ela cair onde as vozes escrevem (0x400-0xFFF), a ordem importa.
		if (RangeHits(core.EffectsStartA & 0xFFFF8, (core.EffectsEndA - (core.EffectsStartA & 0xFFFF8)) + 1, 0x400, 0x1000))
			return false;
	}
	// Nenhuma voz pode ler o que o bloco escreve: saidas e entrada (0x400-0x27FF) e o reverb ligado.
	if (VoicesRead(n, 0x400, 0x2800))
		return false;
	for (uint c = 0; c < 2; c++)
	{
		const V_Core& core = Cores[c];
		if (!core.FxEnable)
			continue;
		if ((core.EffectsEndA & 0xFFFFF) < (core.EffectsStartA & 0xFFFF8))
			return false;
		if (VoicesRead(n, core.EffectsStartA & 0xFFFF8, (core.EffectsEndA & 0xFFFFF) + 1))
			return false;
	}
	return true;
}

// Calcula n ticks (os KeyOn/KeyOff pendentes ja aplicados pelo chamador). Devolve false sem mexer em nada se o
// bloco nao pode ser voz por voz.
bool Rx6hSpuMixBlockImpl(u32 n)
{
	if (s_lazy_mode < 0)
		s_lazy_mode = Host::GetBaseBoolSettingValue("EmuCore/SPU2", "Rx6hLazyVoices", true) ?
						  (Host::GetBaseBoolSettingValue("EmuCore/SPU2", "Rx6hLazyVoicesCheck", false) ? 2 : 1) : 0;
	if (n > kBlockMax || !BlockOk(n))
		return false;

	const u32 c0 = Cycles;
	const u16 o0 = OutPos;
	const IrqWatch irq;
	std::memset(s_block_mix, 0, sizeof(s_block_mix[0][0]) * n);
	std::memset(s_block_mix[1], 0, sizeof(s_block_mix[0][0]) * n);

	for (uint c = 0; c < 2; c++)
	{
		V_Core& thiscore = Cores[c];
		for (uint v = 0; v < V_Core::NumVoices; v++)
		{
			u32 k0 = 0; // primeiro tick do bloco que ainda falta fazer tick a tick
			V_Voice& wv = thiscore.Voices[v];
			if (s_lazy_mode == 1 && StoppedWalkOk(wv))
			{
				// Voz parada: o bloco inteiro de uma vez (de leitura em leitura).
				LazyVoice& L = s_lazy[c][v];
				if (L.valid)
				{
					LazyAt(wv, L, c0 + 1, wv.SP, wv.DecPosRead);
					L.valid = false;
				}
				Cycles = c0 + 1;
				OutPos = o0;
				k0 = StoppedWalk(thiscore, v, c0 + 1, c0 + 1 + n, irq) - (c0 + 1);
				Rx6hProf::Count(Rx6hProf::SpuWalkTicks, k0);
				Rx6hProf::Count(Rx6hProf::SpuVoicesStopped, k0);
				if (v == 1 || v == 3)
				{
					const u32 base = (v == 1) ? ((c == 0) ? 0x400 : 0xc00) : ((c == 0) ? 0x600 : 0xe00);
					for (u32 k = 0; k < k0; k++)
						spu2M_WriteFast(base + ((o0 + k) & 0x1FF), 0, irq);
				}
				if (k0 == n)
					continue;
				Rx6hProf::Count(Rx6hProf::SpuWalkStops);
			}
			else if (SleepsThrough(c, v, c0 + 1, n))
			{
				// Dorme o bloco inteiro: so a copia 0 das vozes 1 e 3.
				Rx6hProf::Count(Rx6hProf::SpuLazySkipped, n);
				Rx6hProf::Count(Rx6hProf::SpuVoicesStopped, n);
				if (v == 1 || v == 3)
				{
					const u32 base = (v == 1) ? ((c == 0) ? 0x400 : 0xc00) : ((c == 0) ? 0x600 : 0xe00);
					for (u32 k = 0; k < n; k++)
						spu2M_WriteFast(base + ((o0 + k) & 0x1FF), 0, irq);
				}
				continue;
			}
			const V_VoiceGates& gate = thiscore.VoiceGates[v];
			for (u32 k = k0; k < n; k++)
			{
				Cycles = c0 + 1 + k;
				OutPos = static_cast<u16>((o0 + k) & 0x1FF);
				StereoOut32 VVal;
				bool playing;
				if (!LazyMixVoice(c, v, irq, VVal, playing))
					playing = MixVoice(c, v, irq, VVal);
				if (!playing)
				{
					Rx6hProf::Count(Rx6hProf::SpuVoicesStopped);
					continue;
				}
				Rx6hProf::Count(Rx6hProf::SpuVoicesPlaying);
				VoiceMixSet& d = s_block_mix[c][k];
				d.Dry.Left += VVal.Left & gate.DryL;
				d.Dry.Right += VVal.Right & gate.DryR;
				d.Wet.Left += VVal.Left & gate.WetL;
				d.Wet.Right += VVal.Right & gate.WetR;
			}
		}
	}
	s_lazy_done = c0 + n; // as vozes ja passaram por todos os ticks do bloco

	const bool arcade_spdif = Arcade::IsActive() && (PlayMode & 4);
	OutPos = o0;
	for (u32 k = 0; k < n; k++)
	{
		Cycles = c0 + 1 + k;
		StereoOut32 RawInput0;
		StereoOut32 InputData[2];
		MixTickInput(arcade_spdif, RawInput0, InputData);
		const VoiceMixSet VoiceData[2] = {s_block_mix[0][k], s_block_mix[1][k]};
		MixTickFinish(arcade_spdif, RawInput0, InputData, VoiceData, irq); // anda o OutPos
	}
	Cycles = c0 + n;
	return true;
}

// Uma leitura deste registro (endereco & 0xFFFF, abaixo de 0x800) depende do mixer estar em dia?
bool Rx6hSpuReadNeedsMixImpl(u32 mem)
{
	if (mem >= 0x800)
		return true;
	const uint c = (mem & 0x400) ? 1 : 0;
	const u32 o = mem & 0x3FF;
	if (o < 0x180)
	{
		const V_Voice& vc = Cores[c].Voices[o >> 4];
		const bool key_pending = ((Cores[c].KeyOn | Cores[c].KeyOff) >> (o >> 4)) & 1; // aplicado no proximo tick
		switch (o & 0xF)
		{
			case 0x0: // VOLL (o valor escrito)
			case 0x2: // VOLR
			case 0x4: // PITCH
			case 0x6: // ADSR1
			case 0x8: // ADSR2
				return false;
			case 0xA: // ENVX: so anda com a voz tocando
				return key_pending || vc.ADSR.Phase > V_ADSR::PHASE_STOPPED;
			case 0xC: // VOLXL: so anda deslizando
				return key_pending || vc.Volume.Left.Enable;
			case 0xE:
				return key_pending || vc.Volume.Right.Enable;
		}
		return true;
	}
	if (o >= 0x180 && o < 0x19A) // PMON, NON, VMIX(E)L/R, MMIX: so mudam por escrita
		return false;
	if (o >= 0x1C0 && o < 0x1C0 + 12 * V_Core::NumVoices)
	{
		// SSA so muda por escrita ou no KeyOn (alinha o endereco); LSAX e NAX mudam a cada tick.
		const uint v = (o - 0x1C0) / 12;
		return ((o - 0x1C0) % 12) >= 4 || (((Cores[c].KeyOn | Cores[c].KeyOff) >> v) & 1);
	}
	return true;
}

MULTI_ISA_UNSHARED_END

// RX6H: as vozes paradas preguicosas sao chamadas de fora do mixer (spu2.cpp, Dma.cpp), fora do namespace do ISA.
#if !defined(MULTI_ISA_IS_FIRST) || MULTI_ISA_IS_FIRST
void Rx6hSpuLazySync()
{
	MULTI_ISA_SELECT(Rx6hSpuLazySyncImpl)();
	Rx6hSpuBlocksInvalidate(); // RX6H: som em blocos -- o estado mudou por fora, o horizonte vale de novo so depois do proximo calculo
}

void Rx6hSpuLazyReset()
{
	MULTI_ISA_SELECT(Rx6hSpuLazyResetImpl)();
	Rx6hSpuBlocksInvalidate();
	Rx6hSpuDeferDrop(); // so o carregar estado chama (spu2.cpp): o adiamento antigo nao vale mais
}

u32 Rx6hSpuSafeTicks(u32 cap)
{
	return MULTI_ISA_SELECT(Rx6hSpuSafeTicksImpl)(cap);
}

bool Rx6hSpuMixBlock(u32 n)
{
	return MULTI_ISA_SELECT(Rx6hSpuMixBlockImpl)(n);
}

bool Rx6hSpuReadNeedsMix(u32 mem)
{
	return MULTI_ISA_SELECT(Rx6hSpuReadNeedsMixImpl)(mem);
}
#endif
