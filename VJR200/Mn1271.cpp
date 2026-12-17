// license:BSD-3-Clause
// copyright-holders:FIND
////////////////////////////////////////////////////////////////////////////////////////////////////
//
// class Mn1271
// 周辺チップMN1271の機能を実装
//
// 機能:割り込み、サウンド、CMT、プリンタ
//
////////////////////////////////////////////////////////////////////////////////////////////////////
#include "stdafx.h"
#include <Shlobj.h>
#include <Shlwapi.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <avrt.h>
#include <mmreg.h>
#include <ks.h>
#include <ksmedia.h>
#include <process.h>
#include <algorithm>
#include <cstdio>
#include <iostream>
#include <fstream>
#include <math.h>
#include "VJR200.h"
#include "Mn1271.h"
#include "JRSystem.h"
#include "CjrFormat.h"
#include "AnalyzeWave.h"

#pragma comment(lib,"winmm.lib")
#pragma comment(lib, "avrt.lib")

extern JRSystem sys;

using namespace std;

namespace {
	const int PRESCALE_SHIFT[4] = { 0, 3, 6, 8 };

	const GUID SUBTYPE_IEEE_FLOAT_GUID = { STATIC_KSDATAFORMAT_SUBTYPE_IEEE_FLOAT };
	const GUID SUBTYPE_PCM_GUID = { STATIC_KSDATAFORMAT_SUBTYPE_PCM };

	inline int CalcInitialTimerCycle(unsigned int setVal, int shift)
	{
		return (int)((setVal + 1) << shift);
	}

	inline int CalcReloadTimerCycle(unsigned int setVal, unsigned int fullScale, int shift)
	{
		unsigned int ticks = (setVal == 0) ? fullScale : (setVal + 1);
		return (int)(ticks << shift);
	}

	inline float ClampSample(float v)
	{
		if (v > 1.0f) return 1.0f;
		if (v < -1.0f) return -1.0f;
		return v;
	}

	inline int16_t FloatToInt16(float s)
	{
		int32_t v = (int32_t)(ClampSample(s) * 32768.0f);
		if (v > 32767) return 32767;
		if (v < -32768) return -32768;
		return (int16_t)v;
	}

	inline uint32_t FloatToInt24Bits(float s)
	{
		int32_t v = (int32_t)(ClampSample(s) * 8388608.0f);
		if (v > 8388607) v = 8388607;
		if (v < -8388608) v = -8388608;
		return (uint32_t)v;
	}

	inline int32_t FloatToInt32(float s)
	{
		int64_t v = (int64_t)((double)ClampSample(s) * 2147483648.0);
		if (v > 2147483647LL) return INT32_MAX;
		if (v < -2147483648LL) return INT32_MIN;
		return (int32_t)v;
	}

	inline unsigned int SanitizeSoundBufferMs(int ms)
	{
		if (ms <= 0) return 40;
		if (ms < 20) return 20;
		if (ms > 100) return 100;
		return (unsigned int)ms;
	}

	bool IsBackgroundMuted()
	{
		if (g_bBGPlay || g_hMainWnd == NULL)
			return false;

		HWND hFg = GetForegroundWindow();
		if (hFg == NULL)
			return true;
		if (hFg == g_hMainWnd)
			return false;

		DWORD fgPid = 0;
		GetWindowThreadProcessId(hFg, &fgPid);
		return (fgPid != GetCurrentProcessId());
	}

	WasapiSampleFormat DetectSampleFormat(const WAVEFORMATEX* wf)
	{
		if (wf == nullptr)
			return WasapiSampleFormat::Unknown;
		if (wf->nChannels == 0 || wf->nSamplesPerSec < 8000 || wf->nSamplesPerSec > 384000)
			return WasapiSampleFormat::Unknown;
		if (wf->nBlockAlign != (wf->nChannels * wf->wBitsPerSample) / 8 || wf->nBlockAlign == 0)
			return WasapiSampleFormat::Unknown;

		if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
			if (wf->wBitsPerSample == 32)
				return WasapiSampleFormat::Float32;
			return WasapiSampleFormat::Unknown;
		}

		if (wf->wFormatTag == WAVE_FORMAT_PCM) {
			if (wf->wBitsPerSample == 16)
				return WasapiSampleFormat::Int16;
			if (wf->wBitsPerSample == 24)
				return WasapiSampleFormat::Int24;
			if (wf->wBitsPerSample == 32)
				return WasapiSampleFormat::Int32;
			return WasapiSampleFormat::Unknown;
		}

		if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= (sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX))) {
			const WAVEFORMATEXTENSIBLE* wfe = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
			if (IsEqualGUID(wfe->SubFormat, SUBTYPE_IEEE_FLOAT_GUID)) {
				if (wf->wBitsPerSample == 32)
					return WasapiSampleFormat::Float32;
			}
			else if (IsEqualGUID(wfe->SubFormat, SUBTYPE_PCM_GUID)) {
				if (wf->wBitsPerSample == 16)
					return WasapiSampleFormat::Int16;
				if (wf->wBitsPerSample == 24)
					return WasapiSampleFormat::Int24;
				if (wf->wBitsPerSample == 32)
					return WasapiSampleFormat::Int32;
			}
		}

		return WasapiSampleFormat::Unknown;
	}

#ifdef _DEBUG
	const char* SampleFormatName(WasapiSampleFormat fmt)
	{
		switch (fmt) {
		case WasapiSampleFormat::Float32: return "Float32";
		case WasapiSampleFormat::Int16: return "Int16";
		case WasapiSampleFormat::Int24: return "Int24";
		case WasapiSampleFormat::Int32: return "Int32";
		default: return "Unknown";
		}
	}
#endif
}

CEREAL_CLASS_VERSION(Mn1271, CEREAL_VER);

Mn1271::Mn1271()
{
}

