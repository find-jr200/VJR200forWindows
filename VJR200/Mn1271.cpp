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
#include <mmsystem.h>
#include <process.h>
#include <iostream>
#include <fstream>
#include <math.h>
#include "VJR200.h"
#include "Mn1271.h"
#include "JRSystem.h"
#include "CjrFormat.h"
#include "AnalyzeWave.h"

#pragma comment(lib,"winmm.lib")
#pragma comment( lib, "dsound.lib" )
#pragma comment( lib, "dxguid.lib" )

extern JRSystem sys;

using namespace std;

namespace {
	const int PRESCALE_SHIFT[4] = { 0, 3, 6, 8 };

	inline int CalcInitialTimerCycle(unsigned int setVal, int shift)
	{
		return (int)((setVal + 1) << shift);
	}

	inline int CalcReloadTimerCycle(unsigned int setVal, unsigned int fullScale, int shift)
	{
		unsigned int ticks = (setVal == 0) ? fullScale : (setVal + 1);
		return (int)(ticks << shift);
	}

	inline DWORD RingDistance(DWORD from, DWORD to, DWORD size)
	{
		return (to >= from) ? (to - from) : (size - from + to);
	}

	inline int16_t ClampSample(int32_t v)
	{
		if (v > 32767) return 32767;
		if (v < -32768) return -32768;
		return (int16_t)v;
	}

	inline unsigned int SanitizeSoundBufferMs(int ms)
	{
		if (ms <= 0) return 40;
		if (ms < 20) return 20;
		if (ms > 100) return 100;
		return (unsigned int)ms;
	}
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
	unsigned int bufferMs = SanitizeSoundBufferMs(g_soundBufferMs);
	baseBufferFrames = (unsigned int)((SAMPLING_FREQUENCY * bufferMs) / 1000);

	dsBufferFrames = (unsigned int)(SAMPLING_FREQUENCY * 350 / 1000);
	dsBufferBytes = dsBufferFrames * 4;
	mixBuf.assign(dsBufferFrames * 2, 0);

	InitializeCriticalSection(&csRing);
	InitializeCriticalSection(&csDS);
	bCsInitialized = true;

	if (g_cpuScale <= 0) {
		g_cpuScale = 100;
	}
	tickCpuScale = g_cpuScale;
	baseClocksPerSample = ((double)CLOCK * g_cpuScale * 0.01) / (double)SAMPLING_FREQUENCY;
	if (baseClocksPerSample <= 0.0) {
		baseClocksPerSample = (double)CLOCK / (double)SAMPLING_FREQUENCY;
	}
	clocksPerSample = baseClocksPerSample;

	SetVolume(g_soundVolume);
	SetPan(2, g_stereo1);
	SetPan(0, g_stereo2);
	SetPan(1, g_stereo3);
	UpdateSoundAudible();
	ResetSoundBuffers();

	// DirectSound とポーリングスレッド初期化（失敗時は無音フォールバックで続行）
	if (!InitDirectSound()) {
		bAudioAvailable = false;
		bAudioFaulted = true;
	}

	return true;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// DirectSound のボリューム設定（ソフトウェアミキシング用ゲイン）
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
// DirectSound のパン設定（ソフトウェアミキシング用 L/R ゲイン）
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
	unsigned int newBaseFrames = (unsigned int)((SAMPLING_FREQUENCY * sanitized) / 1000);

