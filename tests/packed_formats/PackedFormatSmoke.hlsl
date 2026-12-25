// Shaders of BasicRHIPackedFormatSmoke: a full-target triangle that shows the texture in a pushed heap slot.
struct Push
{
	uint slot;
};
[[vk::push_constant]] ConstantBuffer<Push> push;

float4 VSMain(uint id : SV_VertexID) : SV_Position {
	float2 uv = float2((id << 1) & 2, id & 2);
	return float4(uv * float2(2, -2) + float2(-1, 1), 0.5, 1);
}

float4 PSMain(float4 position : SV_Position) : SV_Target {
	Texture2D<float4> source = ResourceDescriptorHeap[push.slot];
	return source.Load(int3(int2(position.xy) % 4, 0));
}
