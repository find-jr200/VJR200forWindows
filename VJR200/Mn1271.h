// license:BSD-3-Clause
// copyright-holders:FIND
#ifndef __MN1271_H__
#define __MN1271_H__
#include <MMSystem.h>
#include <atomic>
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

struct IAudioClient;
struct IAudioRenderClient;

enum class WasapiSampleFormat {
	Unknown,
	Float32,
	Int16,
	Int24,
	Int32
};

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
	void SetVolume(int vol);
	void SetPan(int ch, int vol);
	void FlushSoundBuffer(bool bEndOfFrame = false);
	void SoundOn();
	void SoundOff();
	bool GetRemoteStatus();
	bool GetReadStatus();
	bool GetWriteStatus();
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
	static const unsigned int MIN_RING_BUF_SAMPLES = 16384;
	static const unsigned int MAX_RING_BUF_SAMPLES = 262144;
	static const unsigned int BATCH_BUF_SIZE = 256;
	static const unsigned int SOUND_EVENT_TIMEOUT_MS = 200;
	static const unsigned int SOUND_REINIT_WAIT_MS = 200;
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

	IAudioClient* pAudioClient = nullptr;
	IAudioRenderClient* pRenderClient = nullptr;

	bool InitWasapi();
	bool InitWasapiDevice();
	void ReleaseWasapiDevice();
	bool StartWasapiStream();
	void StopWasapiStream();
	bool StopAudioThread();
	void ShutdownAudio();
	void HandleAudioError();
	HRESULT RenderAudioOutput();
	void ApplySamplingFrequency(unsigned int newRate);
	void UpdateClocksPerSample(int sampleRate);
	void ConvertSamplesToOutput(const float* src, uint8_t* dst, unsigned int frames) const;
	static unsigned int CalcRingCapacity(unsigned int sampleRate);
	static unsigned __stdcall SoundThreadProc(void* p);

	CRITICAL_SECTION csRing = {};
	CRITICAL_SECTION csAudio = {};
	bool bCsInitialized = false;
	HANDLE hSoundThread = NULL;
	HANDLE hStopEvent = NULL;
	HANDLE hControlEvent = NULL;
	HANDLE hAudioEvent = NULL;
	HANDLE hInitDoneEvent = NULL;
	bool bAudioAvailable = false;
	bool bDesiredPlaying = false;
	uint32_t soundStartGen = 0;
	int consecutiveErrors = 0;
	bool bEventDriven = true;
	DWORD pollIntervalMs = 5;
	UINT32 wasapiBufferFrames = 0;
	unsigned int wasapiChannels = 0;
	unsigned int wasapiBlockAlign = 0;
	WasapiSampleFormat wasapiFormat = WasapiSampleFormat::Unknown;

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
	int tickSampleRate = SAMPLING_FREQUENCY;
	std::atomic<int> activeSampleRate{ SAMPLING_FREQUENCY };
	unsigned int samplingFrequency = SAMPLING_FREQUENCY;
	unsigned int currentBufferMs = 40;
	double clocksPerSample = 0.0;
	double baseClocksPerSample = 0.0;
	bool bPlaying[3] = {};
	bool bSoundAudible[3] = {};
	float masterGain = 0.4f;
	float chGainL[3] = { 1.0f, 1.0f, 1.0f };
	float chGainR[3] = { 1.0f, 1.0f, 1.0f };
	unsigned int baseBufferFrames = 1764;
	int8_t soundOut[3] = {};
	int sampleAccum[3] = {};
	int sampleClockCount = 0;
	double sampleClockAccum = 0.0;
	float batchBuf[BATCH_BUF_SIZE * 2] = {};
	unsigned int batchCount = 0;
	std::vector<float> ringBuf;
	unsigned int ringCapacity = 0;
	unsigned int ringMask = 0;
	unsigned int ringReadPos = 0;
	unsigned int ringWritePos = 0;
	unsigned int ringCount = 0;
	float lastSampleL = 0.0f;
	float lastSampleR = 0.0f;
	unsigned int adaptiveExtraFrames = 0;
	unsigned int stableFrames = 0;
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
	UpdateClocksPerSample(activeSampleRate.load(std::memory_order_relaxed));
	UpdateSoundAudible();
	ResetSoundBuffers();
}

#endif