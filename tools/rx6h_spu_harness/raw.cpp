#include <cstdlib>
// Harness: definicoes cruas dos simbolos externos que o SPU2 usa (sem os cabecalhos do emulador).
#include <cstdint>
#include <cstring>
#define DATA(name, sym, size) alignas(64) unsigned char name[size] asm(sym);
DATA(r_EmuConfig, "EmuConfig", 1 << 20)
DATA(r_iopHw, "iopHw", 1 << 16)
DATA(r_psxCounters, "psxCounters", 1 << 14)
DATA(r_psxRegs, "psxRegs", 1 << 16)
DATA(r_s_session, "_ZN6Arcade9s_sessionE", 64)
DATA(r_g_counters, "_ZN8Rx6hProf10g_countersE", 1 << 12)
DATA(r_g_counting, "_ZN8Rx6hProf10g_countingE", 64)
DATA(r_g_spu_reads, "_ZN8Rx6hProf11g_spu_readsE", 1 << 15)
DATA(r_g_thread, "_ZN9IopThread8g_threadE", 1 << 16)
uint32_t r_PSXCLK asm("PSXCLK") = 36864000;
uint32_t r_psxNextDeltaCounter asm("psxNextDeltaCounter") = 0;
uint32_t r_psxNextStartCounter asm("psxNextStartCounter") = 0;
alignas(64) static unsigned char s_ioprambuf[1 << 23];
void* r_iopMem asm("iopMem") = s_ioprambuf;
extern const uint32_t r_ExposedIopRam asm("_ZN10Ps2MemSize13ExposedIopRamE");
const uint32_t r_ExposedIopRam = 0x200000;

// Interrupcoes que o SPU2 manda para a IOP: o teste conta e guarda o tick.
uint64_t g_h_irq[3];
void h_spu2Irq() asm("_Z7spu2Irqv");
void h_spu2Irq() { g_h_irq[0]++; }
void h_dma4() asm("_Z11spu2DMA4Irqv");
void h_dma4() { g_h_irq[1]++; }
void h_dma7() asm("_Z11spu2DMA7Irqv");
void h_dma7() { g_h_irq[2]++; }

// Chaves do ini: o teste escolhe.
int g_h_lazy = 1, g_h_blocks = 0;
bool h_getbool(const char* sec, const char* key, bool def) asm("_ZN4Host23GetBaseBoolSettingValueEPKcS1_b");
bool h_getbool(const char*, const char* key, bool def)
{
	if (!std::strcmp(key, "Rx6hLazyVoices"))
		return g_h_lazy != 0;
	if (!std::strcmp(key, "Rx6hLazyVoicesCheck"))
		return false;
	if (!std::strcmp(key, "Rx6hSpuBlocks"))
		return g_h_blocks != 0;
	return def;
}
int h_getint(const char* sec, const char* key, int def) asm("_ZN4Host22GetBaseIntSettingValueEPKcS1_i");
int h_getint(const char*, const char* key, int def)
{
	if (!std::strcmp(key, "Rx6hSpuBlockTicks") && std::getenv("RX6H_BT"))
		return std::atoi(std::getenv("RX6H_BT"));
	return def;
}

#define NOP(sym) extern "C" void sym##_stub() asm(#sym); extern "C" void sym##_stub() {}
#define NOPS(id, sym) extern "C" void id() asm(sym); extern "C" void id() {}
NOPS(s1, "_Z15iopMemClearCodejj")
NOPS(s2, "_ZN11AudioStream10WriteChunkEPKf")
NOPS(s3, "_ZN11AudioStream11EmptyBufferEv")
NOPS(s4, "_ZN11AudioStream12CreateStreamE12AudioBackendjRK21AudioStreamParametersPKcS5_bP5Error")
NOPS(s5, "_ZN11AudioStream14SetNominalRateEf")
NOPS(s6, "_ZN11AudioStream15SetOutputVolumeEj")
NOPS(s7, "_ZN11AudioStream16CreateNullStreamEjj")
NOPS(s8, "_ZN11AudioStream17SetStretchEnabledEb")
NOPS(s12, "_ZN3Log6WritevE8LOGLEVEL13ConsoleColorsPKcP13__va_list_tag")
NOPS(s13, "_ZN4Host16ReportErrorAsyncENSt3__117basic_string_viewIcNS0_11char_traitsIcEEEES4_")
NOPS(s14, "_ZN5ErrorC1Ev")
NOPS(s15, "_ZN5ErrorD1Ev")
NOPS(s16, "_ZN9IopThread6Thread11AcquireHoldENS_8HoldKindE")
NOPS(s17, "_ZN9IopThread6Thread11ReleaseHoldEv")
NOPS(s18, "_ZN9VMManager14GetLimiterModeEv")
NOPS(s19, "_ZN9VMManager14GetTargetSpeedEv")
NOPS(s20, "_ZN9VMManager15GetFollowedRateEv")
NOPS(s21, "_ZN9VMManager27IsTargetSpeedAdjustedToHostEv")
NOPS(s22, "_ZN9VMManager8GetStateEv")
NOPS(s23, "_ZN3fmt3v127vformatENS0_17basic_string_viewIcEENS0_17basic_format_argsINS0_7contextEEE")
