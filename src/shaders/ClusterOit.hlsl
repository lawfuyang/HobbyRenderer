#include "BasePassCommon.hlsli"

/*
	Cluster OIT gather (docs/order-independent-transparency-implementation-plan-2026-11-30.md §4, phase 3).

	The same cluster job list, record decode and quantised vertex expansion as the visibility raster, but the mesh
	shader emits the full VSOut the forward pixel shaders take, so the linked-list gather shades each transparent
	cluster triangle exactly as the old per-instance forward path did.

	The pixel shader is BasePass.hlsl's ForwardListOit_PSMain, bound as this mesh pipeline's PS: it tests the opaque
	depth itself (this draw's pipeline depth test is not enforced) and pushes the shaded fragment onto its pixel's
	list. Nothing here writes a colour or a visibility id.
*/

static const StructuredBuffer<srrhi::ClusterJob>    g_ClusterJobs    = srrhi::BasePassInputs::GetClusterJobs();
static const StructuredBuffer<srrhi::ClusterRecord> g_ClusterRecords = srrhi::BasePassInputs::GetClusterRecords();

struct ClusterOitPayload
{
    uint m_InstanceIndex;
    uint m_ClusterIndex;
};

groupshared ClusterOitPayload s_ClusterOitPayload;

[numthreads(srrhi::CommonConsts::kThreadsPerGroup, 1, 1)]
void ASMain(
    uint3 groupId : SV_GroupID,
    uint3 groupThreadID : SV_GroupThreadID
)
{
    // One thread group per job in the visible-cluster list; the dispatch's group id is the job index.
    const srrhi::ClusterJob job = g_ClusterJobs[groupId.x];

    if (groupThreadID.x == 0)
    {
        s_ClusterOitPayload.m_InstanceIndex = job.m_InstanceIndex;
        s_ClusterOitPayload.m_ClusterIndex = job.m_ClusterIndex;
    }

    // Written by one thread of the group, read by every mesh shader thread.
    GroupMemoryBarrierWithGroupSync();

    DispatchMesh(1, 1, 1, s_ClusterOitPayload);
}

[numthreads(srrhi::CommonConsts::kMaxClusterVertices, 1, 1)]
[outputtopology("triangle")]
void MSMain(
    uint3 groupThreadID : SV_GroupThreadID,
    in payload ClusterOitPayload payload,
    out vertices VSOut vout[srrhi::CommonConsts::kMaxClusterVertices],
    out indices uint3 triangles[srrhi::CommonConsts::kMaxClusterTriangles]
)
{
    const uint outputIndex = groupThreadID.x;

    const srrhi::ClusterRecord cluster = g_ClusterRecords[payload.m_ClusterIndex];
    SetMeshOutputCounts(cluster.m_VertexCount, cluster.m_TriangleCount);

    const srrhi::PerInstanceData instance = g_Instances[payload.m_InstanceIndex];
    const uint streamBase = ClusterStreamBase(cluster);

    if (outputIndex < cluster.m_VertexCount)
    {
        const srrhi::Vertex vertex = UnpackVertex(ReadClusterVertex(streamBase, cluster, outputIndex));

        // The same vertex output the forward path builds, so the gather's shading is identical.
        VSOut output = PrepareVSOut(vertex, instance, payload.m_InstanceIndex, cluster.m_LODLevel);
        output.clusterID = payload.m_ClusterIndex;
        vout[outputIndex] = output;
    }

    if (outputIndex < cluster.m_TriangleCount)
        triangles[outputIndex] = UnpackTriangle(g_ClusterStreamData[streamBase + cluster.m_TriangleOffset + outputIndex]);
}