	if (bCsInitialized) EnterCriticalSection(&csRing);
	baseBufferFrames = newBaseFrames;
	adaptiveExtraFrames = 0;
	stablePollCount = 0;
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
	if (tickCpuScale != g_cpuScale) {
		tickCpuScale = g_cpuScale;
		baseClocksPerSample = ((double)CLOCK * g_cpuScale * 0.01) / (double)SAMPLING_FREQUENCY;
		if (baseClocksPerSample <= 0.0) baseClocksPerSample = (double)CLOCK / (double)SAMPLING_FREQUENCY;
		clocksPerSample = baseClocksPerSample;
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

	// 44.1kHz ダウンサンプリング（ボックスフィルタ平均化＋ステレオミキシング）
	++sampleClockCount;
	sampleClockAccum += 1.0;
	if (sampleClockAccum >= clocksPerSample) {
		sampleClockAccum -= clocksPerSample;
		float mixL = 0.0f;
		float mixR = 0.0f;
		for (int i = 0; i < 3; ++i) {
			int32_t chSample = (sampleAccum[i] * SOUND_AMPLITUDE) / sampleClockCount;
			sampleAccum[i] = 0;
			mixL += (float)chSample * chGainL[i];
			mixR += (float)chSample * chGainR[i];
		}
		sampleClockCount = 0;
		batchBuf[batchCount * 2] = ClampSample((int32_t)(mixL * masterGain));
		batchBuf[batchCount * 2 + 1] = ClampSample((int32_t)(mixR * masterGain));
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
// DirectSoundのPLAY実行（エミュレータ実行中は常にPLAY）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SoundOn()
{
	g_bSoundOn = true;
	if (!bCsInitialized || !bAudioAvailable || bAudioFaulted || pSecondary == nullptr) {
		ResetSoundBuffers();
		return;
	}

	EnterCriticalSection(&csDS);
	ResetSoundBuffers();
	ClearDirectSoundBufferLocked();
	dsWriteCursor = 0;

	HRESULT hr = pSecondary->SetCurrentPosition(0);
	if (SUCCEEDED(hr)) {
		hr = pSecondary->Play(0, 0, DSBPLAY_LOOPING);
	}
	if (hr == DSERR_BUFFERLOST) {
		if (SUCCEEDED(pSecondary->Restore())) {
			ClearDirectSoundBufferLocked();
			pSecondary->SetCurrentPosition(0);
			hr = pSecondary->Play(0, 0, DSBPLAY_LOOPING);
		}
	}
	bSoundPlaying = SUCCEEDED(hr);
	if (bSoundPlaying) {
		consecutiveErrors = 0;
	}
	LeaveCriticalSection(&csDS);
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// DirectSoundのSTOP実行
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::SoundOff()
{
	g_bSoundOn = false;
	if (!bCsInitialized)
		return;

	EnterCriticalSection(&csDS);
	bSoundPlaying = false;
	if (pSecondary != nullptr) {
		pSecondary->Stop();
	}
	LeaveCriticalSection(&csDS);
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
// DirectSound と単一ポーリングスレッドの初期化
//
////////////////////////////////////////////////////////////////////////////////////////////////////
bool Mn1271::InitDirectSound()
{
	if (g_hMainWnd == NULL)
		return false;

	HRESULT ret = DirectSoundCreate8(NULL, &pDS, NULL);
	if (FAILED(ret) || pDS == nullptr) {
		return false;
	}

	ret = pDS->SetCooperativeLevel(g_hMainWnd, DSSCL_PRIORITY);
	if (FAILED(ret)) {
		pDS->Release();
		pDS = nullptr;
		return false;
	}

	if (!CreateSoundBuffer() || pSecondary == nullptr) {
		if (pSecondary != nullptr) {
			pSecondary->Release();
			pSecondary = nullptr;
		}
		pDS->Release();
		pDS = nullptr;
		return false;
	}

	ClearDirectSoundBufferLocked();

	hStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
	if (hStopEvent == NULL) {
		pSecondary->Release();
		pSecondary = nullptr;
		pDS->Release();
		pDS = nullptr;
		return false;
	}

	bAudioAvailable = true;
	bAudioFaulted = false;
	InterlockedExchange(&bAudioRunning, 1);
	unsigned int threadId = 0;
	hSoundThread = (HANDLE)_beginthreadex(NULL, 0, &SoundThreadProc, this, 0, &threadId);
	if (hSoundThread == NULL) {
		bAudioAvailable = false;
		InterlockedExchange(&bAudioRunning, 0);
		CloseHandle(hStopEvent);
		hStopEvent = NULL;
		pSecondary->Release();
		pSecondary = nullptr;
		pDS->Release();
		pDS = nullptr;
		return false;
	}

	SetThreadPriority(hSoundThread, THREAD_PRIORITY_ABOVE_NORMAL);
	return true;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// DirectSound とポーリングスレッドの安全な終了処理
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::ShutdownAudio()
{
	InterlockedExchange(&bAudioRunning, 0);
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

	if (hStopEvent != NULL) {
		CloseHandle(hStopEvent);
		hStopEvent = NULL;
	}

	g_bSoundOn = false;
	bSoundPlaying = false;
	bAudioAvailable = false;

	if (!threadStopped) {
		// タイムアウト時はスレッドが使用中の可能性が高いため、リソースを解放してUAFを起こさない
		return;
	}

	if (pSecondary != nullptr) {
		pSecondary->Stop();
		pSecondary->Release();
		pSecondary = nullptr;
	}

	if (pDS != nullptr) {
		pDS->Release();
		pDS = nullptr;
	}

	if (bCsInitialized) {
		DeleteCriticalSection(&csDS);
		DeleteCriticalSection(&csRing);
		bCsInitialized = false;
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// DirectSound ステレオセカンダリバッファ作成
//
////////////////////////////////////////////////////////////////////////////////////////////////////
bool Mn1271::CreateSoundBuffer()
{
	if (pDS == nullptr || dsBufferBytes == 0)
		return false;

	WAVEFORMATEX wf = {};
	wf.cbSize = 0;
	wf.wFormatTag = WAVE_FORMAT_PCM;
	wf.nChannels = 2;
	wf.nSamplesPerSec = SAMPLING_FREQUENCY;
	wf.wBitsPerSample = 16;
	wf.nBlockAlign = (wf.nChannels * wf.wBitsPerSample) / 8;
	wf.nAvgBytesPerSec = wf.nSamplesPerSec * wf.nBlockAlign;

	DSBUFFERDESC dsdesc = {};
	dsdesc.dwSize = sizeof(DSBUFFERDESC);
	dsdesc.dwFlags = DSBCAPS_GETCURRENTPOSITION2 | DSBCAPS_LOCSOFTWARE | (g_bBGPlay ? DSBCAPS_GLOBALFOCUS : 0);
	dsdesc.dwBufferBytes = dsBufferBytes;
	dsdesc.lpwfxFormat = &wf;
	dsdesc.guid3DAlgorithm = DS3DALG_DEFAULT;

	HRESULT ret = pDS->CreateSoundBuffer(&dsdesc, &pSecondary, NULL);
	if (FAILED(ret))
		return false;

	return true;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// DirectSound バッファ無音クリア（csDS ロック保持状態で呼ぶ）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::ClearDirectSoundBufferLocked()
{
	if (pSecondary == nullptr || dsBufferBytes == 0)
		return;

	LPVOID lp1 = nullptr, lp2 = nullptr;
	DWORD s1 = 0, s2 = 0;
	HRESULT hr = pSecondary->Lock(0, dsBufferBytes, &lp1, &s1, &lp2, &s2, DSBLOCK_ENTIREBUFFER);
	if (hr == DSERR_BUFFERLOST) {
		if (SUCCEEDED(pSecondary->Restore())) {
			hr = pSecondary->Lock(0, dsBufferBytes, &lp1, &s1, &lp2, &s2, DSBLOCK_ENTIREBUFFER);
		}
	}
	if (SUCCEEDED(hr)) {
		if (lp1 != nullptr && s1 > 0 && s1 <= dsBufferBytes)
			memset(lp1, 0, s1);
		if (lp2 != nullptr && s2 > 0 && s1 + s2 <= dsBufferBytes)
			memset(lp2, 0, s2);
		pSecondary->Unlock(lp1, s1, lp2, s2);
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 連続エラー発生時の無音フォールバック（csDS ロック保持状態で呼ぶ）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::HandleAudioErrorLocked()
{
	if (++consecutiveErrors >= MAX_CONSECUTIVE_AUDIO_ERRORS) {
		bAudioFaulted = true;
		bSoundPlaying = false;
		if (pSecondary != nullptr) {
			pSecondary->Stop();
		}
	}
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// サウンドポーリングスレッド本体
//
////////////////////////////////////////////////////////////////////////////////////////////////////
unsigned __stdcall Mn1271::SoundThreadProc(void* p)
{
	Mn1271* self = reinterpret_cast<Mn1271*>(p);
	if (self == nullptr)
		return 0;

	HRESULT hrCom = CoInitializeEx(NULL, COINIT_MULTITHREADED);

	while (InterlockedCompareExchange(&self->bAudioRunning, 0, 0) != 0) {
		DWORD waitMs = self->bSoundPlaying ? SOUND_POLL_INTERVAL_MS : 20;
		DWORD wr = WaitForSingleObject(self->hStopEvent, waitMs);
		if (wr == WAIT_OBJECT_0 || wr == WAIT_FAILED) {
			break;
		}
		if (InterlockedCompareExchange(&self->bAudioRunning, 0, 0) == 0) {
			break;
		}
		self->PollSoundOutput();
	}

	if (SUCCEEDED(hrCom)) {
		CoUninitialize();
	}
	return 0;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// DirectSound バッファへの定期ポーリング書き込み
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::PollSoundOutput()
{
	if (!bCsInitialized)
		return;

	EnterCriticalSection(&csDS);
	PollSoundOutputLocked();
	LeaveCriticalSection(&csDS);
}

void Mn1271::PollSoundOutputLocked()
{
	if (!bAudioAvailable || bAudioFaulted || !bSoundPlaying || pSecondary == nullptr || dsBufferBytes == 0)
		return;

	DWORD status = 0;
	HRESULT hr = pSecondary->GetStatus(&status);
	if (FAILED(hr)) {
		HandleAudioErrorLocked();
		return;
	}

	if (status & DSBSTATUS_BUFFERLOST) {
		hr = pSecondary->Restore();
		if (FAILED(hr)) {
			if (!g_bBGPlay && g_hMainWnd != NULL && GetForegroundWindow() != g_hMainWnd)
				return;
			HandleAudioErrorLocked();
			return;
		}
		ClearDirectSoundBufferLocked();
		dsWriteCursor = 0;
		pSecondary->SetCurrentPosition(0);
		hr = pSecondary->Play(0, 0, DSBPLAY_LOOPING);
		if (FAILED(hr)) {
			if (!g_bBGPlay && g_hMainWnd != NULL && GetForegroundWindow() != g_hMainWnd)
				return;
			HandleAudioErrorLocked();
			return;
		}
		consecutiveErrors = 0;
		return;
	}

	if ((status & DSBSTATUS_PLAYING) == 0) {
		if (!g_bBGPlay && g_hMainWnd != NULL && GetForegroundWindow() != g_hMainWnd)
			return;
		hr = pSecondary->Play(0, 0, DSBPLAY_LOOPING);
		if (FAILED(hr)) {
			HandleAudioErrorLocked();
		}
		return;
	}

	DWORD playCursor = 0, writeCursor = 0;
	hr = pSecondary->GetCurrentPosition(&playCursor, &writeCursor);
	if (FAILED(hr) || playCursor >= dsBufferBytes || writeCursor >= dsBufferBytes) {
		HandleAudioErrorLocked();
		return;
	}

	EnterCriticalSection(&csRing);
	unsigned int curBaseFrames = baseBufferFrames;
	unsigned int curExtra = adaptiveExtraFrames;
	LeaveCriticalSection(&csRing);

	DWORD minMarginBytes = (DWORD)((SAMPLING_FREQUENCY * 10 / 1000) * 4);
	DWORD playToWrite = RingDistance(playCursor, writeCursor, dsBufferBytes);
	DWORD desiredLeadBytes = (DWORD)((curBaseFrames + (curExtra / 2)) * 4);
	DWORD minLeadBytes = playToWrite + minMarginBytes;
	DWORD targetLeadBytes = (desiredLeadBytes > minLeadBytes) ? desiredLeadBytes : minLeadBytes;
	DWORD maxLeadBytes = (dsBufferBytes / 2) & ~3u;
	if (targetLeadBytes > maxLeadBytes)
		targetLeadBytes = maxLeadBytes;

	DWORD playToOur = RingDistance(playCursor, dsWriteCursor, dsBufferBytes);
	if (playToOur < playToWrite || playToOur > (dsBufferBytes - playToWrite)) {
		dsWriteCursor = ((writeCursor + 3u) & ~3u);
		if (dsWriteCursor >= dsBufferBytes)
			dsWriteCursor %= dsBufferBytes;
		playToOur = RingDistance(playCursor, dsWriteCursor, dsBufferBytes);
	}

	if (playToOur >= targetLeadBytes) {
		consecutiveErrors = 0;
		return;
	}

	DWORD bytesToWrite = (targetLeadBytes - playToOur) & ~3u;
	DWORD maxSafeBytes = (dsBufferBytes - playToOur) & ~3u;
	if (bytesToWrite > maxSafeBytes)
		bytesToWrite = maxSafeBytes;
	DWORD mixBufBytes = (DWORD)(mixBuf.size() * sizeof(int16_t));
	if (bytesToWrite > mixBufBytes)
		bytesToWrite = mixBufBytes & ~3u;
	if (bytesToWrite == 0) {
		consecutiveErrors = 0;
		return;
	}

	unsigned int framesToWrite = bytesToWrite / 4;
	EnterCriticalSection(&csRing);
	unsigned int avail = (ringCount < framesToWrite) ? ringCount : framesToWrite;
	for (unsigned int i = 0; i < avail; ++i) {
		int16_t l = ringBuf[ringReadPos * 2];
		int16_t r = ringBuf[ringReadPos * 2 + 1];
		ringReadPos = (ringReadPos + 1) & (RING_BUF_SAMPLES - 1);
		--ringCount;
		mixBuf[i * 2] = l;
		mixBuf[i * 2 + 1] = r;
		lastSampleL = l;
		lastSampleR = r;
	}

	int16_t sl = lastSampleL;
	int16_t sr = lastSampleR;
	for (unsigned int i = avail; i < framesToWrite; ++i) {
		sl = (int16_t)((sl * 31) / 32);
		if (sl > -16 && sl < 16) sl = 0;
		sr = (int16_t)((sr * 31) / 32);
		if (sr > -16 && sr < 16) sr = 0;
		mixBuf[i * 2] = sl;
		mixBuf[i * 2 + 1] = sr;
	}
	lastSampleL = sl;
	lastSampleR = sr;

	// 低スペック環境でのアンダーランに応じて目標バッファ量を動的に拡大・復元
	unsigned int maxExtra = (unsigned int)(SAMPLING_FREQUENCY * 120 / 1000);
	if (avail < framesToWrite) {
		stablePollCount = 0;
		unsigned int step = (unsigned int)(SAMPLING_FREQUENCY * 10 / 1000);
		adaptiveExtraFrames += step;
		if (adaptiveExtraFrames > maxExtra)
			adaptiveExtraFrames = maxExtra;
	}
	else {
		if (++stablePollCount >= 250) {
			stablePollCount = 0;
			if (adaptiveExtraFrames > 0) {
				unsigned int decay = (unsigned int)(SAMPLING_FREQUENCY * 5 / 1000);
				adaptiveExtraFrames = (adaptiveExtraFrames > decay) ? (adaptiveExtraFrames - decay) : 0;
			}
		}
	}
	LeaveCriticalSection(&csRing);

	LPVOID lp1 = nullptr, lp2 = nullptr;
	DWORD s1 = 0, s2 = 0;
	hr = pSecondary->Lock(dsWriteCursor, bytesToWrite, &lp1, &s1, &lp2, &s2, 0);
	if (hr == DSERR_BUFFERLOST) {
		if (SUCCEEDED(pSecondary->Restore())) {
			hr = pSecondary->Lock(dsWriteCursor, bytesToWrite, &lp1, &s1, &lp2, &s2, 0);
		}
	}
	if (FAILED(hr)) {
		HandleAudioErrorLocked();
		return;
	}

	if ((s1 > 0 && lp1 == nullptr) || (s2 > 0 && lp2 == nullptr) || (s1 + s2 > bytesToWrite)) {
		pSecondary->Unlock(lp1, 0, lp2, 0);
		HandleAudioErrorLocked();
		return;
	}

	const uint8_t* src = reinterpret_cast<const uint8_t*>(mixBuf.data());
	if (s1 > 0) memcpy(lp1, src, s1);
	if (s2 > 0) memcpy(lp2, src + s1, s2);
	pSecondary->Unlock(lp1, s1, lp2, s2);

	dsWriteCursor = (dsWriteCursor + s1 + s2) % dsBufferBytes;
	consecutiveErrors = 0;
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 目標リングバッファ残量の算出（csRing ロック保持状態で呼ぶ）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
unsigned int Mn1271::GetTargetBufferedLocked() const
{
	unsigned int frameSamples = (g_refRate > 0) ? (SAMPLING_FREQUENCY / (unsigned int)g_refRate) : 735;
	unsigned int baseTarget = (baseBufferFrames > frameSamples) ? baseBufferFrames : frameSamples;
	unsigned int target = baseTarget + adaptiveExtraFrames;
	if (target > RING_BUF_SAMPLES / 2)
		target = RING_BUF_SAMPLES / 2;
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
	unsigned int prefill = targetBuffered + (baseBufferFrames / 2);
	if (prefill >= RING_BUF_SAMPLES)
		prefill = RING_BUF_SAMPLES - 1;

	memset(ringBuf, 0, sizeof(ringBuf));
	ringReadPos = 0;
	ringWritePos = prefill;
	ringCount = prefill;
	lastSampleL = 0;
	lastSampleR = 0;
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
	unsigned int targetBuffered = GetTargetBufferedLocked();
	unsigned int maxBuffered = targetBuffered * 2 + (targetBuffered / 2);
	if (maxBuffered > RING_BUF_SAMPLES)
		maxBuffered = RING_BUF_SAMPLES;

	for (unsigned int i = 0; i < count; ++i) {
		if (ringCount >= maxBuffered) {
			ringReadPos = (ringReadPos + 1) & (RING_BUF_SAMPLES - 1);
			--ringCount;
		}
		ringBuf[ringWritePos * 2] = batchBuf[i * 2];
		ringBuf[ringWritePos * 2 + 1] = batchBuf[i * 2 + 1];
		ringWritePos = (ringWritePos + 1) & (RING_BUF_SAMPLES - 1);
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


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 再生状態監視（単一ポーリングスレッド側で実行するためここはノーオペレーション）
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void Mn1271::CheckStatus()
{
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

//bool Mn1271::IsCheatLoading()
//{
//	if (g_bOverClockLoad && bRemoteOn && !bSaving)
//		return true;
//	else
//		return false;
//}

