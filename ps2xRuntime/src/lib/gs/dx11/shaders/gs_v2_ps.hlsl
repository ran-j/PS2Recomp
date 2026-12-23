// File: ps2xRuntime/src/lib/gs/dx11/shaders/gs_v2_ps.hlsl
// Target: ps_5_0（无 RTV，纯 u0 UAV 写回，入口返回 void）
// 入口：
//   1) psV2Main     : 48B 顶点硬件光栅直插值（默认 V2 路径）
//   2) psV2InstMain : UAV 实例化盒路径（从 t3 StructuredBuffer 读取逐图元顶点并重心插值）

#include "gs_v2_common.hlsl"

uint4 V2LookupClut(uint rawIdx)
{
    uint psm = g_v2TexInfo.z;
    uint cpsm = g_v2TexClut.y;
    uint csa = g_v2TexClut.w;
    bool isCsm2 = (g_v2Flags.z & V2_CLUT_CSM2) != 0u;
    bool isT4 = V2IsT4Family(psm);
    bool isClut16 = (cpsm == V2_PSM_CT16 || cpsm == V2_PSM_CT16S);
    uint idx = isT4 ? (rawIdx & 0xFu) : (rawIdx & 0xFFu);

    if (!isCsm2)
    {
        if (isClut16) idx = (idx + ((csa & 0x1Fu) * 16u)) & 0x1FFu;
        else if (isT4) idx = (idx + ((csa & 0xFu) * 16u)) & 0xFFu;
        else idx = idx & 0xFFu;
    }

    uint packed = g_v2ClutTex.Load(int3(int(idx), int(g_v2Flags.y), 0));
    uint4 col = uint4(packed & 0xFFu, (packed >> 8u) & 0xFFu,
                      (packed >> 16u) & 0xFFu, (packed >> 24u) & 0xFFu);

    bool aem = (g_v2Flags.x & V2_FLAG_AEM) != 0u;
    uint ta0 = g_v2AlphaState.z & 0xFFu;
    uint ta1 = (g_v2AlphaState.z >> 8u) & 0xFFu;
    bool rgbZero = (col.r == 0u && col.g == 0u && col.b == 0u);
    if (isClut16) col.a = (col.a != 0u) ? ta1 : ((aem && rgbZero) ? 0u : ta0);
    else if (cpsm == V2_PSM_CT24) col.a = (aem && rgbZero) ? 0u : ta0;
    return col;
}

