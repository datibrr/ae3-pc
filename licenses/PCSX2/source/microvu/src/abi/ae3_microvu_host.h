#pragma once
#include <vector>
struct Ae3MicroVuPacket
{
	int path = 0;
	unsigned vuCycle = 0;
	std::vector<unsigned char> bytes;
};
extern std::vector<Ae3MicroVuPacket> g_ae3Packets;
