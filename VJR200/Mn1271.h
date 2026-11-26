// license:BSD-3-Clause
// copyright-holders:FIND
#ifndef __MN1271_H__
#define __MN1271_H__
#include <MMSystem.h>
#include <dsound.h>
#include <cstdint>
#include <vector>
#include <cereal/cereal.hpp>
#include "VJR200.h"

using namespace std;

enum class Reg3 { KACK = 1, KTEST = 2, KSTROBE = 4, INIT = 8, BUSY = 16, PSEL = 32, KEYSOUND = 64, KSTAT = 128 };
enum class Reg9 { KON = 16, SYSINT = 32, USERINT = 64 };
enum class IntenalTimer { COUNT = 1, PRESCALE = 24, BORROW = 32, IRQ = 64 };
enum class TimerCounter8 { DATA = 7, PRESCALE = 24, BORROW = 32, IRQ = 64 };
enum class TimerCounter16 { DATA = 7, PRESCALE = 8, PULSE = 16, BORROW = 32, IRQ = 64 };
enum class Reg1c { PI0_STAT = 1, PI1_STAT = 2, PI2_STAT = 4, SERIAL_STAT = 64 };
enum class Reg1d { TCA_STAT = 1, TCB_STAT = 2, TCC_STAT = 4, TCD_STAT = 8, TCE_STAT = 16, TCF_STAT = 32 };
enum class Reg1e { PI0_MASK = 1, PI1_MASK = 2, PI2_MASK = 4, SERIAL_MASK = 64 };
enum class Reg1f { TCA_MASK = 1, TCB_MASK = 2, TCC_MASK = 4, TCD_MASK = 8, TCE_MASK = 16, TCF_MASK = 32 };
enum class IrqType { KON = 1, SYSINT = 2, USERINT = 4, SERIAL = 128, TCA = 512, TCB = 1024, TCC = 2048, TCD = 4096, TCE = 8192, TCF = 16384 };
enum class PrinterOutput { TEXT, RAW, PNG };
enum class PrinterMaker { EPSON, PANASONIC };

class Mn1271
{
public:
	Mn1271();
	~Mn1271();
	bool Init(void);
	void TickTimerCounter();
	uint8_t IORead(uint8_t reg);
	uint8_t Read(uint8_t reg);
	uint8_t ReadForDebug(uint8_t r);
	void IOWrite(uint8_t r, uint8_t val);
	void Write(uint8_t ret, uint8_t val);
	void AssertIrq(int type);
	vector<uint8_t>* saveData = nullptr;

	void UpdateSoundBufferMs(int bufferMs);
	void CheckStatus();
	void SetVolume(int vol);
	void SetPan(int ch, int vol);
	void FlushSoundBuffer(bool bEndOfFrame = false);
	void SoundOn();
	void SoundOff();
	bool GetRemoteStatus();
	bool GetReadStatus();
	bool GetWriteStatus();
	bool IsCheatLoading();
	void SyncIrqLine();

	bool debugTcaEnable = true;
	bool debugTcbEnable = true;
	bool debugTccEnable = true;
	bool debugTcdEnable = true;
	bool debugTceEnable = true;
	bool debugTcfEnable = true;

	template <class Archive>
	void save(Archive & ar, std::uint32_t const version) const;
	template <class Archive>
	void load(Archive & ar, std::uint32_t const version);

protected:
	static const int SAMPLING_FREQUENCY = 44100;
	static const int SOUND_AMPLITUDE = 7000;
	static const int MIN_SOUND_HALF_CYCLES = 44; // 約15kHz上限（スピーカー保護・エイリアシング防止）
	static const unsigned int RING_BUF_SAMPLES = 16384;
	static const unsigned int BATCH_BUF_SIZE = 256;
	static const unsigned int SOUND_POLL_INTERVAL_MS = 8;
	static const unsigned int SOUND_STOP_TIMEOUT_MS = 2000;
	static const int MAX_CONSECUTIVE_AUDIO_ERRORS = 20;
	void SetIrqFlag();

