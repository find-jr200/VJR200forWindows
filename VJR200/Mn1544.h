// license:BSD-3-Clause
// copyright-holders:FIND
#ifndef __MN1544_H__
#define __MN1544_H__
#include <cstdint>
#include <vector>
#include <stdexcept>
#include <cereal/cereal.hpp>
#include "VJR200.h"

enum class InputType {ANK, KANA, GRAPH};

class Mn1544
{
public:
	static const int JPKEY_AT = 0xc0; // VK_OEM_3
	static const int JPKEY_MINUS = 0xbd; // VK_OEM_MINUS
	static const int JPKEY_YEN = 0xdc; // VK_OEM_5
	static const int JPKEY_HAT = 0xde; // VK_OEM_7
	static const int JPKEY_LEFT_KAKUKAKKO = 0xdb; // VK_OEM_5
	static const int JPKEY_SEMICOLON = 0xbb; // VK_OEM_PLUS
	static const int JPKEY_COLON = 0xba; // VK_OEM_1
	static const int JPKEY_RIGHT_KAKUKAKKO = 0xdd; // VK_OEM_6
	static const int JPKEY_COMMA = 0xbc; // VK_OEM_COMMA
	static const int JPKEY_PERIOD = 0xbe; // VK_OEM_PERIOD
	static const int JPKEY_SLASH = 0xbf; // VK_OEM_2
	static const int JPKEY_UNDERBAR = 0xe2; // VK_OEM_102

    static const int FONTSIZE = 2048;
    static const int IRQ_WAIT_TIME = 100;
    static const uint32_t MAX_TYPEWORD_SIZE = 65536;

    Mn1544();
    ~Mn1544();
    void SetKeyTest(uint8_t reg);
    bool Init();
    void TickCounter();
    void StartQuickType(TCHAR* data);
    void StopQuickType();
    uint8_t KeyIn(int w, int l);
    uint8_t KeyScan();
    void AutoType(const char w[]);
    uint8_t fontData[FONTSIZE + 1] = {};
    bool IsQuickType() { return bQuickType; };
    template <class Archive>
    void save(Archive & ar, std::uint32_t const version) const;
    template <class Archive>
    void load(Archive & ar, std::uint32_t const version);

	uint8_t ConvertKeyCode(int w);

protected:
#define CHAR_BYTE 3
    static const char* rStr1;
    static const char kanaTbl1[5][2 * CHAR_BYTE];
    static const char* rStr2;
    static const char kanaTbl2[19][5][4 * CHAR_BYTE];
    static const char* rStr3;
    static const char kanaTbl3[18][5][4 * CHAR_BYTE];

    void ScanKeyAndPad();
    void ConvertRKana(int key);
    void ClearRomajiKeys();
    void SendKeycodeLater(int code);

    uint8_t scanBuff[3] = {};
    int pointer = 0;
    bool joystick1 = false;
    bool joystick2 = false;
    InputType mode = InputType::ANK;
    bool bInitialized = false;
    bool bScaned = false;
    bool bScanning = false;
    bool bKtested = false;
    bool bBreakOn = true;
    bool bKeyRepeat = false;

    uint8_t preKtest = 0;
    uint8_t preKack = 0;
    uint8_t prepreKtest = 0;
    uint8_t prepreKack = 0;

    char keys[4] = {};
    char errStr[4] = {};
    int curKeysPos = 0;

    bool bAutoTyping = false;
    double dCounter = 0.0, interval = 0.0;
    std::vector<uint8_t> typeWord;
    int wordLen = 0, typeCount = 0;
    int preCpuScale = 100;
    int tickCpuScale = 0;
    double tickTime = 0.0;
    bool bQuickType = false;
    int irqCounter = 0;
    int keycode = 0;
};

template<class Archive>
inline void Mn1544::save(Archive & ar, std::uint32_t const version) const
{
    ar(cereal::binary_data(&scanBuff[0], sizeof(uint8_t) * 3));
    ar(pointer, joystick1, joystick2, mode, bInitialized, bScaned, bScanning, bKtested, bBreakOn, bKeyRepeat);
    ar(preKtest, preKack, prepreKtest, prepreKack);
    ar(cereal::binary_data(&keys[0], sizeof(char) * 4));
    ar(cereal::binary_data(&errStr[0], sizeof(char) * 4));
    ar(curKeysPos);
    ar(bAutoTyping, dCounter, interval, wordLen, typeCount, preCpuScale, bQuickType);
    ar(irqCounter, keycode);

    uint32_t typeWordSize = static_cast<uint32_t>(typeWord.size());
    ar(typeWordSize);
    if (typeWordSize > 0) {
        ar(cereal::binary_data(typeWord.data(), sizeof(uint8_t) * typeWordSize));
    }
}

template<class Archive>
inline void Mn1544::load(Archive & ar, std::uint32_t const version)
{
    ar(cereal::binary_data(&scanBuff[0], sizeof(uint8_t) * 3));
    ar(pointer, joystick1, joystick2, mode, bInitialized, bScaned, bScanning, bKtested, bBreakOn, bKeyRepeat);
    ar(preKtest, preKack, prepreKtest, prepreKack);
    ar(cereal::binary_data(&keys[0], sizeof(char) * 4));
    ar(cereal::binary_data(&errStr[0], sizeof(char) * 4));
    ar(curKeysPos);
    ar(bAutoTyping, dCounter, interval, wordLen, typeCount, preCpuScale, bQuickType);
    ar(irqCounter, keycode);

    uint32_t typeWordSize = 0;
    ar(typeWordSize);
    if (typeWordSize > MAX_TYPEWORD_SIZE) {
        throw std::runtime_error("Invalid Mn1544 typeWordSize");
    }
    typeWord.resize(typeWordSize);
    if (typeWordSize > 0) {
        ar(cereal::binary_data(typeWord.data(), sizeof(uint8_t) * typeWordSize));
    }

    tickCpuScale = 0;
    tickTime = 0.0;

    if (preCpuScale <= 0 || preCpuScale > CPU_SPEED_MAX) {
        preCpuScale = (g_cpuScale > 0 && g_cpuScale <= CPU_SPEED_MAX) ? g_cpuScale : 100;
    }

    keys[3] = '\0';
    errStr[3] = '\0';
    if (curKeysPos < 0 || curKeysPos > 2) {
        curKeysPos = 0;
    }
    if (!bInitialized) {
        if (pointer < 0 || pointer > FONTSIZE) {
            pointer = 0;
        }
    }
    else {
        if (pointer < 0 || pointer > 2) {
            pointer = 0;
            bScanning = false;
        }
    }

    if (!bAutoTyping) {
        bQuickType = false;
        wordLen = 0;
        typeCount = 0;
        dCounter = 0.0;
        typeWord.clear();
    }
    else if (typeWord.empty() || wordLen <= 0 || typeCount < 0) {
        if (bQuickType) {
            g_cpuScale = preCpuScale;
        }
        bAutoTyping = false;
        bQuickType = false;
        wordLen = 0;
        typeCount = 0;
        dCounter = 0.0;
        typeWord.clear();
    }
    else if (wordLen > static_cast<int>(typeWord.size())) {
        wordLen = static_cast<int>(typeWord.size());
    }
}
#endif