uint4 V2FetchTexel(uint2 tc)
{
    uint psm = g_v2TexInfo.z;
    uint tbp0 = g_v2TexInfo.x;
    uint tbw = g_v2TexInfo.y;
    bool useSwizzle = (g_v2Flags.x & V2_FLAG_TEX_SWIZZLE) != 0u;
    bool useIdxTex = (g_v2Flags.z & V2_CLUT_USE_IDXTEX) != 0u;

    if (V2IsIndexedPsm(psm))
    {
        uint rawIdx = 0u;
        if (useIdxTex)
        {
            // 优先读取 C++ GSMem 解码后的精确 R8_UINT 索引纹理（与 Q2 保持一致）
            rawIdx = g_v2IdxTex.Load(int3(int(tc.x), int(tc.y), 0));
        }
        else if (psm == V2_PSM_T8H || psm == V2_PSM_T4HL || psm == V2_PSM_T4HH)
        {
            uint addr = useSwizzle ? V2Addr32Swizzle(tbp0, tbw, tc.x, tc.y, false)
                                   : V2AddrLinearBytes(tbp0, tbw, tc.x, tc.y, 4u);
            uint w = g_v2VramRead[(addr >> 2u) & V2_VRAM_WORD_MASK];
            rawIdx = (psm == V2_PSM_T8H) ? ((w >> 24u) & 0xFFu)
                   : (psm == V2_PSM_T4HL) ? ((w >> 24u) & 0xFu)
                                          : ((w >> 28u) & 0xFu);
        }
        else if (psm == V2_PSM_T8)
        {
            uint addr = useSwizzle ? V2AddrT8Swizzle(tbp0, tbw, tc.x, tc.y)
                                   : V2AddrLinearBytes(tbp0, tbw, tc.x, tc.y, 1u);
            uint w = g_v2VramRead[(addr >> 2u) & V2_VRAM_WORD_MASK];
            rawIdx = (w >> ((addr & 3u) * 8u)) & 0xFFu;
        }
        else // PSM_T4
        {
            uint pxAddr = useSwizzle ? V2AddrT4PixelSwizzle(tbp0, tbw, tc.x, tc.y)
                                     : (tbp0 * 512u + tc.y * max(tbw, 1u) * 64u + tc.x);
            uint byteAddr = (pxAddr >> 1u) & (V2_VRAM_BYTES - 1u);
            uint w = g_v2VramRead[(byteAddr >> 2u) & V2_VRAM_WORD_MASK];
            uint b = (w >> ((byteAddr & 3u) * 8u)) & 0xFFu;
            rawIdx = ((pxAddr & 1u) != 0u) ? ((b >> 4u) & 0xFu) : (b & 0xFu);
        }
        return V2LookupClut(rawIdx);
    }

    uint4 col;
    if (psm == V2_PSM_CT16 || psm == V2_PSM_CT16S)
    {
        uint addr = useSwizzle ? V2Addr16Swizzle(tbp0, tbw, tc.x, tc.y, psm == V2_PSM_CT16S)
                               : V2AddrLinearBytes(tbp0, tbw, tc.x, tc.y, 2u);
        uint w = g_v2VramRead[(addr >> 2u) & V2_VRAM_WORD_MASK];
        uint raw16 = (w >> ((addr & 2u) * 8u)) & 0xFFFFu;
        col = V2UnpackPsmColor(raw16, psm);
        bool aem = (g_v2Flags.x & V2_FLAG_AEM) != 0u;
        if (aem && ((raw16 >> 15u) == 0u) && col.r == 0u && col.g == 0u && col.b == 0u) col.a = 0u;
    }
    else
    {
        uint addr = useSwizzle ? V2Addr32Swizzle(tbp0, tbw, tc.x, tc.y, false)
                               : V2AddrLinearBytes(tbp0, tbw, tc.x, tc.y, 4u);
        uint raw32 = g_v2VramRead[(addr >> 2u) & V2_VRAM_WORD_MASK];
        col = V2UnpackPsmColor(raw32, psm);
        if (psm == V2_PSM_CT24)
        {
            bool aem = (g_v2Flags.x & V2_FLAG_AEM) != 0u;
            if (aem && col.r == 0u && col.g == 0u && col.b == 0u) col.a = 0u;
        }
    }
    return col;
}

uint4 V2SampleTex(float uCoord, float vCoord)
{
    uint2 dim = max(g_v2TexSize.xy, uint2(1u, 1u));
    bool useLinear = ((g_v2Flags.x & V2_FLAG_LINEAR) != 0u) && (g_v2TexClamp.w < 2u);
    if (!useLinear)
    {
        return V2FetchTexel(V2ClampWrap(int2(int(floor(uCoord)), int(floor(vCoord))), dim));
    }
    float fx = uCoord - 0.5f;
    float fy = vCoord - 0.5f;
    int x0 = int(floor(fx));
    int y0 = int(floor(fy));
    float ax = frac(fx);
    float ay = frac(fy);
    float4 c00 = float4(V2FetchTexel(V2ClampWrap(int2(x0, y0), dim)));
    float4 c10 = float4(V2FetchTexel(V2ClampWrap(int2(x0 + 1, y0), dim)));
    float4 c01 = float4(V2FetchTexel(V2ClampWrap(int2(x0, y0 + 1), dim)));
    float4 c11 = float4(V2FetchTexel(V2ClampWrap(int2(x0 + 1, y0 + 1), dim)));
    float4 res = lerp(lerp(c00, c10, ax), lerp(c01, c11, ax), ay);
    return uint4(clamp(res + 0.5f, 0.0f, 255.0f));
}

