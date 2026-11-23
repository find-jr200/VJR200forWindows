// license:BSD-3-Clause
// copyright-holders:FIND
////////////////////////////////////////////////////////////////////////////////////////////////////
//
// class JRSystem
// JR-200エミュレートに必要なクラスを管理するクラス
//
////////////////////////////////////////////////////////////////////////////////////////////////////
#include "stdafx.h"
#include <Shlobj.h>

#ifdef min
#undef min
#endif
#ifdef max
#undef max
#endif
#include "cereal/types/memory.hpp"
#include "cereal/archives/binary.hpp"
#include <fstream>
#include <sstream>
#include <string>
#include <stdexcept>
#include <sys/stat.h>
#include "JRSystem.h"
#include "VJR200.h"
#include "CjrFormat.h"
#include "Jr2Format.h"
#include "SerializeGlobal.h"

namespace {
    const uint32_t MAX_TAPE_STATE_SIZE = 65536;
    const std::streamoff MAX_STATE_FILE_SIZE = 64 * 1024 * 1024;

    uint8_t GetCurrentTapeType()
    {
        if (g_pTapeFormat == nullptr) return 0;
        const TCHAR* type = g_pTapeFormat->GetType();
        if (type == nullptr) return 0;
        if (_tcscmp(type, _T("CJR")) == 0) return 1;
        if (_tcscmp(type, _T("JR2")) == 0) return 2;
        return 0;
    }
}

JRSystem::JRSystem() : step(0), stateSave(-1), stateLoad(-1)
{
}


JRSystem::~JRSystem()
{
}


////////////////////////////////////////////////////////////////////////////////////////////////////
//
// 初期化
//
////////////////////////////////////////////////////////////////////////////////////////////////////
int JRSystem::Init()
{
    int ret = 0;
    stateSave = -1;
    stateLoad = -1;

    if (pAddress == nullptr) {
        pAddress = new Address;
        if (pAddress->Init() == false) {
            Dispose();
            return 1;
        }
    }

    if (pCrtc == nullptr) {
        pCrtc = new Crtc;
        if (pCrtc->Init() == false) {
            Dispose();
            return 2;
        }
    }

    if (pMn1544 == nullptr) {
        pMn1544 = new Mn1544;
        if (pMn1544->Init() == false) {
            g_deviceRunning = false;
            _tcscpy(g_pFontFile, _T(""));
        };
    }

    if (pMn1271 == nullptr) {
        pMn1271 = new Mn1271;
        if (pMn1271->Init() == false) {
            Dispose();
            return 4;
        }
    }

    switch (g_prOutput) {
	case (int)PrinterOutput::TEXT:
		pPrinter = new TextPrinter;
		if (pPrinter->Init() == false) {
			Dispose();
			return 5;
		}
		break;
	case (int)PrinterOutput::RAW:
		pPrinter = new RawPrinter;
		if (pPrinter->Init() == false) {
			Dispose();
			return 6;
		}
		break;
	case (int)PrinterOutput::PNG:
		pPrinter = new ImagePrinter;
		if (pPrinter->Init() == false) {
			Dispose();
			return 7;
		}
	}

    if (pCpu == nullptr)
        pCpu = new m6800_cpu_device();

    if (_tcslen(g_pRomFile) == 0) {
        g_deviceRunning = false;
    }
    else {
        g_deviceRunning = true;
    }

    if (_tcslen(g_pFontFile) == 0) {
        g_deviceRunning = false;
    }
    else {
        g_deviceRunning = true;
    }

    if (!pAddress->LoadRomFile())
        g_deviceRunning = false;

    g_cpuScale = 100;

    return ret;
}

////////////////////////////////////////////////////////////////////////////////////////////////////
//
// JRSystem内で生成したクラスをdelete
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void JRSystem::Dispose()
{
    if (pCpu != nullptr) {
        delete pCpu;
        pCpu = nullptr;
    }
    if (pMn1271 != nullptr) {
        delete pMn1271;
        pMn1271 = nullptr;
    }
    if (pMn1544 != nullptr) {
        delete pMn1544;
        pMn1544 = nullptr;
    }
    if (pCrtc != nullptr) {
        delete pCrtc;
        pCrtc = nullptr;
    }
    if (pAddress != nullptr) {
        delete pAddress;
        pAddress = nullptr;
    }
    if (pPrinter != nullptr) {
		delete pPrinter;
		pPrinter = nullptr;
	}
}

