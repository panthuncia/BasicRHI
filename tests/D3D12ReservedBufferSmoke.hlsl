// Compute shaders of D3D12ReservedBufferSmoke.cpp. Every address a shader makes is inside [0, bytes) of its buffer.
struct Constants {
	uint buffer;    // the buffer under test: a raw UAV (CSFill), a raw SRV (reads), or a scene (CSTrace)
	uint output;    // a raw UAV
	uint bytes;     // a power of two (reads); the range to fill (CSFill)
	uint loads;     // loads of 16 bytes per thread (reads), rays per side (CSTrace), not 0: noise (CSFill)
	uint seed;
};
ConstantBuffer<Constants> constants : register(b0);

uint Hash(uint x) {
	x = (x ^ 61u) ^ (x >> 16);
	x *= 9u;
	x ^= x >> 4;
	x *= 0x27d4eb2du;
	return x ^ (x >> 15);
}

[numthreads(64, 1, 1)]
void CSFill(uint3 thread : SV_DispatchThreadID, uint3 group : SV_GroupID, uint lane : SV_GroupIndex) {
	// 1024 dwords per thread, groups in x and y.
	RWByteAddressBuffer target = ResourceDescriptorHeap[constants.buffer];
	const uint first = ((group.y * 1024u + group.x) * 64u + lane) * 4096u;
	for (uint offset = first; offset < first + 4096u && offset < constants.bytes; offset += 16u) {
		uint4 value = uint4(offset, offset + 4u, offset + 8u, offset + 12u) * 2654435761u + constants.seed;
		// Even steps compress well in the GPU's memory; noise does not.
		if (constants.loads != 0u) value = uint4(Hash(value.x), Hash(value.y), Hash(value.z), Hash(value.w));
		target.Store4(offset, value);
	}
}

groupshared uint g_sum;

#define READ_RANDOM 0  // every load somewhere else
#define READ_BLOCKS 1  // 1 KiB in a row, then somewhere else, as a cluster's data is read
#define READ_LINEAR 2  // covers the buffer once when threads * loads * 16 is its size

// 1024 groups.
void Read(uint3 thread, uint lane, uint group, uint pattern) {
	ByteAddressBuffer source = ResourceDescriptorHeap[constants.buffer];
	uint sum = 0u;
	const uint firstLoad = thread.x * constants.loads;
	for (uint i = 0; i < constants.loads; ++i) {
		const uint load = pattern == READ_RANDOM ? Hash(firstLoad + i + constants.seed)
			: pattern == READ_BLOCKS ? Hash((firstLoad + i) / 64u + constants.seed) * 64u + i % 64u : firstLoad + i;
		const uint4 value = source.Load4((load * 16u) & (constants.bytes - 1u) & ~15u);
		sum += value.x ^ value.y ^ value.z ^ value.w;
	}
	InterlockedAdd(g_sum, sum);
	GroupMemoryBarrierWithGroupSync();
	if (lane == 0u) {
		RWByteAddressBuffer output = ResourceDescriptorHeap[constants.output];
		output.Store(group * 4u, g_sum);
	}
}

[numthreads(64, 1, 1)]
void CSReadRandom(uint3 thread : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
	if (lane == 0u) g_sum = 0u;
	GroupMemoryBarrierWithGroupSync();
	Read(thread, lane, group.x, READ_RANDOM);
}

[numthreads(64, 1, 1)]
void CSReadBlocks(uint3 thread : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
	if (lane == 0u) g_sum = 0u;
	GroupMemoryBarrierWithGroupSync();
	Read(thread, lane, group.x, READ_BLOCKS);
}

[numthreads(64, 1, 1)]
void CSReadLinear(uint3 thread : SV_DispatchThreadID, uint lane : SV_GroupIndex, uint3 group : SV_GroupID) {
	if (lane == 0u) g_sum = 0u;
	GroupMemoryBarrierWithGroupSync();
	Read(thread, lane, group.x, READ_LINEAR);
}

#if __SHADER_TARGET_MAJOR > 6 || __SHADER_TARGET_MINOR >= 10
// One slanted ray per pixel over the unit square of the scene; what it hit goes to the output.
[numthreads(8, 8, 1)]
void CSTrace(uint3 pixel : SV_DispatchThreadID) {
	RaytracingAccelerationStructure scene = ResourceDescriptorHeap[constants.buffer];
	RWByteAddressBuffer output = ResourceDescriptorHeap[constants.output];
	RayDesc ray;
	ray.Origin = float3((float2(pixel.xy) + 0.5f) / float(constants.loads), -1.0f);
	const uint h = Hash(pixel.y * constants.loads + pixel.x + constants.seed);
	ray.Direction = normalize(float3((float(h & 0xFFFFu) / 65535.0f - 0.5f) * 0.6f, (float(h >> 16) / 65535.0f - 0.5f) * 0.6f, 1.0f));
	ray.TMin = 0.0f;
	ray.TMax = 100.0f;
	// RAYQUERY_FLAG_ALLOW_CLUSTERED_GEOMETRY: the preview DXC has the behaviour but not the name.
	RayQuery<RAY_FLAG_NONE, 2> query;
	query.TraceRayInline(scene, RAY_FLAG_NONE, 0xFF, ray);
	query.Proceed();
	uint4 result = 0u;
	if (query.CommittedStatus() == COMMITTED_TRIANGLE_HIT)
		result = uint4(query.CommittedClusterID() + 1u, query.CommittedPrimitiveIndex(), asuint(query.CommittedRayT()), asuint(query.CommittedTriangleBarycentrics().x));
	output.Store4((pixel.y * constants.loads + pixel.x) * 16u, result);
}
#endif