void V2ShadeAndWrite(uint px, uint py, float4 cVert, float2 st, float q, float2 uv, float2 zDs)
{
    if (px < g_v2Scissor.x || px > g_v2Scissor.z || py < g_v2Scissor.y || py > g_v2Scissor.w) discard;

    // 1. 深度测试（与仓库 ZMSK 极性一致：M1 仅放行 ZMSK=1 && ZTST==1）
    uint zPsm = g_v2ZInfo.y;
    uint zBpp = V2IsPsm16(zPsm) ? 2u : 4u;
    uint zAddr = V2AddrZBytes(g_v2ZInfo.x, g_v2FbInfo.y, px, py, zPsm, g_v2Flags.x);
    uint zWord = g_v2Vram[(zAddr >> 2u) & V2_VRAM_WORD_MASK];
    uint zOld = (zBpp == 2u) ? V2ReadVram16(zAddr)
                             : ((zPsm == V2_PSM_Z24) ? (zWord & 0x00FFFFFFu) : zWord);
    uint zMaskVal = (zBpp == 2u) ? 0xFFFFu : ((zPsm == V2_PSM_Z24) ? 0x00FFFFFFu : 0xFFFFFFFFu);
    uint zv = uint(max(0.0f, (zDs.x + zDs.y) + 0.5f)) & zMaskVal;
    uint ztst = g_v2ZInfo.z;
    bool zPassed = (ztst == 1u) || (ztst == 2u && zv >= zOld) || (ztst == 3u && zv > zOld);
    if (!zPassed) discard;

    // 2. 颜色与纹理合成
    uint4 src = uint4(clamp(cVert + 0.5f, 0.0f, 255.0f));
    if ((g_v2Flags.x & V2_FLAG_TME) != 0u)
    {
        float uC, vC;
        if ((g_v2Flags.x & V2_FLAG_FST) != 0u)
        {
            uC = uv.x / 16.0f;
            vC = uv.y / 16.0f;
        }
        else
        {
            float qSafe = (abs(q) > 1e-6f) ? q : 1e-6f;
            uC = (st.x / qSafe) * float(g_v2TexSize.x);
            vC = (st.y / qSafe) * float(g_v2TexSize.y);
        }
        uint4 texel = V2SampleTex(uC, vC);
        bool tcc = (g_v2AlphaState.w & 0xFFu) != 0u;
        uint tfx = (g_v2AlphaState.w >> 8u) & 0xFFu;
        if (tfx == 0u) // MODULATE
        {
            src.rgb = min((src.rgb * texel.rgb) >> 7u, uint3(255u, 255u, 255u));
            if (tcc) src.a = min((src.a * texel.a) >> 7u, 255u);
        }
        else // DECAL
        {
            src.rgb = texel.rgb;
            if (tcc) src.a = texel.a;
        }
    }

    // 3. 混合与写回 VRAM
    uint fbPsm = g_v2FbInfo.z;
    uint fbBpp = V2IsPsm16(fbPsm) ? 2u : 4u;
    uint fbAddr = V2AddrColorBytes(g_v2FbInfo.x, g_v2FbInfo.y, px, py, fbPsm, g_v2Flags.x);
    uint fbWord = g_v2Vram[(fbAddr >> 2u) & V2_VRAM_WORD_MASK];
    uint rawDst = (fbBpp == 2u) ? V2ReadVram16(fbAddr) : fbWord;
    uint4 dst = V2UnpackPsmColor(rawDst, fbPsm);

    uint4 outCol = src;
    if ((g_v2Flags.x & V2_FLAG_ABE) != 0u)
    {
        uint aSel = g_v2AlphaState.x & 3u;
        uint bSel = (g_v2AlphaState.x >> 2u) & 3u;
        uint cSel = (g_v2AlphaState.x >> 4u) & 3u;
        uint dSel = (g_v2AlphaState.x >> 6u) & 3u;
        int3 ca = (aSel == 0u) ? int3(src.rgb) : ((aSel == 1u) ? int3(dst.rgb) : int3(0, 0, 0));
        int3 cb = (bSel == 0u) ? int3(src.rgb) : ((bSel == 1u) ? int3(dst.rgb) : int3(0, 0, 0));
        int3 cd = (dSel == 0u) ? int3(src.rgb) : ((dSel == 1u) ? int3(dst.rgb) : int3(0, 0, 0));
        int cf = (cSel == 0u) ? int(src.a) : int(g_v2AlphaState.y);
        outCol.rgb = uint3(clamp(((ca - cb) * cf) / 128 + cd, 0, 255));
    }

    uint packed = V2PackPsmColor(outCol, fbPsm);
    if (fbBpp == 2u)
        V2WriteVram16Atomic(fbAddr, packed);
    else
        g_v2Vram[(fbAddr >> 2u) & V2_VRAM_WORD_MASK] =
            (fbPsm == V2_PSM_CT24) ? ((fbWord & 0xFF000000u) | (packed & 0x00FFFFFFu)) : packed;

    if (g_v2ZInfo.w == 0u)
    {
        if (zBpp == 2u) V2WriteVram16Atomic(zAddr, zv);
        else g_v2Vram[(zAddr >> 2u) & V2_VRAM_WORD_MASK] =
            (zPsm == V2_PSM_Z24) ? ((zWord & 0xFF000000u) | (zv & 0x00FFFFFFu)) : zv;
    }
}