	void Reg3_write(uint8_t val);
	void Reg5_write(uint8_t val);
	void Reg7_write(uint8_t val);
	void Reg9_write(uint8_t val);
	void Reg0d_write(uint8_t val);
	void Reg0e_write(uint8_t val);
	void Reg10_write(uint8_t val);
	void Reg12_write(uint8_t val);
	void Reg14_write(uint8_t val);
	void Reg16_write(uint8_t val);
	void Reg19_write(uint8_t val);
	void Reg1e_write(uint8_t val);
	void Reg1f_write(uint8_t val);
	void SetIrqMask1(int bit, int value);
	void SetIrqMask2(int bit, int value);
	void Reg7_read();

	LPDIRECTSOUND8		pDS = nullptr;
	LPDIRECTSOUNDBUFFER	pSecondary = nullptr;

	bool InitDirectSound();
	bool CreateSoundBuffer();
	void ShutdownAudio();
	void ClearDirectSoundBufferLocked();
	void HandleAudioErrorLocked();
	void PollSoundOutput();
	void PollSoundOutputLocked();
	static unsigned __stdcall SoundThreadProc(void* p);

	CRITICAL_SECTION csRing = {};
	CRITICAL_SECTION csDS = {};
	bool bCsInitialized = false;
	HANDLE hSoundThread = NULL;
	HANDLE hStopEvent = NULL;
	volatile LONG bAudioRunning = 0;
	bool bAudioAvailable = false;
	bool bAudioFaulted = false;
	bool bSoundPlaying = false;
	int consecutiveErrors = 0;

	void ResetSoundBuffers();
	unsigned int GetTargetBufferedLocked() const;
	void UpdateSoundAudible();

	uint8_t reg[32] = {};
	uint8_t reg17WriteBuf = 0, reg1aWriteBuf = 0;
	uint8_t reg18ReadBuf = 0, reg1bReadBuf = 0;

	unsigned int tcaSetVal = 0;
	unsigned int tcbSetVal = 0;
	unsigned int tccSetVal = 0;
	unsigned int tcdSetVal = 0;
	unsigned int tceHSetVal = 0;
	unsigned int tceLSetVal = 0;
	unsigned int tcfHSetVal = 0;
	unsigned int tcfLSetVal = 0;

	int tcaCountEnable = 0, tcbCountEnable = 0, tccCountEnable = 0, tcdCountEnable = 0, tceCountEnable = 0, tcfCountEnable = 0;
	int tcaCycleCount = 0, tcbCycleCount = 0, tccCycleCount = 0, tcdCycleCount = 0, tceCycleCount = 0, tcfCycleCount = 0;
	bool bReg18ReadLatched = false, bReg1bReadLatched = false;
	int tickCpuScale = 0;
	double clocksPerSample = 0.0;
	double baseClocksPerSample = 0.0;
	bool bPlaying[3] = {};
	bool bSoundAudible[3] = {};
	float masterGain = 0.4f;
	float chGainL[3] = { 1.0f, 1.0f, 1.0f };
	float chGainR[3] = { 1.0f, 1.0f, 1.0f };
	unsigned int baseBufferFrames = 1764;
	unsigned int dsBufferFrames = 0;
	DWORD dsBufferBytes = 0;
	DWORD dsWriteCursor = 0;
	std::vector<int16_t> mixBuf;
	int8_t soundOut[3] = {};
	int sampleAccum[3] = {};
	int sampleClockCount = 0;
	double sampleClockAccum = 0.0;
	int16_t batchBuf[BATCH_BUF_SIZE * 2] = {};
	unsigned int batchCount = 0;
	int16_t ringBuf[RING_BUF_SAMPLES * 2] = {};
	unsigned int ringReadPos = 0;
	unsigned int ringWritePos = 0;
	unsigned int ringCount = 0;
	int16_t lastSampleL = 0;
	int16_t lastSampleR = 0;
	unsigned int adaptiveExtraFrames = 0;
	unsigned int stablePollCount = 0;
	double smoothedRingCount = 0.0;
	bool bDrcInitialized = false;

