// license:BSD-3-Clause
// copyright-holders:FIND
#ifndef __SERIALIZE_GLOBAL_H__
#define __SERIALIZE_GLOBAL_H__
#include <cereal/cereal.hpp>
#include "VJR200.h"

class SerializeGlobal
{
	int dramWait = 0, cpuScale = 100;

public:
    template<class Archive>
	inline void save(Archive & ar, std::uint32_t const version) const
	{
		ar(g_cpuScale, g_dramWait);
	}

	template<class Archive>
	inline void load(Archive & ar, std::uint32_t const version)
	{
		if (version < MINIMUM_READABLE_VERSION) throw(g_strTable[(int)Msg::The_state_file_is_old_and_cant_be_used]);
        if (version > CEREAL_VER) throw(g_strTable[(int)Msg::Failed_to_load_the_state_file]);

		ar(cpuScale, dramWait);
		if (cpuScale <= 0 || cpuScale > CPU_SPEED_MAX) {
			cpuScale = 100;
		}
		if (dramWait < 0 || dramWait > 64) {
			dramWait = 0;
		}
		g_cpuScale = cpuScale;
		g_dramWait = dramWait;
	}
};

CEREAL_CLASS_VERSION(SerializeGlobal, CEREAL_VER);

#endif