void psV2Main(PsV2Input pin)
{
    V2ShadeAndWrite(uint(pin.position.x), uint(pin.position.y),
                    pin.color, pin.st, pin.q, pin.uv, pin.zDs);
}

void psV2InstMain(PsV2InstInput pin)
{
    uint px = uint(pin.position.x);
    uint py = uint(pin.position.y);
    GsV2UavInstance inst = g_v2InstBuf[pin.instIdx];

    float2 p = float2(float(px) + 0.5f, float(py) + 0.5f);
    float2 v0 = inst.vPos[0].xy;
    float2 v1 = inst.vPos[1].xy;
    float2 v2 = inst.vPos[2].xy;

    // 对齐 R6-D1 重心与 1e-4 边容差
    float denom = (v1.y - v2.y) * (v0.x - v2.x) + (v2.x - v1.x) * (v0.y - v2.y);
    if (abs(denom) < 0.001f) discard;
    float winding = (denom < 0.0f) ? -1.0f : 1.0f;
    float invAbsDenom = 1.0f / abs(denom);
    float w0 = (((v1.y - v2.y) * (p.x - v2.x) + (v2.x - v1.x) * (p.y - v2.y)) * winding) * invAbsDenom;
    float w1 = (((v2.y - v0.y) * (p.x - v2.x) + (v0.x - v2.x) * (p.y - v2.y)) * winding) * invAbsDenom;
    float w2 = 1.0f - w0 - w1;
    if (w0 < -1.0e-4f || w1 < -1.0e-4f || w2 < -1.0e-4f) discard;

    float4 cVert = ((g_v2Flags.x & V2_FLAG_IIP) != 0u)
                       ? (inst.vCol[0] * w0 + inst.vCol[1] * w1 + inst.vCol[2] * w2)
                       : inst.vCol[2];
    float2 st = inst.vTex[0].xy * w0 + inst.vTex[1].xy * w1 + inst.vTex[2].xy * w2;
    float2 uv = inst.vTex[0].zw * w0 + inst.vTex[1].zw * w1 + inst.vTex[2].zw * w2;
    float q = inst.vPos[0].z * w0 + inst.vPos[1].z * w1 + inst.vPos[2].z * w2;
    float2 zDs = inst.vZDs[0].xy * w0 + inst.vZDs[1].xy * w1 + inst.vZDs[2].xy * w2;

    V2ShadeAndWrite(px, py, cVert, st, q, uv, zDs);
}