////////////////////////////////////////////////////////////////////////////////////////////////////
//
// CPUリセット
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void JRSystem::Reset()
{
    if (g_pTapeFormat != nullptr) {
        delete g_pTapeFormat;
        g_pTapeFormat = nullptr;
    }

    if (pAddress != nullptr) {
        pAddress->SetFddBank(0);
    }

    pCpu->device_start();
    pCpu->device_reset();
}

////////////////////////////////////////////////////////////////////////////////////////////////////
//
// JR-200コード実行
//
////////////////////////////////////////////////////////////////////////////////////////////////////
void JRSystem::StepRun()
{
    if (pCpu == nullptr || pMn1271 == nullptr)
        return;

    int refRate = (g_refRate > 0) ? g_refRate : 60;
    step = (int)(CLOCK * g_cpuScale * 0.01f / refRate);
    switch (g_debug)
    {
        case -1:// -1 = 通常実行
            pCpu->run(step);
            pMn1271->FlushSoundBuffer(true);
            break;
        case 0:// 0 = 停止

            break;
        case 1:// 1 = ステップ実行
            pCpu->run(1);
            g_debug = 0;
			SetWatchList();
			SetJumpList();
            break;
		case 2: // PAUSEを押したとき
			g_debug = 0;
			SetWatchList();
			SetJumpList();
			break;
    }

    if (stateSave >= 0) {
        Save();
        stateSave = -1;
    }

    if (stateLoad >= 0) {
        Load();
        stateLoad = -1;
    }
}

void JRSystem::SetSaveState(int idx)
{
    if (idx < 0 || idx > 9)
        return;

    stateSave = idx;
}

void JRSystem::SetLoadState(int idx)
{
    if (idx < 0 || idx > 9)
        return;

    stateLoad = idx;
}

bool JRSystem::SaveStateToString(std::string& outData)
{
    if (pAddress == nullptr || pCrtc == nullptr || pMn1271 == nullptr ||
        pMn1544 == nullptr || pCpu == nullptr || pFddSystem == nullptr ||
        pFddSystem->pFdc == nullptr) {
        return false;
    }

    std::ostringstream oss(std::ios::binary);
    {
        cereal::BinaryOutputArchive archive(oss);

        SerializeGlobal global;
        archive(global);
        archive(*pAddress);
        pCrtc->UpdateGetVal();
        archive(*pCrtc);
        archive(*pMn1271);
        archive(*pMn1544);
        archive(*pCpu);
        archive(*pFddSystem);
        archive(*(pFddSystem->pFdc));

        uint8_t tapeType = GetCurrentTapeType();
        std::string tapeBytes;
        if (tapeType == 1 || tapeType == 2) {
            std::ostringstream tapeOss(std::ios::binary);
            {
                cereal::BinaryOutputArchive tapeArchive(tapeOss);
                if (tapeType == 1) {
                    tapeArchive(*((CjrFormat*)g_pTapeFormat));
                }
                else {
                    tapeArchive(*((Jr2Format*)g_pTapeFormat));
                }
            }
            tapeBytes = tapeOss.str();
        }

        uint32_t tapeDataSize = static_cast<uint32_t>(tapeBytes.size());
        archive(tapeType, tapeDataSize);
        if (tapeDataSize > 0) {
            archive(cereal::binary_data(tapeBytes.data(), tapeDataSize));
        }
    }

    outData = oss.str();
    return !outData.empty();
}

