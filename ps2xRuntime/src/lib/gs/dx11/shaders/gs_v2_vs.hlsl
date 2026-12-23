// File: ps2xRuntime/src/lib/gs/dx11/shaders/gs_v2_vs.hlsl
// Target: vs_5_0
// 入口：
//   1) vsV2Main     : 48B 顶点直绘制（独立三角 VB Draw(3*N) / Sprite 静态 IB DrawIndexed(6*N)）
//   2) vsV2InstMain : UAV 实例化盒 DrawIndexedInstanced(6, N, 0, 0, 0)，偏移走 g_v2Flags.w + SV_InstanceID

#include "gs_v2_common.hlsl"

PsV2Input vsV2Main(VsV2Input vin)
{
    PsV2Input o;
    // PS2 GS 屏幕坐标 [0..2048] 直映 D3D11 NDC（z=0.0，深度测试在 PS 软路径完成）
    float ndcX = (vin.pos.x / 1024.0f) - 1.0f;
    float ndcY = 1.0f - (vin.pos.y / 1024.0f);
    o.position = float4(ndcX, ndcY, 0.0f, 1.0f);
    o.color    = vin.color * 255.0f; // R8G8B8A8_UNORM -> 0..255
    o.st       = vin.st;
    o.q        = vin.q;
    o.uv       = vin.uv;
    o.fog      = vin.fog;
    o.zDs      = vin.zDs;
    return o;
}

PsV2InstInput vsV2InstMain(uint vid : SV_VertexID, uint instId : SV_InstanceID)
{
    // D3D11 SM5.0 中 SV_InstanceID 始终从 0 开始，不叠加 StartInstanceLocation；
    // 必须用 g_v2Flags.w (baseInstanceOffset) 显式叠加，防止环形槽位 SLOTID 恒读 0。
    uint absIdx = g_v2Flags.w + instId;
    GsV2UavInstance inst = g_v2InstBuf[absIdx];

    float bx = ((vid & 1u) != 0u) ? float(inst.bbox.z + 1u) : float(inst.bbox.x);
    float by = ((vid & 2u) != 0u) ? float(inst.bbox.w + 1u) : float(inst.bbox.y);

    PsV2InstInput o;
    o.position = float4((bx / 1024.0f) - 1.0f, 1.0f - (by / 1024.0f), 0.0f, 1.0f);
    o.instIdx  = absIdx;
    return o;
}