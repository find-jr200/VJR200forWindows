// license:BSD-3-Clause
// copyright-holders:FIND
#ifndef __ADDRESS_H__
#define __ADDRESS_H__
#include <cstdint>
#include <cereal/cereal.hpp>

enum class DevType { None, Rom, Ram, Mn1271, Crtc , Fdd};

class Address
{
public:
	Address();
	~Address();

	bool Init();
	uint8_t ReadByte(uint16_t address);
	uint8_t ReadByteForDebug(uint16_t address);
	void WriteByte(uint16_t address, uint8_t b);

	bool SaveDumpFile();
	bool CjrQuickLoad(const TCHAR* filename);
	BOOL LoadRomFile();
	void SetFddBank(uint8_t val);
	bool IsFddRamBank() const { return bFddRamBank; }
	template <class Archive>
	void serialize(Archive & ar, std::uint32_t const version);

protected:
	static const int MEM_SIZE = 65536;
	static const int FDD_RAM_SIZE = 16384;
	uint8_t* attribute = nullptr;
	uint8_t* memory = nullptr;
	uint8_t* fddRam = nullptr;
	bool bFddRamBank = false;
	void SetRamPattern(uint16_t sAddress, uint16_t eAddress);
	void InitFddRam();

};

template<class Archive>
inline void Address::serialize(Archive & ar, std::uint32_t const version)
{
	ar(cereal::binary_data(memory, sizeof(uint8_t) * MEM_SIZE));
	ar(cereal::binary_data(attribute, sizeof(uint8_t) * MEM_SIZE));
	ar(cereal::binary_data(fddRam, sizeof(uint8_t) * FDD_RAM_SIZE));
	ar(bFddRamBank);
}

#endif