	bool bSaving = false;
	bool bWrite = false;
	bool bRead = false;
	bool bRemoteOn = false;
	bool bEnterIrq = false;

	int preCpuScale = 100;
};

template<class Archive>
inline void Mn1271::save(Archive & ar, std::uint32_t const version) const
{
	ar(cereal::binary_data(&reg, sizeof(uint8_t) * 32));
	ar(reg17WriteBuf, reg1aWriteBuf, reg18ReadBuf, reg1bReadBuf);
	ar(debugTcaEnable, debugTcbEnable, debugTccEnable, debugTcdEnable, debugTceEnable, debugTcfEnable);
	ar(tcaSetVal, tcbSetVal, tccSetVal, tcdSetVal, tceHSetVal, tceLSetVal, tcfHSetVal, tcfLSetVal);
	ar(tcaCountEnable, tcbCountEnable, tccCountEnable, tcdCountEnable, tceCountEnable, tcfCountEnable);
	ar(tcaCycleCount, tcbCycleCount, tccCycleCount, tcdCycleCount, tceCycleCount, tcfCycleCount);
	for (int i = 0; i < 3; ++i) {
		ar(bPlaying[i], soundOut[i]);
	}
	ar(bWrite, bRead, bRemoteOn, bEnterIrq, preCpuScale);
	ar(bReg18ReadLatched, bReg1bReadLatched);
}

template<class Archive>
inline void Mn1271::load(Archive & ar, std::uint32_t const version)
{
	ar(cereal::binary_data(&reg, sizeof(uint8_t) * 32));
	ar(reg17WriteBuf, reg1aWriteBuf, reg18ReadBuf, reg1bReadBuf);
	ar(debugTcaEnable, debugTcbEnable, debugTccEnable, debugTcdEnable, debugTceEnable, debugTcfEnable);
	ar(tcaSetVal, tcbSetVal, tccSetVal, tcdSetVal, tceHSetVal, tceLSetVal, tcfHSetVal, tcfLSetVal);
	ar(tcaCountEnable, tcbCountEnable, tccCountEnable, tcdCountEnable, tceCountEnable, tcfCountEnable);
	ar(tcaCycleCount, tcbCycleCount, tccCycleCount, tcdCycleCount, tceCycleCount, tcfCycleCount);
	for (int i = 0; i < 3; ++i) {
		ar(bPlaying[i], soundOut[i]);
		if (bPlaying[i]) {
			if (soundOut[i] == 0) soundOut[i] = 1;
		}
		else {
			soundOut[i] = 0;
		}
	}
	ar(bWrite, bRead, bRemoteOn, bEnterIrq, preCpuScale);
	ar(bReg18ReadLatched, bReg1bReadLatched);

	// 進行中のCJRセーブ状態をクリア
	bSaving = false;
	if (saveData != nullptr) {
		delete saveData;
		saveData = nullptr;
	}

	// 異常な preCpuScale に対するガード
	if (preCpuScale <= 0 || preCpuScale > CPU_SPEED_MAX) {
		preCpuScale = (g_cpuScale > 0 && g_cpuScale <= CPU_SPEED_MAX) ? g_cpuScale : 100;
	}

	// ロード後の g_cpuScale に基づきクロック基準値を確定してからサウンドバッファをリセット
	if (g_cpuScale <= 0) {
		g_cpuScale = 100;
	}
	tickCpuScale = g_cpuScale;
	baseClocksPerSample = ((double)CLOCK * g_cpuScale * 0.01) / (double)SAMPLING_FREQUENCY;
	if (baseClocksPerSample <= 0.0) {
		baseClocksPerSample = (double)CLOCK / (double)SAMPLING_FREQUENCY;
	}
	clocksPerSample = baseClocksPerSample;
	UpdateSoundAudible();
	ResetSoundBuffers();
}

#endif