Mn1271::~Mn1271()
{
	ShutdownAudio();

	if (saveData != nullptr) {
		delete saveData;
		saveData = nullptr;
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 初期化
//
////////////////////////////////////////////////////////////////////////////////////////////////////
bool Mn1271::Init(void)
{
	InitializeCriticalSection(&csRing);
	InitializeCriticalSection(&csAudio);
	bCsInitialized = true;

	currentBufferMs = SanitizeSoundBufferMs(g_soundBufferMs);

	if (g_cpuScale <= 0) {
		g_cpuScale = 100;
	}

	SetVolume(g_soundVolume);
	SetPan(2, g_stereo1);
	SetPan(0, g_stereo2);
	SetPan(1, g_stereo3);
	UpdateSoundAudible();

	// WASAPI とオーディオスレッド初期化（失敗時は無音フォールバックで続行）
	if (!InitWasapi()) {
		if (StopAudioThread()) {
			bAudioAvailable = false;
		}
		else {
			EnterCriticalSection(&csAudio);
			bAudioAvailable = false;
			LeaveCriticalSection(&csAudio);
		}
		ApplySamplingFrequency(SAMPLING_FREQUENCY);
	}

	UpdateClocksPerSample(activeSampleRate.load(std::memory_order_relaxed));
	for (int i = 0; i < 3; ++i) {
		sampleAccum[i] = 0;
	}
	batchCount = 0;
	sampleClockCount = 0;
	sampleClockAccum = 0.0;
	bDrcInitialized = false;

	return true;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サウンドのボリューム設定（ソフトウェアミキシング用ゲイン）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SetVolume(int vol)
{
	if (vol < 0) vol = 0;
	if (vol > 100) vol = 100;
	masterGain = (float)vol * 0.01f;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サウンドのパン設定（ソフトウェアミキシング用 L/R ゲイン）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SetPan(int ch, int val)
{
	if (ch < 0 || ch >= 3)
		return;
	if (val < 0) val = 0;
	if (val > 10) val = 10;

	int d = (val - 5) * 10;
	if (d == 0) {
		chGainL[ch] = 1.0f;
		chGainR[ch] = 1.0f;
	}
	else if (d < 0) {
		chGainL[ch] = 1.0f;
		chGainR[ch] = (val == 0) ? 0.0f : powf(10.0f, -(float)(d * d) / 2000.0f);
	}
	else {
		chGainL[ch] = (val == 10) ? 0.0f : powf(10.0f, -(float)(d * d) / 2000.0f);
		chGainR[ch] = 1.0f;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サウンドバッファ長の更新
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::UpdateSoundBufferMs(int bufferMs)
{
	unsigned int sanitized = SanitizeSoundBufferMs(bufferMs);

	if (bCsInitialized) EnterCriticalSection(&csRing);
	currentBufferMs = sanitized;
	baseBufferFrames = (unsigned int)(((uint64_t)samplingFrequency * sanitized) / 1000);
	adaptiveExtraFrames = 0;
	stableFrames = 0;
	if (bCsInitialized) LeaveCriticalSection(&csRing);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 可聴周波数上限キャッシュの更新
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::UpdateSoundAudible()
{
	int shiftC = PRESCALE_SHIFT[(reg[0x12] & (uint8_t)(TimerCounter8::PRESCALE)) >> 3];
	int shiftD = PRESCALE_SHIFT[(reg[0x14] & (uint8_t)(TimerCounter8::PRESCALE)) >> 3];
	int shiftF = PRESCALE_SHIFT[(reg[0x19] & (uint8_t)(TimerCounter16::PRESCALE)) >> 3];

	bSoundAudible[0] = (CalcReloadTimerCycle(tccSetVal, 0x100, shiftC) >= MIN_SOUND_HALF_CYCLES);
	bSoundAudible[1] = (CalcReloadTimerCycle(tcdSetVal, 0x100, shiftD) >= MIN_SOUND_HALF_CYCLES);
	bSoundAudible[2] = (CalcReloadTimerCycle((tcfHSetVal << 8) + tcfLSetVal, 0x10000, shiftF) >= MIN_SOUND_HALF_CYCLES);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// TCA～TCFのカウンタを更新し、割り込みをかける
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::TickTimerCounter()
{
	int curSampleRate = activeSampleRate.load(std::memory_order_relaxed);
	if (tickCpuScale != g_cpuScale || tickSampleRate != curSampleRate) {
		UpdateClocksPerSample(curSampleRate);
		if (sampleClockAccum >= clocksPerSample) sampleClockAccum = 0.0;
	}

	// テープロード用カウンタ
	if (((reg[7] & 0x40) != 0) && (g_pTapeFormat != nullptr))
		g_pTapeFormat->TickCounter();

	// TCA　シリアル
	if (tcaCountEnable != 0) {
		int shift = PRESCALE_SHIFT[(reg[0xe] & (uint8_t)(IntenalTimer::PRESCALE)) >> 3];
		--tcaCycleCount;
		if (tcaCycleCount < 0) {
			int tcaCycle = CalcReloadTimerCycle(tcaSetVal, 0x100, shift);
			tcaCycleCount = tcaCycle - 1;
			if (g_debug == -1 || debugTcaEnable) {
				AssertIrq((int)(IrqType::TCA));
				reg[0xe] |= 0x20;
			}
		}
		reg[0xf] = (uint8_t)(tcaCycleCount >> shift);
	}

	// TCB　テンポ
	if (tcbCountEnable != 0) {
		int shift = PRESCALE_SHIFT[(reg[0x10] & (uint8_t)(IntenalTimer::PRESCALE)) >> 3];
		--tcbCycleCount;
		if (tcbCycleCount < 0) {
			int tcbCycle = CalcReloadTimerCycle(tcbSetVal, 0x100, shift);
			tcbCycleCount = tcbCycle - 1;
			if (g_debug == -1 || debugTcbEnable) {
				AssertIrq((int)(IrqType::TCB));
				reg[0x10] |= 0x20;
			}
		}
		reg[0x11] = (uint8_t)(tcbCycleCount >> shift);
	}

	// TCC　サウンド
	if (tccCountEnable != 0) {
		int shift = PRESCALE_SHIFT[(reg[0x12] & (uint8_t)(TimerCounter8::PRESCALE)) >> 3];
		if (bPlaying[0] && bSoundAudible[0]) {
			sampleAccum[0] += soundOut[0];
		}
		--tccCycleCount;
		if (tccCycleCount < 0) {
			int tccCycle = CalcReloadTimerCycle(tccSetVal, 0x100, shift);
			if (bPlaying[0]) {
				soundOut[0] = -soundOut[0];
			}
			tccCycleCount = tccCycle - 1;
			if (g_debug == -1 || debugTccEnable) {
				AssertIrq((int)(IrqType::TCC));
				reg[0x12] |= 0x20;
			}
		}
		reg[0x13] = (uint8_t)(tccCycleCount >> shift);
	}

	// TCD　サウンド
	if (tcdCountEnable != 0) {
		int shift = PRESCALE_SHIFT[(reg[0x14] & (uint8_t)(TimerCounter8::PRESCALE)) >> 3];
		if (bPlaying[1] && bSoundAudible[1]) {
			sampleAccum[1] += soundOut[1];
		}
		--tcdCycleCount;
		if (tcdCycleCount < 0) {
			int tcdCycle = CalcReloadTimerCycle(tcdSetVal, 0x100, shift);
			if (bPlaying[1]) {
				soundOut[1] = -soundOut[1];
			}
			tcdCycleCount = tcdCycle - 1;
			if (g_debug == -1 || debugTcdEnable) {
				AssertIrq((int)(IrqType::TCD));
				reg[0x14] |= 0x20;
			}
		}
		reg[0x15] = (uint8_t)(tcdCycleCount >> shift);
	}

	// TCE　リアルタイム
	if (tceCountEnable != 0) {
		int shift = PRESCALE_SHIFT[(reg[0x16] & (uint8_t)(TimerCounter16::PRESCALE)) >> 3];
		--tceCycleCount;
		if (tceCycleCount < 0) {
			unsigned int tceVal = (tceHSetVal << 8) + tceLSetVal;
			int tceCycle = CalcReloadTimerCycle(tceVal, 0x10000, shift);
			tceCycleCount = tceCycle - 1;
			if (g_debug == -1 || debugTceEnable) {
				AssertIrq((int)(IrqType::TCE));
				reg[0x16] |= 0x20;
			}
		}
		int c = tceCycleCount >> shift;
		reg[0x17] = (uint8_t)(c >> 8);
		reg[0x18] = (uint8_t)(c & 0xff);
	}

	// TCF　サウンド
	if (tcfCountEnable != 0) {
		int shift = PRESCALE_SHIFT[(reg[0x19] & (uint8_t)(TimerCounter16::PRESCALE)) >> 3];
		if (bPlaying[2] && bSoundAudible[2]) {
			sampleAccum[2] += soundOut[2];
		}
		--tcfCycleCount;
		if (tcfCycleCount < 0) {
			unsigned int tcfVal = (tcfHSetVal << 8) + tcfLSetVal;
			int tcfCycle = CalcReloadTimerCycle(tcfVal, 0x10000, shift);
			if (bPlaying[2]) {
				soundOut[2] = -soundOut[2];
			}
			tcfCycleCount = tcfCycle - 1;
			if (g_debug == -1 || debugTcfEnable) {
				AssertIrq((int)(IrqType::TCF));
				reg[0x19] |= 0x20;
			}
		}
		int c = tcfCycleCount >> shift;
		reg[0x1a] = (uint8_t)(c >> 8);
		reg[0x1b] = (uint8_t)(c & 0xff);
	}

	// 出力サンプルレートへのダウンサンプリング（ボックスフィルタ平均化＋ステレオミキシング）
	++sampleClockCount;
	sampleClockAccum += 1.0;
	if (sampleClockAccum >= clocksPerSample) {
		sampleClockAccum -= clocksPerSample;
		float mixL = 0.0f;
		float mixR = 0.0f;
		for (int i = 0; i < 3; ++i) {
			float chSample = (float)sampleAccum[i];
			sampleAccum[i] = 0;
			mixL += chSample * chGainL[i];
			mixR += chSample * chGainR[i];
		}
		float scale = ((float)SOUND_AMPLITUDE / 32768.0f) * masterGain / (float)sampleClockCount;
		sampleClockCount = 0;
		batchBuf[batchCount * 2] = ClampSample(mixL * scale);
		batchBuf[batchCount * 2 + 1] = ClampSample(mixR * scale);
		if (++batchCount >= BATCH_BUF_SIZE) {
			FlushSoundBuffer();
		}
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// IRQ
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::AssertIrq(int type)
{
	switch (type)
	{
	case (int)(IrqType::KON) :
		if (reg[0x1e] & (uint8_t)Reg1e::PI0_MASK) {
			reg[0x1c] |= (uint8_t)Reg1c::PI0_STAT;
		}
		break;
	case (int)(IrqType::SYSINT) :
		if (reg[0x1e] & (uint8_t)Reg1e::PI1_MASK) {
			reg[0x1c] |= (uint8_t)Reg1c::PI1_STAT;
		}
		break;
	case (int)(IrqType::USERINT) :
		if (reg[0x1e] & (uint8_t)Reg1e::PI2_MASK) {
			reg[0x1c] |= (uint8_t)Reg1c::PI2_STAT;
		}
		break;
	case (int)(IrqType::SERIAL) :
		if (reg[0x1e] & (uint8_t)Reg1e::SERIAL_MASK) {
			reg[0x1c] |= (uint8_t)Reg1c::SERIAL_STAT;
		}
		break;
	case (int)(IrqType::TCA) :
		if (reg[0x1f] & (uint8_t)Reg1f::TCA_MASK) {
			reg[0x1d] |= (uint8_t)Reg1d::TCA_STAT;
		}
		break;
	case (int)(IrqType::TCB) :
		if (reg[0x1f] & (uint8_t)Reg1f::TCB_MASK) {
			reg[0x1d] |= (uint8_t)Reg1d::TCB_STAT;
		}
		break;
	case (int)(IrqType::TCC) :
		if (reg[0x1f] & (uint8_t)Reg1f::TCC_MASK) {
			reg[0x1d] |= (uint8_t)Reg1d::TCC_STAT;
		}
		break;
	case (int)(IrqType::TCD) :
		if (reg[0x1f] & (uint8_t)Reg1f::TCD_MASK) {
			reg[0x1d] |= (uint8_t)Reg1d::TCD_STAT;
		}
		break;
	case (int)(IrqType::TCE) :
		if (reg[0x1f] & (uint8_t)Reg1f::TCE_MASK) {
			reg[0x1d] |= (uint8_t)Reg1d::TCE_STAT;
		}
		break;
	case (int)(IrqType::TCF) :
		if (reg[0x1f] & (uint8_t)Reg1f::TCF_MASK) {
			reg[0x1d] |= (uint8_t)Reg1d::TCF_STAT;
		}
		break;
	}
	SetIrqFlag();
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x1C, 0x1DのMSB設定とCPU IRQライン同期
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SetIrqFlag()
{
	if ((reg[0x1c] & reg[0x1e] & 0x7f) || (reg[0x1d] & reg[0x1f] & 0x7f)) {
		reg[0x1c] |= 0x80;
		reg[0x1d] |= 0x80;
		if (sys.pCpu != nullptr) {
			sys.pCpu->irq();
		}
	}
	else {
		reg[0x1c] &= 0x7f;
		reg[0x1d] &= 0x7f;
		if (sys.pCpu != nullptr) {
			sys.pCpu->clear_irq();
		}
	}
}

void Mn1271::SyncIrqLine()
{
	SetIrqFlag();
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// MN1271に接続された周辺デバイスからのレジスタ読み出し
//
////////////////////////////////////////////////////////////////////////////////////////////////////
uint8_t Mn1271::IORead(uint8_t r)
{
	if (r < 0 || r > 0x1d) return 0;

	return reg[r];
}

////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ読み出し
//
////////////////////////////////////////////////////////////////////////////////////////////////////
uint8_t Mn1271::Read(uint8_t r)
{
	uint8_t b = 0;

	if (r < 0 || r > 0x1f) return 0;

	switch (r)
	{
	case 0:
		b = reg[r];
		break;
	case 1:
		b = reg[r];
		break;
	case 2:
		b = reg[r];
		break;
	case 3:
		if ((g_prOutput == (int)PrinterOutput::TEXT) ||
			((g_prOutput == (int)PrinterOutput::RAW) && (g_prMaker == (int)PrinterMaker::PANASONIC)))
			// Panasonic
			b = reg[r] | 0x30;
		else
			// EPSON
			b = reg[r] | 0x10;
		break;
	case 4:
		b = reg[r];
		break;
	case 5:
		b = reg[r];
		break;
	case 6:
		b = reg[r];
		break;
	case 7:
		Reg7_read();
		b = reg[r];
		break;
	case 8:
		b = reg[r];
		break;
	case 9:
		b = reg[r];
		break;
	case 0xa:
		b = reg[r];
		reg[r] = 0;
		break;
	case 0xb:
		b = reg[r];
		break;
	case 0xc:
		b = reg[r] | 0x20; // SAVE用の細工
		break;
	case 0xd:
		b = reg[r];
		break;
	case 0x0e:
		b = reg[r];
		reg[r] &= ~(uint8_t)(IntenalTimer::BORROW);
		reg[0x1d] &= 0xfe;
		SetIrqFlag();
		break;
	case 0xf:
		b = reg[r];
		break;
	case 0x10:
		b = reg[r];
		reg[r] &= ~(uint8_t)(IntenalTimer::BORROW);
		reg[0x1d] &= 0xfd;
		SetIrqFlag();
		break;
	case 0x11:
		b = reg[r];
		break;
	case 0x12:
		b = reg[r];
		reg[r] &= ~(uint8_t)(TimerCounter8::BORROW);
		reg[0x1d] &= 0xfb;
		SetIrqFlag();
		break;
	case 0x13:
		b = reg[r];
		break;
	case 0x14:
		b = reg[r];
		reg[r] &= ~(uint8_t)(TimerCounter8::BORROW);
		reg[0x1d] &= 0xf7;
		SetIrqFlag();
		break;
	case 0x15:
		b = reg[r];
		break;
	case 0x16:
		b = reg[r];
		reg[r] &= ~(uint8_t)(TimerCounter16::BORROW);
		reg[0x1d] &= 0xef;
		SetIrqFlag();
		break;
	case 0x17:
		b = reg[r];
		reg18ReadBuf = reg[0x18];
		bReg18ReadLatched = true;
		break;
	case 0x18:
		if (bReg18ReadLatched) {
			b = reg18ReadBuf;
			bReg18ReadLatched = false;
		}
		else {
			b = reg[r];
		}
		break;
	case 0x19:
		b = reg[r];
		reg[r] &= ~(uint8_t)(TimerCounter16::BORROW);
		reg[0x1d] &= 0xdf;
		SetIrqFlag();
		break;
	case 0x1a:
		b = reg[r];
		reg1bReadBuf = reg[0x1b];
		bReg1bReadLatched = true;
		break;
	case 0x1b:
		if (bReg1bReadLatched) {
			b = reg1bReadBuf;
			bReg1bReadLatched = false;
		}
		else {
			b = reg[r];
		}
		break;
	case 0x1c:
		b = reg[r];
		reg[0x1c] = 0;
		SetIrqFlag();
		break;
	case 0x1d:
		b = reg[r];
		break;
	case 0x1e:
		b = reg[r];
		break;
	case 0x1f:
		b = reg[r];
		break;
	}
	return b;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ読み出し（デバッグ用）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
uint8_t Mn1271::ReadForDebug(uint8_t r)
{
	uint8_t b = 0;

	if (r < 0 || r > 0x1f) return 0;

	switch (r)
	{
	case 0:
		b = reg[r];
		break;
	case 1:
		b = reg[r];
		break;
	case 2:
		b = reg[r];
		break;
	case 3:
		if ((g_prOutput == (int)PrinterOutput::TEXT) ||
			((g_prOutput == (int)PrinterOutput::RAW) && (g_prMaker == (int)PrinterMaker::PANASONIC)))
			// Panasonic
			b = reg[r] | 0x30;
		else
			// EPSON
			b = reg[r] | 0x10;
		break;
	case 4:
		b = reg[r];
		break;
	case 5:
		b = reg[r];
		break;
	case 6:
		b = reg[r];
		break;
	case 7:
		b = reg[r];
		break;
	case 8:
		b = reg[r];
		break;
	case 9:
		b = reg[r];
		break;
	case 0xa:
		b = reg[r];
		break;
	case 0xb:
		b = reg[r];
		break;
	case 0xc:
		b = reg[r];
		break;
	case 0xd:
		b = reg[r];
		break;
	case 0x0e:
		b = reg[r];
		break;
	case 0xf:
		b = reg[r];
		break;
	case 0x10:
		b = reg[r];
		break;
	case 0x11:
		b = reg[r];
		break;
	case 0x12:
		b = reg[r];
		break;
	case 0x13:
		b = reg[r];
		break;
	case 0x14:
		b = reg[r];
		break;
	case 0x15:
		b = reg[r];
		break;
	case 0x16:
		b = reg[r];
		break;
	case 0x17:
		b = reg[r];
		break;
	case 0x18:
		b = reg[r];
		break;
	case 0x19:
		b = reg[r];
		break;
	case 0x1a:
		b = reg[r];
		break;
	case 0x1b:
		b = reg[r];
		break;
	case 0x1c:
		b = reg[r];
		break;
	case 0x1d:
		b = reg[r];
		break;
	case 0x1e:
		b = reg[r];
		break;
	case 0x1f:
		b = reg[r];
		break;
	}
	return b;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x07読み出し時の個別処理（Load処理用）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg7_read()
{
	uint8_t b;
	bRead = true;
	if ((reg[7] & 0x40) != 0 && g_pTapeFormat != nullptr) {
		b = reg[7] & 0x7f;
		b |= g_pTapeFormat->GetLoadData() * 0x80;
		reg[7] = b;
	}
}



////////////////////////////////////////////////////////////////////////////////////////////////////
//
// MN1271に接続された周辺デバイスからのレジスタ書き込み
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::IOWrite(uint8_t r, uint8_t val)
{
	if (r < 0 || r > 0x1d) return;

	reg[r] = val;
}



////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ書き込み
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Write(uint8_t r, uint8_t val)
{
	if (r < 0 || r > 0x1f) return;

	switch (r)
	{
	case 0:
		reg[r] = val;
		break;
	case 1:
	{
		reg[r] = val & reg[0];
		break;
	}
	case 2:
		reg[r] = val;
		break;
	case 3:
	{
		reg[r] = val & reg[2];
		Reg3_write(val);
		break;
	}
	case 4:
		reg[r] = val;
		break;
	case 5:
	{
		reg[r] = (val & reg[4]) | ~reg[4];
		Reg5_write(val);
		break;
	}
	case 6:
		reg[r] = val;
		break;
	case 7:
	{
		reg[r] = val & reg[6];
		Reg7_write(val);
		break;
	}
	case 8:
		reg[r] = val & 0x77;
		break;
	case 9:
		reg[r] = val & 0x77;
		Reg9_write(val);
		break;
	case 0xa:
		reg[r] = val & 0x87;
		break;
	case 0xb:
		reg[r] = val & 0x9f;
		break;
	case 0xc:
		reg[r] = val;
		SetIrqMask1(6, (val & 64) ? 1 : 0);
		SetIrqFlag();
		break;
	case 0xd:
		reg[r] = val;
		Reg0d_write(val);
		break;
	case 0xe:
		reg[r] = val & 0x59;
		reg[0x1d] &= 0xfe;

		Reg0e_write(val);
		tcaCycleCount = CalcInitialTimerCycle(tcaSetVal, PRESCALE_SHIFT[(reg[0xe] & (uint8_t)(IntenalTimer::PRESCALE)) >> 3]) - 1;
		SetIrqMask2(0, (val & 64) ? 1 : 0);
		SetIrqFlag();
		break;
	case 0xf:
		reg[r] = val;
		tcaSetVal = val;
		tcaCycleCount = CalcInitialTimerCycle(tcaSetVal, PRESCALE_SHIFT[(reg[0xe] & (uint8_t)(IntenalTimer::PRESCALE)) >> 3]) - 1;
		reg[0xe] &= 0x59;
		break;
	case 0x10:
		reg[r] = val & 0x59;
		reg[0x1d] &= 0xfd;

		Reg10_write(val);
		tcbCycleCount = CalcInitialTimerCycle(tcbSetVal, PRESCALE_SHIFT[(reg[0x10] & (uint8_t)(IntenalTimer::PRESCALE)) >> 3]) - 1;
		SetIrqMask2(1, (val & 64) ? 1 : 0);
		SetIrqFlag();
		break;
	case 0x11:
		reg[r] = val;
		tcbSetVal = val;
		tcbCycleCount = CalcInitialTimerCycle(tcbSetVal, PRESCALE_SHIFT[(reg[0x10] & (uint8_t)(IntenalTimer::PRESCALE)) >> 3]) - 1;
		reg[0x10] &= 0x59;
		break;
	case 0x12:
		reg[r] = val & 0x5f;
		reg[0x1d] &= 0xfb;

		Reg12_write(val);
		tccCycleCount = CalcInitialTimerCycle(tccSetVal, PRESCALE_SHIFT[(reg[0x12] & (uint8_t)(TimerCounter8::PRESCALE)) >> 3]) - 1;
		UpdateSoundAudible();
		SetIrqMask2(2, (val & 64) ? 1 : 0);
		SetIrqFlag();
		break;
	case 0x13:
		reg[r] = val;
		tccSetVal = val;
		tccCycleCount = CalcInitialTimerCycle(tccSetVal, PRESCALE_SHIFT[(reg[0x12] & (uint8_t)(TimerCounter8::PRESCALE)) >> 3]) - 1;
		UpdateSoundAudible();
		reg[0x12] &= 0x5f;
		break;
	case 0x14:
		reg[r] = val & 0x5f;
		reg[0x1d] &= 0xf7;

		Reg14_write(val);
		tcdCycleCount = CalcInitialTimerCycle(tcdSetVal, PRESCALE_SHIFT[(reg[0x14] & (uint8_t)(TimerCounter8::PRESCALE)) >> 3]) - 1;
		UpdateSoundAudible();
		SetIrqMask2(3, (val & 64) ? 1 : 0);
		SetIrqFlag();
		break;
	case 0x15:
		reg[r] = val;
		tcdSetVal = val;
		tcdCycleCount = CalcInitialTimerCycle(tcdSetVal, PRESCALE_SHIFT[(reg[0x14] & (uint8_t)(TimerCounter8::PRESCALE)) >> 3]) - 1;
		UpdateSoundAudible();
		reg[0x14] &= 0x5f;
		break;
	case 0x16:
		reg[r] = val & 0x5f;
		reg[0x1d] &= 0xef;

		Reg16_write(val);
		tceCycleCount = CalcInitialTimerCycle((tceHSetVal << 8) | tceLSetVal, PRESCALE_SHIFT[(reg[0x16] & (uint8_t)(TimerCounter16::PRESCALE)) >> 3]) - 1;
		if (tceCountEnable != 0)
			bReg18ReadLatched = false;
		SetIrqMask2(4, (val & 64) ? 1 : 0);
		SetIrqFlag();
		break;
	case 0x17:
		reg17WriteBuf = val;
		break;
	case 0x18:
		reg[0x17] = reg17WriteBuf;
		tceHSetVal = reg17WriteBuf;

		reg[r] = val;
		tceLSetVal = val;

		tceCycleCount = CalcInitialTimerCycle((tceHSetVal << 8) | tceLSetVal, PRESCALE_SHIFT[(reg[0x16] & (uint8_t)(TimerCounter16::PRESCALE)) >> 3]) - 1;
		bReg18ReadLatched = false;
		reg[0x16] &= 0x5f;
		break;
	case 0x19:
		reg[r] = val & 0x5f;
		reg[0x1d] &= 0xdf;

		Reg19_write(val);
		tcfCycleCount = CalcInitialTimerCycle((tcfHSetVal << 8) | tcfLSetVal, PRESCALE_SHIFT[(reg[0x19] & (uint8_t)(TimerCounter16::PRESCALE)) >> 3]) - 1;
		UpdateSoundAudible();
		if (tcfCountEnable != 0)
			bReg1bReadLatched = false;
		SetIrqMask2(5, (val & 64) ? 1 : 0);
		SetIrqFlag();
		break;
	case 0x1a:
		reg1aWriteBuf = val;
		break;
	case 0x1b:
		reg[0x1a] = reg1aWriteBuf;
		tcfHSetVal = reg1aWriteBuf;

		reg[r] = val;
		tcfLSetVal = val;

		tcfCycleCount = CalcInitialTimerCycle((tcfHSetVal << 8) | tcfLSetVal, PRESCALE_SHIFT[(reg[0x19] & (uint8_t)(TimerCounter16::PRESCALE)) >> 3]) - 1;
		UpdateSoundAudible();
		bReg1bReadLatched = false;
		reg[0x19] &= 0x5f;
		break;
	case 0x1c:
		break;
	case 0x1d:
		break;
	case 0x1e:
		reg[r] = val & 0x47;
		Reg1e_write(val);
		SetIrqFlag();
		break;
	case 0x1f:
		reg[r] = val & 0x3f;
		Reg1f_write(val);
		SetIrqFlag();
		break;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x1e書きかえ
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SetIrqMask1(int bit, int value)
{
	uint8_t tmp = reg[0x1e];
	int mask = ~(1 << bit);
	tmp &= mask;
	reg[0x1e] = tmp | (value << bit);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x1f書きかえ
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SetIrqMask2(int bit, int value)
{
	uint8_t tmp = reg[0x1f];
	int mask = ~(1 << bit);
	tmp &= mask;
	reg[0x1f] = tmp | (value << bit);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x03書き込み時の個別処理（MN1544へキーボード処理）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg3_write(uint8_t val)
{
	sys.pMn1544->SetKeyTest(val);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x05書き込み時の個別処理（プリンタ出力）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg5_write(uint8_t val)
{
	val = ~val;

	sys.pPrinter->Write(val);

	return;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x07書き込み時の個別処理（CMT処理）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg7_write(uint8_t val)
{
	if ((val & 0x40) != 0 && bRemoteOn == false) {
		preCpuScale = g_cpuScale;
		if (g_bOverClockLoad) {
			g_cpuScale = CPU_SPEED_MAX;
		}
		bRemoteOn = true;
		if (g_pTapeFormat != nullptr)
			g_pTapeFormat->remoteOn();
	}

	if ((val & 0x40) == 0 && bRemoteOn == true) {
		if (g_bOverClockLoad && preCpuScale > 0) {
			g_cpuScale = preCpuScale;
		}
		bRemoteOn = false;
		if (g_pTapeFormat != nullptr)
			g_pTapeFormat->remoteOff();
	}

	// SAVE終了時のファイル書き出し
	if (bSaving && (val & 0x40) == 0) {
		bSaving = false;

		AnalyzeWave a(saveData);
		try {
			a.AnalyzeWavData();
		}
		catch (int) {
			delete saveData;
			saveData = nullptr;
			return;
		}
		a.WriteCjrFile();
		delete saveData;
		saveData = nullptr;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x09書き込み時の個別処理（KONの割り込み）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg9_write(uint8_t val)
{
	if (val & (uint8_t)Reg9::KON) {
		AssertIrq((int)(IrqType::KON));
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// レジスタ0x0d書き込み時の個別処理（SAVEデータの書き出し）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg0d_write(uint8_t val)
{
	bWrite = true;

	if (g_pTapeFormat == nullptr || (g_pTapeFormat != nullptr && !_tcsncmp(g_pTapeFormat->GetType(), _T("CJR"), 3))) {
		// CJR書き出し
		if ((reg[0x07] & 0x40) != 0) {
			bSaving = true;
			if (saveData == nullptr)
			{
				saveData = new vector<uint8_t>();
				saveData->push_back(val);
			}
			else {
				saveData->push_back(val);
			}
			reg[0x0c] |= 0x20;
		}
	}
	else {
		// RAW書き出し
		g_pTapeFormat->WriteByte(val);
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サウンド再生の開始（エミュレータ実行中は常に再生）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SoundOn()
{
	g_bSoundOn = true;
	if (!bCsInitialized) {
		ResetSoundBuffers();
		return;
	}

	EnterCriticalSection(&csAudio);
	ResetSoundBuffers();
	if (bAudioAvailable) {
		bDesiredPlaying = true;
		++soundStartGen;
		if (hControlEvent != NULL) {
			SetEvent(hControlEvent);
		}
	}
	LeaveCriticalSection(&csAudio);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サウンド再生の停止
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SoundOff()
{
	g_bSoundOn = false;
	if (!bCsInitialized)
		return;

	EnterCriticalSection(&csAudio);
	bDesiredPlaying = false;
	if (hControlEvent != NULL) {
		SetEvent(hControlEvent);
	}
	LeaveCriticalSection(&csAudio);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// TCA（シリアル設定）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg0e_write(uint8_t val)
{
	if (val == 0x01) reg[0x0c] |= 0x20; // SAVE用
	tcaCountEnable = val & (uint8_t)(IntenalTimer::COUNT);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// TCB（テンポ設定）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg10_write(uint8_t val)
{
	tcbCountEnable = val & (uint8_t)(IntenalTimer::COUNT);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// TCC（サウンド設定）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg12_write(uint8_t val)
{
	int data = val & (uint8_t)(TimerCounter8::DATA);
	tccCountEnable = data ? 1 : 0;
	if (data == 6) {
		bPlaying[0] = true;
		if (soundOut[0] == 0)
			soundOut[0] = 1;
	}
	else {
		bPlaying[0] = false;
		soundOut[0] = 0;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// TCD（サウンド設定）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg14_write(uint8_t val)
{
	int data = val & (uint8_t)(TimerCounter8::DATA);
	tcdCountEnable = data ? 1 : 0;
	if (data == 6) {
		bPlaying[1] = true;
		if (soundOut[1] == 0)
			soundOut[1] = 1;
	}
	else {
		bPlaying[1] = false;
		soundOut[1] = 0;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// TCE（リアルタイム設定）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg16_write(uint8_t val)
{
	int data = val & (uint8_t)(TimerCounter16::DATA);
	if (data == 0) {
		tceCountEnable = 0;
	}
	else {
		tceCountEnable = 1;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// TCF（サウンド設定）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg19_write(uint8_t val)
{
	int data = val & (uint8_t)(TimerCounter16::DATA);
	tcfCountEnable = (data == 0) ? 0 : 1;
	if (data == 6) {
		bPlaying[2] = true;
		if (soundOut[2] == 0)
			soundOut[2] = 1;
	}
	else {
		bPlaying[2] = false;
		soundOut[2] = 0;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 割り込みマスク処理1
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg1e_write(uint8_t val)
{
	if (val & 64)
		reg[0xc] |= (uint8_t)IntenalTimer::IRQ;
	else
		reg[0xc] &= ~(uint8_t)IntenalTimer::IRQ;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 割り込みマスク処理2
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::Reg1f_write(uint8_t val)
{
	if (val & 1)
		reg[0xe] |= (uint8_t)IntenalTimer::IRQ;
	else
		reg[0xe] &= ~(uint8_t)IntenalTimer::IRQ;

	if (val & 2)
		reg[0x10] |= (uint8_t)IntenalTimer::IRQ;
	else
		reg[0x10] &= ~(uint8_t)IntenalTimer::IRQ;

	if (val & 4)
		reg[0x12] |= (uint8_t)TimerCounter8::IRQ;
	else
		reg[0x12] &= ~(uint8_t)TimerCounter8::IRQ;

	if (val & 8)
		reg[0x14] |= (uint8_t)TimerCounter8::IRQ;
	else
		reg[0x14] &= ~(uint8_t)TimerCounter8::IRQ;

	if (val & 16)
		reg[0x16] |= (uint8_t)TimerCounter16::IRQ;
	else
		reg[0x16] &= ~(uint8_t)TimerCounter16::IRQ;

	if (val & 32)
		reg[0x19] |= (uint8_t)TimerCounter16::IRQ;
	else
		reg[0x19] &= ~(uint8_t)TimerCounter16::IRQ;

}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// WASAPI とオーディオスレッドの初期化
//
////////////////////////////////////////////////////////////////////////////////////////////////////
bool Mn1271::InitWasapi()
{
	if (!bCsInitialized)
		return false;

	hStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
	hControlEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
	hAudioEvent = CreateEvent(NULL, FALSE, FALSE, NULL);
	hInitDoneEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (hStopEvent == NULL || hControlEvent == NULL || hAudioEvent == NULL || hInitDoneEvent == NULL) {
		return false;
	}

	bAudioAvailable = false;
	bDesiredPlaying = false;

	unsigned int threadId = 0;
	hSoundThread = (HANDLE)_beginthreadex(NULL, 0, &SoundThreadProc, this, 0, &threadId);
	if (hSoundThread == NULL) {
		return false;
	}

	HANDLE waitHandles[2] = { hInitDoneEvent, hSoundThread };
	DWORD wr = WaitForMultipleObjects(2, waitHandles, FALSE, SOUND_STOP_TIMEOUT_MS);
	if (wr != WAIT_OBJECT_0) {
		return false;
	}

	EnterCriticalSection(&csAudio);
	bool ok = bAudioAvailable;
	LeaveCriticalSection(&csAudio);
	return ok;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// オーディオスレッドの停止とイベントハンドル解放
//
////////////////////////////////////////////////////////////////////////////////////////////////////
bool Mn1271::StopAudioThread()
{
	if (hStopEvent != NULL) {
		SetEvent(hStopEvent);
	}

	bool threadStopped = true;
	if (hSoundThread != NULL) {
		DWORD waitRes = WaitForSingleObject(hSoundThread, SOUND_STOP_TIMEOUT_MS);
		if (waitRes != WAIT_OBJECT_0) {
			threadStopped = false;
		}
		CloseHandle(hSoundThread);
		hSoundThread = NULL;
	}

	if (!threadStopped) {
		// タイムアウト時はスレッドが使用中の可能性が高いため、イベントハンドルを閉じてUAFを起こさない
		return false;
	}

	if (hStopEvent != NULL) {
		CloseHandle(hStopEvent);
		hStopEvent = NULL;
	}
	if (hControlEvent != NULL) {
		CloseHandle(hControlEvent);
		hControlEvent = NULL;
	}
	if (hAudioEvent != NULL) {
		CloseHandle(hAudioEvent);
		hAudioEvent = NULL;
	}
	if (hInitDoneEvent != NULL) {
		CloseHandle(hInitDoneEvent);
		hInitDoneEvent = NULL;
	}
	return true;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// WASAPI とオーディオスレッドの安全な終了処理
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::ShutdownAudio()
{
	bool threadStopped = StopAudioThread();

	g_bSoundOn = false;
	bAudioAvailable = false;
	bDesiredPlaying = false;

	if (!threadStopped) {
		// タイムアウト時はスレッドが使用中の可能性が高いため、リソースを解放してUAFを起こさない
		return;
	}

	if (bCsInitialized) {
		DeleteCriticalSection(&csAudio);
		DeleteCriticalSection(&csRing);
		bCsInitialized = false;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// WASAPI 共有モードデバイスの初期化（オーディオスレッド専用）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
bool Mn1271::InitWasapiDevice()
{
	IMMDeviceEnumerator* pEnumerator = nullptr;
	HRESULT hr = CoCreateInstance(__uuidof(MMDeviceEnumerator), NULL, CLSCTX_ALL, IID_PPV_ARGS(&pEnumerator));
	if (FAILED(hr) || pEnumerator == nullptr) {
		SafeRelease(&pEnumerator);
		return false;
	}

	IMMDevice* pDevice = nullptr;
	hr = pEnumerator->GetDefaultAudioEndpoint(eRender, eConsole, &pDevice);
	SafeRelease(&pEnumerator);
	if (FAILED(hr) || pDevice == nullptr) {
		SafeRelease(&pDevice);
		return false;
	}

	hr = pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, reinterpret_cast<void**>(&pAudioClient));
	if (FAILED(hr) || pAudioClient == nullptr) {
		SafeRelease(&pDevice);
		ReleaseWasapiDevice();
		return false;
	}

	WAVEFORMATEX* pMixFmt = nullptr;
	hr = pAudioClient->GetMixFormat(&pMixFmt);
	if (FAILED(hr) || pMixFmt == nullptr) {
		if (pMixFmt != nullptr)
			CoTaskMemFree(pMixFmt);
		SafeRelease(&pDevice);
		ReleaseWasapiDevice();
		return false;
	}

	WasapiSampleFormat fmt = DetectSampleFormat(pMixFmt);
	if (fmt == WasapiSampleFormat::Unknown) {
		CoTaskMemFree(pMixFmt);
		SafeRelease(&pDevice);
		ReleaseWasapiDevice();
		return false;
	}

	REFERENCE_TIME defaultPeriod = 0;
	REFERENCE_TIME minPeriod = 0;
	if (FAILED(pAudioClient->GetDevicePeriod(&defaultPeriod, &minPeriod))) {
		defaultPeriod = 0;
	}

	struct InitAttempt {
		DWORD streamFlags;
		REFERENCE_TIME bufferDuration;
		bool eventDriven;
	};
	REFERENCE_TIME fallbackDuration = (defaultPeriod > 0) ? (defaultPeriod * 2) : 200000;
	const InitAttempt attempts[3] = {
		{ AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 0, true },
		{ AUDCLNT_STREAMFLAGS_EVENTCALLBACK, fallbackDuration, true },
		{ 0, fallbackDuration, false }
	};

	bool initialized = false;
	for (int i = 0; i < 3; ++i) {
		if (pAudioClient == nullptr) {
			hr = pDevice->Activate(__uuidof(IAudioClient), CLSCTX_ALL, NULL, reinterpret_cast<void**>(&pAudioClient));
			if (FAILED(hr) || pAudioClient == nullptr) {
				pAudioClient = nullptr;
				break;
			}
		}

		hr = pAudioClient->Initialize(
			AUDCLNT_SHAREMODE_SHARED,
			attempts[i].streamFlags,
			attempts[i].bufferDuration,
			0,
			pMixFmt,
			NULL);
		if (SUCCEEDED(hr)) {
			if (attempts[i].eventDriven) {
				hr = pAudioClient->SetEventHandle(hAudioEvent);
				if (SUCCEEDED(hr)) {
					bEventDriven = true;
					initialized = true;
					break;
				}
			}
			else {
				bEventDriven = false;
				initialized = true;
				break;
			}
		}

		SafeRelease(&pAudioClient);
	}

	SafeRelease(&pDevice);

	if (!initialized || pAudioClient == nullptr) {
		CoTaskMemFree(pMixFmt);
		ReleaseWasapiDevice();
		return false;
	}

	hr = pAudioClient->GetBufferSize(&wasapiBufferFrames);
	if (FAILED(hr) || wasapiBufferFrames == 0) {
		CoTaskMemFree(pMixFmt);
		ReleaseWasapiDevice();
		return false;
	}

	hr = pAudioClient->GetService(IID_PPV_ARGS(&pRenderClient));
	if (FAILED(hr) || pRenderClient == nullptr) {
		CoTaskMemFree(pMixFmt);
		ReleaseWasapiDevice();
		return false;
	}

	unsigned int sampleRate = pMixFmt->nSamplesPerSec;
	wasapiChannels = pMixFmt->nChannels;
	wasapiBlockAlign = pMixFmt->nBlockAlign;
	wasapiFormat = fmt;
	CoTaskMemFree(pMixFmt);
	pMixFmt = nullptr;

	DWORD periodMs = (defaultPeriod > 0) ? (DWORD)(defaultPeriod / 10000) : 10;
	pollIntervalMs = (periodMs >= 4) ? (periodMs / 2) : 2;
	if (pollIntervalMs > 10) {
		pollIntervalMs = 10;
	}

	ApplySamplingFrequency(sampleRate);

#ifdef _DEBUG
	char dbgMsg[256] = {};
	snprintf(
		dbgMsg,
		sizeof(dbgMsg),
		"[Mn1271] WASAPI initialized: mode=%s rate=%u ch=%u fmt=%s bufferFrames=%u periodMs=%lu\n",
		bEventDriven ? "event" : "poll",
		sampleRate,
		wasapiChannels,
		SampleFormatName(wasapiFormat),
		wasapiBufferFrames,
		(unsigned long)periodMs);
	OutputDebugStringA(dbgMsg);
#endif

	return true;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// WASAPI デバイスリソース解放（オーディオスレッド専用）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::ReleaseWasapiDevice()
{
	SafeRelease(&pRenderClient);
	SafeRelease(&pAudioClient);
	wasapiBufferFrames = 0;
	wasapiChannels = 0;
	wasapiBlockAlign = 0;
	wasapiFormat = WasapiSampleFormat::Unknown;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// WASAPI ストリーム開始（無音プライミング＋Start）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
bool Mn1271::StartWasapiStream()
{
	if (pAudioClient == nullptr || pRenderClient == nullptr || wasapiBufferFrames == 0)
		return false;

	if (bEventDriven && hAudioEvent != NULL) {
		ResetEvent(hAudioEvent);
	}

	HRESULT hr = pAudioClient->Reset();
	if (FAILED(hr))
		return false;

	BYTE* pData = nullptr;
	hr = pRenderClient->GetBuffer(wasapiBufferFrames, &pData);
	if (SUCCEEDED(hr)) {
		hr = pRenderClient->ReleaseBuffer(wasapiBufferFrames, AUDCLNT_BUFFERFLAGS_SILENT);
	}
	if (FAILED(hr))
		return false;

	hr = pAudioClient->Start();
	return SUCCEEDED(hr);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// WASAPI ストリーム停止
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::StopWasapiStream()
{
	if (pAudioClient != nullptr) {
		pAudioClient->Stop();
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 連続エラー発生時の無音フォールバック
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::HandleAudioError()
{
	if (++consecutiveErrors >= MAX_CONSECUTIVE_AUDIO_ERRORS) {
		EnterCriticalSection(&csAudio);
		bAudioAvailable = false;
		bDesiredPlaying = false;
		LeaveCriticalSection(&csAudio);
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サンプルレートに応じたリングバッファ容量の算出
//
////////////////////////////////////////////////////////////////////////////////////////////////////
unsigned int Mn1271::CalcRingCapacity(unsigned int sampleRate)
{
	unsigned int cap = MIN_RING_BUF_SAMPLES;
	unsigned int minCap = sampleRate / 2;
	while (cap < minCap && cap < MAX_RING_BUF_SAMPLES) {
		cap *= 2;
	}
	return cap;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サンプルレート適用とリングバッファ再構成
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::ApplySamplingFrequency(unsigned int newRate)
{
	if (newRate < 8000 || newRate > 384000) {
		newRate = SAMPLING_FREQUENCY;
	}

	unsigned int newCap = CalcRingCapacity(newRate);

	if (bCsInitialized) EnterCriticalSection(&csRing);
	samplingFrequency = newRate;
	baseBufferFrames = (unsigned int)(((uint64_t)newRate * currentBufferMs) / 1000);
	ringCapacity = newCap;
	ringMask = newCap - 1;
	ringBuf.assign((size_t)ringCapacity * 2, 0.0f);
	adaptiveExtraFrames = 0;
	stableFrames = 0;
	unsigned int prefill = GetTargetBufferedLocked();
	if (prefill >= ringCapacity)
		prefill = ringCapacity - 1;
	ringReadPos = 0;
	ringWritePos = prefill;
	ringCount = prefill;
	lastSampleL = 0.0f;
	lastSampleR = 0.0f;
	if (bCsInitialized) LeaveCriticalSection(&csRing);

	activeSampleRate.store((int)newRate, std::memory_order_relaxed);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 1 サンプルあたり CPU クロック数の更新
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::UpdateClocksPerSample(int sampleRate)
{
	if (sampleRate <= 0) {
		sampleRate = SAMPLING_FREQUENCY;
	}
	tickCpuScale = g_cpuScale;
	tickSampleRate = sampleRate;
	baseClocksPerSample = ((double)CLOCK * g_cpuScale * 0.01) / (double)sampleRate;
	if (baseClocksPerSample <= 0.0) {
		baseClocksPerSample = (double)CLOCK / (double)sampleRate;
	}
	clocksPerSample = baseClocksPerSample;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 正規化 float ステレオ PCM をデバイス出力フォーマットへ変換
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::ConvertSamplesToOutput(const float* src, uint8_t* dst, unsigned int frames) const
{
	if (src == nullptr || dst == nullptr || frames == 0 || wasapiChannels == 0)
		return;

	switch (wasapiFormat) {
	case WasapiSampleFormat::Float32:
	{
		if (wasapiChannels == 2) {
			memcpy(dst, src, (size_t)frames * sizeof(float) * 2);
		}
		else if (wasapiChannels == 1) {
			float* out = reinterpret_cast<float*>(dst);
			for (unsigned int i = 0; i < frames; ++i) {
				*out++ = (src[i * 2] + src[i * 2 + 1]) * 0.5f;
			}
		}
		else {
			float* out = reinterpret_cast<float*>(dst);
			for (unsigned int i = 0; i < frames; ++i) {
				out[0] = src[i * 2];
				out[1] = src[i * 2 + 1];
				for (unsigned int c = 2; c < wasapiChannels; ++c) {
					out[c] = 0.0f;
				}
				out += wasapiChannels;
			}
		}
		break;
	}
	case WasapiSampleFormat::Int16:
	{
		int16_t* out = reinterpret_cast<int16_t*>(dst);
		if (wasapiChannels == 1) {
			for (unsigned int i = 0; i < frames; ++i) {
				*out++ = FloatToInt16((src[i * 2] + src[i * 2 + 1]) * 0.5f);
			}
		}
		else {
			for (unsigned int i = 0; i < frames; ++i) {
				out[0] = FloatToInt16(src[i * 2]);
				out[1] = FloatToInt16(src[i * 2 + 1]);
				for (unsigned int c = 2; c < wasapiChannels; ++c) {
					out[c] = 0;
				}
				out += wasapiChannels;
			}
		}
		break;
	}
	case WasapiSampleFormat::Int24:
	{
		uint8_t* out = dst;
		if (wasapiChannels == 1) {
			for (unsigned int i = 0; i < frames; ++i) {
				uint32_t v = FloatToInt24Bits((src[i * 2] + src[i * 2 + 1]) * 0.5f);
				out[0] = (uint8_t)(v & 0xffu);
				out[1] = (uint8_t)((v >> 8) & 0xffu);
				out[2] = (uint8_t)((v >> 16) & 0xffu);
				out += 3;
			}
		}
		else {
			for (unsigned int i = 0; i < frames; ++i) {
				uint32_t vl = FloatToInt24Bits(src[i * 2]);
				out[0] = (uint8_t)(vl & 0xffu);
				out[1] = (uint8_t)((vl >> 8) & 0xffu);
				out[2] = (uint8_t)((vl >> 16) & 0xffu);
				uint32_t vr = FloatToInt24Bits(src[i * 2 + 1]);
				out[3] = (uint8_t)(vr & 0xffu);
				out[4] = (uint8_t)((vr >> 8) & 0xffu);
				out[5] = (uint8_t)((vr >> 16) & 0xffu);
				if (wasapiChannels > 2) {
					memset(out + 6, 0, (size_t)(wasapiChannels - 2) * 3);
				}
				out += wasapiBlockAlign;
			}
		}
		break;
	}
	case WasapiSampleFormat::Int32:
	{
		int32_t* out = reinterpret_cast<int32_t*>(dst);
		if (wasapiChannels == 1) {
			for (unsigned int i = 0; i < frames; ++i) {
				*out++ = FloatToInt32((src[i * 2] + src[i * 2 + 1]) * 0.5f);
			}
		}
		else {
			for (unsigned int i = 0; i < frames; ++i) {
				out[0] = FloatToInt32(src[i * 2]);
				out[1] = FloatToInt32(src[i * 2 + 1]);
				for (unsigned int c = 2; c < wasapiChannels; ++c) {
					out[c] = 0;
				}
				out += wasapiChannels;
			}
		}
		break;
	}
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// WASAPI バッファへのオーディオデータ書き込み
//
////////////////////////////////////////////////////////////////////////////////////////////////////
HRESULT Mn1271::RenderAudioOutput()
{
	if (pAudioClient == nullptr || pRenderClient == nullptr || wasapiBufferFrames == 0)
		return E_FAIL;

	UINT32 padding = 0;
	HRESULT hr = pAudioClient->GetCurrentPadding(&padding);
	if (FAILED(hr))
		return hr;

	if (padding >= wasapiBufferFrames)
		return S_OK;

	UINT32 framesAvailable = wasapiBufferFrames - padding;
	BYTE* pData = nullptr;
	hr = pRenderClient->GetBuffer(framesAvailable, &pData);
	if (FAILED(hr))
		return hr;

	if (pData == nullptr) {
		pRenderClient->ReleaseBuffer(0, 0);
		return E_FAIL;
	}

	if (IsBackgroundMuted()) {
		EnterCriticalSection(&csRing);
		unsigned int avail = (ringCapacity == 0) ? 0 : ((ringCount < framesAvailable) ? ringCount : (unsigned int)framesAvailable);
		if (avail > 0) {
			ringReadPos = (ringReadPos + avail) & ringMask;
			ringCount -= avail;
		}
		lastSampleL = 0.0f;
		lastSampleR = 0.0f;
		LeaveCriticalSection(&csRing);
		return pRenderClient->ReleaseBuffer(framesAvailable, AUDCLNT_BUFFERFLAGS_SILENT);
	}

	// リングバッファから直接 WASAPI バッファへ書き込み（アンダーラン時は減衰）
	EnterCriticalSection(&csRing);
	unsigned int avail = (ringCapacity == 0) ? 0 : ((ringCount < framesAvailable) ? ringCount : (unsigned int)framesAvailable);
	if (avail > 0) {
		unsigned int firstFrames = ringCapacity - ringReadPos;
		if (firstFrames > avail)
			firstFrames = avail;
		ConvertSamplesToOutput(&ringBuf[ringReadPos * 2], pData, firstFrames);

		unsigned int secondFrames = avail - firstFrames;
		if (secondFrames > 0) {
			ConvertSamplesToOutput(ringBuf.data(), pData + (size_t)firstFrames * wasapiBlockAlign, secondFrames);
		}

		unsigned int lastPos = (ringReadPos + avail - 1) & ringMask;
		lastSampleL = ringBuf[lastPos * 2];
		lastSampleR = ringBuf[lastPos * 2 + 1];
		ringReadPos = (ringReadPos + avail) & ringMask;
		ringCount -= avail;
	}

	if (avail < framesAvailable) {
		unsigned int remaining = framesAvailable - avail;
		uint8_t* dst = pData + (size_t)avail * wasapiBlockAlign;
		const float decayFactor = 31.0f / 32.0f;
		const float silenceThreshold = 16.0f / 32768.0f;
		float sl = lastSampleL;
		float sr = lastSampleR;
		for (unsigned int i = 0; i < remaining; ++i) {
			if (sl == 0.0f && sr == 0.0f) {
				memset(dst, 0, (size_t)(remaining - i) * wasapiBlockAlign);
				break;
			}
			sl *= decayFactor;
			if (sl > -silenceThreshold && sl < silenceThreshold) sl = 0.0f;
			sr *= decayFactor;
			if (sr > -silenceThreshold && sr < silenceThreshold) sr = 0.0f;
			float frame[2] = { sl, sr };
			ConvertSamplesToOutput(frame, dst, 1);
			dst += wasapiBlockAlign;
		}
		lastSampleL = sl;
		lastSampleR = sr;
	}

	// 低スペック環境でのアンダーランに応じて目標バッファ量を動的に拡大・復元
	unsigned int maxExtra = (unsigned int)(((uint64_t)samplingFrequency * 120) / 1000);
	if (avail < framesAvailable) {
		stableFrames = 0;
		unsigned int step = (unsigned int)(((uint64_t)samplingFrequency * 10) / 1000);
		adaptiveExtraFrames += step;
		if (adaptiveExtraFrames > maxExtra)
			adaptiveExtraFrames = maxExtra;
	}
	else {
		stableFrames += framesAvailable;
		if (stableFrames >= samplingFrequency * 2) {
			stableFrames = 0;
			if (adaptiveExtraFrames > 0) {
				unsigned int decay = (unsigned int)(((uint64_t)samplingFrequency * 5) / 1000);
				adaptiveExtraFrames = (adaptiveExtraFrames > decay) ? (adaptiveExtraFrames - decay) : 0;
			}
		}
	}
	LeaveCriticalSection(&csRing);

	return pRenderClient->ReleaseBuffer(framesAvailable, 0);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サウンドオーディオスレッド本体（イベント駆動／ポーリングフォールバック）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
unsigned __stdcall Mn1271::SoundThreadProc(void* p)
{
	Mn1271* self = reinterpret_cast<Mn1271*>(p);
	if (self == nullptr)
		return 0;

	HRESULT hrCom = CoInitializeEx(NULL, COINIT_MULTITHREADED);
	if (FAILED(hrCom)) {
		EnterCriticalSection(&self->csAudio);
		self->bAudioAvailable = false;
		LeaveCriticalSection(&self->csAudio);
		if (self->hInitDoneEvent != NULL)
			SetEvent(self->hInitDoneEvent);
		return 0;
	}

	DWORD mmcssTaskIndex = 0;
	HANDLE hMmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &mmcssTaskIndex);
	if (hMmcss == NULL) {
		SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
	}

	bool devOk = self->InitWasapiDevice();
	if (devOk && WaitForSingleObject(self->hStopEvent, 0) == WAIT_OBJECT_0) {
		devOk = false;
		self->ReleaseWasapiDevice();
	}
	EnterCriticalSection(&self->csAudio);
	self->bAudioAvailable = devOk;
	LeaveCriticalSection(&self->csAudio);
	if (self->hInitDoneEvent != NULL) {
		SetEvent(self->hInitDoneEvent);
	}

	if (!devOk) {
		if (hMmcss != NULL)
			AvRevertMmThreadCharacteristics(hMmcss);
		CoUninitialize();
		return 0;
	}

	bool bStreamRunning = false;
	bool bNeedReinit = false;
	uint32_t lastStartGen = 0;

	for (;;) {
		EnterCriticalSection(&self->csAudio);
		bool available = self->bAudioAvailable;
		bool desired = self->bDesiredPlaying;
		uint32_t startGen = self->soundStartGen;
		LeaveCriticalSection(&self->csAudio);

		if (!available)
			break;

		if (bNeedReinit) {
			if (bStreamRunning) {
				self->StopWasapiStream();
				bStreamRunning = false;
			}
			self->ReleaseWasapiDevice();

			DWORD wr = WaitForSingleObject(self->hStopEvent, SOUND_REINIT_WAIT_MS);
			if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED)
				break;

			if (self->InitWasapiDevice()) {
				bNeedReinit = false;
			}
			else {
				self->HandleAudioError();
			}
			continue;
		}

		if (!desired) {
			if (bStreamRunning) {
				self->StopWasapiStream();
				bStreamRunning = false;
			}
		}
		else {
			if (bStreamRunning && startGen != lastStartGen) {
				self->StopWasapiStream();
				bStreamRunning = false;
			}
			if (!bStreamRunning) {
				if (self->StartWasapiStream()) {
					bStreamRunning = true;
					lastStartGen = startGen;
					self->consecutiveErrors = 0;
				}
				else {
					bNeedReinit = true;
					self->HandleAudioError();
					continue;
				}
			}
		}

		if (!bStreamRunning) {
			HANDLE waitHandles[2] = { self->hStopEvent, self->hControlEvent };
			DWORD wr = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
			if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED)
				break;
			continue;
		}

		DWORD wr = WAIT_FAILED;
		if (self->bEventDriven) {
			HANDLE waitHandles[3] = { self->hStopEvent, self->hControlEvent, self->hAudioEvent };
			wr = WaitForMultipleObjects(3, waitHandles, FALSE, SOUND_EVENT_TIMEOUT_MS);
		}
		else {
			HANDLE waitHandles[2] = { self->hStopEvent, self->hControlEvent };
			wr = WaitForMultipleObjects(2, waitHandles, FALSE, self->pollIntervalMs);
		}

		if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED)
			break;
		if (wr == WAIT_OBJECT_0 + 1)
			continue;

		HRESULT hr = self->RenderAudioOutput();
		if (FAILED(hr)) {
			if (hr == AUDCLNT_E_DEVICE_INVALIDATED ||
				hr == AUDCLNT_E_SERVICE_NOT_RUNNING ||
				hr == AUDCLNT_E_ENDPOINT_CREATE_FAILED) {
				bNeedReinit = true;
			}
			self->HandleAudioError();
		}
		else {
			self->consecutiveErrors = 0;
		}
	}

	if (bStreamRunning) {
		self->StopWasapiStream();
	}
	self->ReleaseWasapiDevice();
	if (hMmcss != NULL) {
		AvRevertMmThreadCharacteristics(hMmcss);
	}
	CoUninitialize();
	return 0;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 目標リングバッファ残量の算出（csRing ロック保持状態で呼ぶ）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
unsigned int Mn1271::GetTargetBufferedLocked() const
{
	unsigned int rate = (samplingFrequency > 0) ? samplingFrequency : (unsigned int)SAMPLING_FREQUENCY;
	unsigned int frameSamples = (g_refRate > 0) ? (rate / (unsigned int)g_refRate) : (rate / 60);
	unsigned int baseTarget = (baseBufferFrames > frameSamples) ? baseBufferFrames : frameSamples;
	unsigned int target = baseTarget + adaptiveExtraFrames;
	unsigned int maxTarget = (ringCapacity > 0) ? (ringCapacity / 2) : (MIN_RING_BUF_SAMPLES / 2);
	if (target > maxTarget)
		target = maxTarget;
	return target;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サウンドバッファのリセット
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::ResetSoundBuffers()
{
	unsigned int targetBuffered = 0;
	if (bCsInitialized) EnterCriticalSection(&csRing);
	targetBuffered = GetTargetBufferedLocked();
	if (ringCapacity == 0) {
		ringReadPos = 0;
		ringWritePos = 0;
		ringCount = 0;
	}
	else {
		unsigned int prefill = targetBuffered;
		if (prefill >= ringCapacity)
			prefill = ringCapacity - 1;

		std::fill(ringBuf.begin(), ringBuf.end(), 0.0f);
		ringReadPos = 0;
		ringWritePos = prefill;
		ringCount = prefill;
	}
	lastSampleL = 0.0f;
	lastSampleR = 0.0f;
	for (int i = 0; i < 3; ++i) {
		sampleAccum[i] = 0;
	}
	if (bCsInitialized) LeaveCriticalSection(&csRing);

	batchCount = 0;
	sampleClockCount = 0;
	sampleClockAccum = 0.0;
	smoothedRingCount = (double)targetBuffered;
	bDrcInitialized = false;
	if (baseClocksPerSample > 0.0)
		clocksPerSample = baseClocksPerSample;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// バッチバッファをスレッド間リングバッファへ転送
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::FlushSoundBuffer(bool bEndOfFrame)
{
	if (!bCsInitialized) {
		batchCount = 0;
		return;
	}

	unsigned int count = batchCount;
	if (count == 0 && !bEndOfFrame)
		return;

	EnterCriticalSection(&csRing);
	if (ringCapacity == 0) {
		LeaveCriticalSection(&csRing);
		batchCount = 0;
		return;
	}
	unsigned int targetBuffered = GetTargetBufferedLocked();
	unsigned int maxBuffered = targetBuffered * 2 + (targetBuffered / 2);
	if (maxBuffered > ringCapacity)
		maxBuffered = ringCapacity;

	for (unsigned int i = 0; i < count; ++i) {
		if (ringCount >= maxBuffered) {
			ringReadPos = (ringReadPos + 1) & ringMask;
			--ringCount;
		}
		ringBuf[ringWritePos * 2] = batchBuf[i * 2];
		ringBuf[ringWritePos * 2 + 1] = batchBuf[i * 2 + 1];
		ringWritePos = (ringWritePos + 1) & ringMask;
		++ringCount;
	}
	unsigned int curRingCount = ringCount;
	LeaveCriticalSection(&csRing);
	batchCount = 0;

	if (bEndOfFrame && baseClocksPerSample > 0.0 && targetBuffered > 0) {
		double avgRingCount = (double)curRingCount;
		if (!bDrcInitialized) {
			smoothedRingCount = avgRingCount;
			bDrcInitialized = true;
		}
		else {
			smoothedRingCount = smoothedRingCount * 0.95 + avgRingCount * 0.05;
		}
		double err = (smoothedRingCount - (double)targetBuffered) / (double)targetBuffered;
		if (err > 1.0) err = 1.0;
		if (err < -1.0) err = -1.0;
		clocksPerSample = baseClocksPerSample * (1.0 + err * 0.02);
	}
}


bool Mn1271::GetRemoteStatus()
{
	return bRemoteOn;
}

bool Mn1271::GetReadStatus()
{
	bool bTmp = bRead;
	bRead = false;
	return bTmp;
}

bool Mn1271::GetWriteStatus()
{
	bool bTmp = bWrite;
	bWrite = false;
	return bTmp;
}
