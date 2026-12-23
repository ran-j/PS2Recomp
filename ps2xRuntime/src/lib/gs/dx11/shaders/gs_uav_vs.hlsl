// File: ps2xRuntime/src/lib/gs/dx11/shaders/gs_uav_vs.hlsl
// 来源：reply_15（r_01345860203e581d/rc_3b425eec3a8e4ac2，4 Neon）
// Target: vs_5_0, Entry: vsMain
// 单图元 Draw(4, 1) TRIANGLESTRIP：按 SV_VertexID 展开 g_bbox 四边形，NDC Y = 1 - y/1024
// 顶点主数据源为 GsDrawCB 中 g_vPos/g_vCol/g_vTex/g_vZBits[3]（供 PS 精确重心插值）；
// VsInput 保留用于与 C++ 环缓冲输入布局对齐并透传参考属性，VS 阶段不做插值裁剪。

#include "gs_uav_common.hlsl"

GsvIn vsMain(VsInput vin, uint vid : SV_VertexID)
{
    float bx = ((vid & 1u) != 0u) ? float(g_bbox.z + 1u) : float(g_bbox.x);
    float by = ((vid & 2u) != 0u) ? float(g_bbox.w + 1u) : float(g_bbox.y);

    // 【待实测】VS 是否需齐次除法；当前按 2048x2048 GS 屏幕坐标直映 NDC，z=0.0
    float ndcX = (bx / 1024.0f) - 1.0f;
    float ndcY = 1.0f - (by / 1024.0f);

    GsvIn o;
    o.position = float4(ndcX, ndcY, 0.0f, 1.0f);
    o.color    = vin.color;
    o.tex      = vin.tex;
    o.q        = vin.q;
    o.uv       = float2(vin.uv);
    o.fog      = vin.fog;
    o.zDs      = vin.zDs;
    return o;
}
