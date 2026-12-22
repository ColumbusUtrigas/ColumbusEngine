#include "Guid.h"

#include <random>

namespace Columbus
{

	HGuid::HGuid() : Guid(0)
	{
		// one per thread: workers make things too
		thread_local std::mt19937_64 gen = []
		{
			std::random_device rd;
			std::seed_seq Seed{ rd(), rd(), rd(), rd() };
			return std::mt19937_64(Seed);
		}();
		std::uniform_int_distribution<u64> dis(1, ULLONG_MAX);
		Guid = dis(gen);
	}

}