void JRSystem::LoadStateFromString(const std::string& inData, bool& outMutated)
{
    outMutated = false;

    if (pAddress == nullptr || pCrtc == nullptr || pMn1271 == nullptr ||
        pMn1544 == nullptr || pCpu == nullptr || pFddSystem == nullptr ||
        pFddSystem->pFdc == nullptr) {
        throw std::runtime_error("System is not initialized");
    }

    std::istringstream iss(inData, std::ios::binary);
    cereal::BinaryInputArchive archive(iss);

    SerializeGlobal global;
    archive(global);
    outMutated = true;

    archive(*pAddress);
    archive(*pCrtc);
    archive(*pMn1271);
    archive(*pMn1544);
    archive(*pCpu);
    pMn1271->SyncIrqLine();
    archive(*pFddSystem);
    archive(*(pFddSystem->pFdc));

    uint8_t savedTapeType = 0;
    uint32_t tapeDataSize = 0;
    archive(savedTapeType, tapeDataSize);
    if (savedTapeType > 2 || tapeDataSize > MAX_TAPE_STATE_SIZE) {
        throw std::runtime_error("Invalid tape state header");
    }
    if ((savedTapeType == 0 && tapeDataSize != 0) || (savedTapeType != 0 && tapeDataSize == 0)) {
        throw std::runtime_error("Inconsistent tape state size");
    }

    std::string tapeBytes;
    if (tapeDataSize > 0) {
        tapeBytes.resize(tapeDataSize);
        archive(cereal::binary_data(&tapeBytes[0], tapeDataSize));
    }

    uint8_t currentTapeType = GetCurrentTapeType();
    if (savedTapeType != 0 && savedTapeType == currentTapeType) {
        std::istringstream tapeIss(tapeBytes, std::ios::binary);
        cereal::BinaryInputArchive tapeArchive(tapeIss);
        if (currentTapeType == 1) {
            tapeArchive(*((CjrFormat*)g_pTapeFormat));
        }
        else if (currentTapeType == 2) {
            tapeArchive(*((Jr2Format*)g_pTapeFormat));
        }
    }
    else if (g_pTapeFormat != nullptr) {
        if (currentTapeType == 1) {
            g_pTapeFormat->remoteOff();
        }
        else if (currentTapeType == 2) {
            ((Jr2Format*)g_pTapeFormat)->ResetActiveState();
        }
    }
}

void JRSystem::Save()
{
    TCHAR pathFname[MAX_PATH];
    std::basic_string<TCHAR> tmpPath;

    GetStateFilePathName(pathFname, stateSave);
    tmpPath = pathFname;
    tmpPath += _T(".tmp");

    try {
        std::string stateData;
        if (!SaveStateToString(stateData)) {
            throw std::runtime_error("Failed to serialize state");
        }

        std::ofstream os(tmpPath.c_str(), std::ios::binary | std::ios::trunc);
        if (!os.is_open()) {
            throw std::runtime_error("Failed to open temp state file");
        }
        os.write(stateData.data(), static_cast<std::streamsize>(stateData.size()));
        os.flush();
        bool writeOk = os.good();
        os.close();
        if (!writeOk || os.fail()) {
            throw std::runtime_error("Failed to write temp state file");
        }

        if (!MoveFileEx(tmpPath.c_str(), pathFname, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            throw std::runtime_error("Failed to replace state file");
        }
    }
    catch (...) {
        if (!tmpPath.empty()) {
            DeleteFile(tmpPath.c_str());
        }
        stateSave = -1;
        MessageBox(g_hMainWnd, g_strTable[(int)Msg::Failed_to_save_the_state_file], g_strTable[(int)Msg::Error], MB_OK | MB_ICONERROR);
    }

    stateSave = -1;
    SetMenuItemForStateSaveLoad();
}


void JRSystem::Load()
{
    TCHAR pathFname[MAX_PATH];

    GetStateFilePathName(pathFname, stateLoad);
    struct _stat buf;
    int st = _tstat(pathFname, &buf);
    if (st != 0) return;

    std::string backupData;
    bool hasBackup = false;
    bool stateMutated = false;

    try {
        std::ifstream is(pathFname, std::ios::binary | std::ios::ate);
        if (!is.is_open()) {
            throw std::runtime_error("Failed to open state file");
        }

        std::streamoff fileSize = is.tellg();
        if (fileSize <= 0 || fileSize > MAX_STATE_FILE_SIZE) {
            throw std::runtime_error("Invalid state file size");
        }
        is.seekg(0, std::ios::beg);

        std::string fileData(static_cast<size_t>(fileSize), '\0');
        if (!is.read(&fileData[0], fileSize) || is.gcount() != fileSize) {
            throw std::runtime_error("Failed to read state file");
        }
        is.close();

        hasBackup = SaveStateToString(backupData);
        LoadStateFromString(fileData, stateMutated);
    }
    catch (TCHAR* c)
    {
        if (stateMutated && hasBackup) {
            try {
                bool dummy = false;
                LoadStateFromString(backupData, dummy);
            }
            catch (...) {
            }
        }
        stateLoad = -1;
        MessageBox(g_hMainWnd, c, g_strTable[(int)Msg::Caution], MB_OK | MB_ICONEXCLAMATION);
    }
    catch (...) {
        if (stateMutated && hasBackup) {
            try {
                bool dummy = false;
                LoadStateFromString(backupData, dummy);
            }
            catch (...) {
            }
        }
        stateLoad = -1;
        MessageBox(g_hMainWnd, g_strTable[(int)Msg::Failed_to_load_the_state_file], g_strTable[(int)Msg::Error], MB_OK | MB_ICONEXCLAMATION);
    }
}
