// An acceleration structure from the resource heap at an index that differs between invocations.
[numthreads(8, 1, 1)]
void main(uint3 id : SV_DispatchThreadID) {
	RaytracingAccelerationStructure scene = ResourceDescriptorHeap[NonUniformResourceIndex(id.x)];
	RWByteAddressBuffer result = ResourceDescriptorHeap[7];

	RayQuery<RAY_FLAG_NONE> query;
	RayDesc ray;
	ray.Origin = 0;
	ray.Direction = float3(0, 0, 1);
	ray.TMin = 0;
	ray.TMax = 1;
	query.TraceRayInline(scene, 0, 0xFF, ray);
	query.Proceed();
	result.Store(id.x * 4, query.CommittedStatus());
}
