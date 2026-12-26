// A pixel stage that names its triangle by the numbers of its three corners (GetAttributeAtVertex), as a visibility buffer does.
// The lowering must keep the per-vertex input as it is beside a heap access.
struct Input
{
	float4 position : SV_Position;
	float2 uv : TEXCOORD0;
	nointerpolation uint corner : CORNER;
	nointerpolation uint material : MATERIAL;
};

uint2 main(Input input) : SV_Target0
{
	Texture2D<float4> albedo = ResourceDescriptorHeap[input.material];
	SamplerState wrap = SamplerDescriptorHeap[0];
	if (albedo.Sample(wrap, input.uv).a < 0.5)
		discard;
	return uint2(GetAttributeAtVertex(input.corner, 0), GetAttributeAtVertex(input.corner, 1) << 16 | GetAttributeAtVertex(input.corner, 2));
}
