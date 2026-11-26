// license:BSD-3-Clause
// copyright-holders:FIND
#ifndef __JRSYSTEM_H__
#define __JRSYSTEM_H__
#include <string>
#include "Crtc.h"
#include "Address.h"
#include "Mn1271.h"
#include "Mn1544.h"
#include "m6800.h"
#include "FddSystem.h"
#include "Printer.h"
#include "ImagePrinter.h"
#include "TextPrinter.h"
#include "RawPrinter.h"

class JRSystem
{
public:
	JRSystem();
	~JRSystem();
	int Init();
	void Dispose();
	void Reset();
	void StepRun();
	void SetSaveState(int idx);
	void SetLoadState(int idx);
	Address* pAddress = nullptr;
	Crtc* pCrtc = nullptr;
	Mn1271* pMn1271 = nullptr;
	Mn1544* pMn1544 = nullptr;
	m6800_cpu_device* pCpu = nullptr;
	FddSystem* pFddSystem = nullptr;
	Printer* pPrinter;
	void Save();
	void Load();
protected:
	bool SaveStateToString(std::string& outData);
	void LoadStateFromString(const std::string& inData, bool& outMutated);
	int step;
	int stateSave;
	int stateLoad;
};

#endif