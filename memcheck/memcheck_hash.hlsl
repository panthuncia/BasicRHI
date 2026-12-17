// Memory write validation: hashes tiles of buffers, one workgroup per tile. MemCheckLayer.cpp's HashWords is the CPU copy of
// the hash; the two must match bit for bit.
//
// The tile table holds 16 bytes per tile: the buffer's view slot (its raw SRV in the resource heap), the byte offset of the tile
// in that buffer, the tile's length in 32-bit words, and a spare word. Each tile's hash goes to 8 bytes of the output buffer.

cbuffer Constants : register(b0)
{
	uint tableSlot;
	uint tableOffset;
	uint outSlot;
	uint outOffset;
	uint tileCount;
	uint groupsPerRow;
};

groupshared uint g_low;
groupshared uint g_high;

uint Fmix(uint h)
{
	h ^= h >> 16;
	h *= 0x85EBCA6Bu;
	h ^= h >> 13;
	h *= 0xC2B2AE35u;
	h ^= h >> 16;
	return h;
}

uint Mix2(uint h)
{
	h *= 0x27D4EB2Du;
	h ^= h >> 15;
	h *= 0x165667B1u;
	h ^= h >> 13;
	return h;
}

[numthreads(64, 1, 1)]
void main(uint3 group : SV_GroupID, uint thread : SV_GroupIndex)
{
	const uint tile = group.y * groupsPerRow + group.x;
	if (tile >= tileCount) return;
	if (thread == 0) {
		g_low = 0;
		g_high = 0;
	}
	GroupMemoryBarrierWithGroupSync();
	ByteAddressBuffer table = ResourceDescriptorHeap[NonUniformResourceIndex(tableSlot)];
	const uint4 entry = table.Load4(tableOffset + tile * 16);
	ByteAddressBuffer source = ResourceDescriptorHeap[NonUniformResourceIndex(entry.x)];
	uint low = 0;
	uint high = 0;
	for (uint word = thread; word < entry.z; word += 64) {
		const uint value = source.Load(entry.y + word * 4);
		low += Fmix(value ^ (word * 0x9E3779B9u));
		high += Mix2(value + word * 0x85EBCA77u);
	}
	InterlockedAdd(g_low, low);
	InterlockedAdd(g_high, high);
	GroupMemoryBarrierWithGroupSync();
	if (thread == 0) {
		RWByteAddressBuffer output = ResourceDescriptorHeap[NonUniformResourceIndex(outSlot + 1)];
		output.Store2(outOffset + tile * 8, uint2(g_low, g_high));
	}
}
