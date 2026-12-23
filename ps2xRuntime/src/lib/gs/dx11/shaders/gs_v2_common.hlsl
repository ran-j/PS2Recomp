// File: ps2xRuntime/src/lib/gs/dx11/shaders/gs_v2_common.hlsl
// Target: SM5.0 (vs_5_0 / ps_5_0), FL11_0/11_1 (HD 4400 兼容：零 fp64、零 ROV)
// V2 独立公共头：48B 顶点 + 80B b0 + 64B b1 + t0..t3/u0 隔离槽位

static const uint V2_PSM_CT32  = 0u;
static const uint V2_PSM_CT24  = 1u;
static const uint V2_PSM_CT16  = 2u;
static const uint V2_PSM_CT16S = 10u;
static const uint V2_PSM_T8    = 19u;
static const uint V2_PSM_T4    = 20u;
static const uint V2_PSM_T8H   = 27u;
static const uint V2_PSM_T4HL  = 36u;
static const uint V2_PSM_T4HH  = 44u;
static const uint V2_PSM_Z32   = 48u;
static const uint V2_PSM_Z24   = 49u;
static const uint V2_PSM_Z16   = 50u;
static const uint V2_PSM_Z16S  = 58u;

static const uint V2_VRAM_BYTES     = 4194304u; // 4 MiB PS2 GS VRAM
static const uint V2_VRAM_WORD_MASK = 1048575u; // (4 MiB / 4) - 1

// g_v2Flags.x 位定义（与 C++ GSDx11BatchCbV2::flags[0] 逐位一致）
static const uint V2_FLAG_ABE           = 1u << 0u;
static const uint V2_FLAG_IIP           = 1u << 1u;
static const uint V2_FLAG_TME           = 1u << 2u;
static const uint V2_FLAG_FGE           = 1u << 3u;
static const uint V2_FLAG_AEM           = 1u << 4u;
static const uint V2_FLAG_LINEAR        = 1u << 5u;
static const uint V2_FLAG_FST           = 1u << 6u;
static const uint V2_FLAG_EDGE_COVERAGE = 1u << 7u;
static const uint V2_FLAG_TEX_SWIZZLE   = 1u << 8u;
static const uint V2_FLAG_SWIZZLE_C16   = 1u << 9u;
static const uint V2_FLAG_SWIZZLE_Z32   = 1u << 10u;

// g_v2Flags.z 子标志
static const uint V2_CLUT_CSM2       = 1u << 0u;
static const uint V2_CLUT_USE_IDXTEX = 1u << 1u;

// 80B 严格 16B 对齐批常量缓冲（b0）
cbuffer GsV2BatchCB : register(b0)
{
    uint4 g_v2FbInfo;     // x=fbpBlocks(fbp<<5), y=fbw(64px), z=fbPsm, w=fbmsk
    uint4 g_v2ZInfo;      // x=zbpBlocks(zbp<<5), y=zPsm, z=ztst(0..3), w=zmask(0写/1禁写)
    uint4 g_v2Scissor;    // x=x0, y=y0, z=x1, w=y1
    uint4 g_v2AlphaState; // x=a|b<<2|c<<4|d<<6, y=fix, z=ta0|ta1<<8, w=tcc|(tfx<<8)
    uint4 g_v2Flags;      // x=V2_FLAG_*, y=clutSlot, z=V2_CLUT_*, w=baseInstanceOffset
};

// 64B 严格 16B 对齐纹理常量缓冲（b1）
cbuffer GsV2TexSampleCB : register(b1)
{
    uint4 g_v2TexInfo;    // x=tbp0Blocks, y=tbw, z=texPsm, w=texFlags
    uint4 g_v2TexSize;    // x=texW, y=texH, z=tw, w=th
    uint4 g_v2TexClut;    // x=cbp, y=cpsm, z=cou, w=csa
    uint4 g_v2TexClamp;   // x=wms|(wmt<<2), y=minu|(maxu<<16), z=minv|(maxv<<16), w=tex1.mmin
};

// UAV 实例化盒数据结构（208B，16B 对齐，仅 useBatcherV2UavInst=1 使用）
struct GsV2UavInstance
{
    uint4  bbox;          // minX, minY, maxX, maxY
    float4 vPos[3];       // xy=屏幕坐标, z=q, w=fog
    float4 vCol[3];       // rgba (0..255)
    float4 vTex[3];       // xy=st, zw=uv
    float4 vZDs[3];       // xy=zDs(hi,lo), zw=0
};

RWStructuredBuffer<uint>            g_v2Vram     : register(u0);
Texture2D<uint>                     g_v2ClutTex  : register(t0); // 512 x clutSlots R32_UINT
StructuredBuffer<uint>              g_v2VramRead : register(t1); // 4 MiB 只读 VRAM 镜像
Texture2D<uint>                     g_v2IdxTex   : register(t2); // 可选 R8_UINT 索引纹理回退
StructuredBuffer<GsV2UavInstance>   g_v2InstBuf  : register(t3); // 实例化盒缓冲

// 48B 顶点输入（与 C++ GSDx11BatchVertexV2 逐字节一致）
struct VsV2Input
{
    float2 pos       : POSITION;
    float2 zDs       : TEXCOORD0;
    float4 color     : COLOR0;     // R8G8B8A8_UNORM -> 0..1
    float  fog       : TEXCOORD1;
    float2 st        : TEXCOORD2;
    float  q         : TEXCOORD3;
    uint   primFlags : TEXCOORD4;
    float2 uv        : TEXCOORD5;
};

struct PsV2Input
{
    float4 position  : SV_Position;
    float4 color     : COLOR0;     // 0..255（VS 侧乘 255，减少 PS 乘法）
    float2 st        : TEXCOORD0;
    float  q         : TEXCOORD1;
    noperspective float2 uv : TEXCOORD2; // FST 非透视插值
    float  fog       : TEXCOORD3;
    float2 zDs       : TEXCOORD4;
};

struct PsV2InstInput
{
    float4 position        : SV_Position;
    nointerpolation uint instIdx : TEXCOORD0; // 绝对实例索引 = baseInstanceOffset + SV_InstanceID
};

// --- PSM 与打包辅助 ---
bool V2IsPsm16(uint psm)
{
    return psm == V2_PSM_CT16 || psm == V2_PSM_CT16S || psm == V2_PSM_Z16 || psm == V2_PSM_Z16S;
}

bool V2IsIndexedPsm(uint psm)
{
    return psm == V2_PSM_T8 || psm == V2_PSM_T4 || psm == V2_PSM_T8H ||
           psm == V2_PSM_T4HL || psm == V2_PSM_T4HH;
}

bool V2IsT4Family(uint psm)
{
    return psm == V2_PSM_T4 || psm == V2_PSM_T4HL || psm == V2_PSM_T4HH;
}

uint V2PackPsmColor(uint4 rgba, uint psm)
{
    if (psm == V2_PSM_CT16 || psm == V2_PSM_CT16S)
    {
        uint r5 = (rgba.r >> 3u) & 0x1Fu;
        uint g5 = (rgba.g >> 3u) & 0x1Fu;
        uint b5 = (rgba.b >> 3u) & 0x1Fu;
        uint a1 = (rgba.a >= 0x80u) ? 1u : 0u;
        return r5 | (g5 << 5u) | (b5 << 10u) | (a1 << 15u);
    }
    return (rgba.r & 0xFFu) | ((rgba.g & 0xFFu) << 8u) |
           ((rgba.b & 0xFFu) << 16u) | ((rgba.a & 0xFFu) << 24u);
}

uint4 V2UnpackPsmColor(uint raw, uint psm)
{
    if (psm == V2_PSM_CT16 || psm == V2_PSM_CT16S)
    {
        uint a = ((raw >> 15u) & 1u) != 0u
                     ? ((g_v2AlphaState.z >> 8u) & 0xFFu)
                     : (g_v2AlphaState.z & 0xFFu);
        return uint4((raw & 0x1Fu) << 3u, ((raw >> 5u) & 0x1Fu) << 3u, ((raw >> 10u) & 0x1Fu) << 3u, a);
    }
    uint a = (psm == V2_PSM_CT24) ? (g_v2AlphaState.z & 0xFFu) : ((raw >> 24u) & 0xFFu);
    return uint4(raw & 0xFFu, (raw >> 8u) & 0xFFu, (raw >> 16u) & 0xFFu, a);
}

// --- PS2 GSMem Swizzle 表（与 ps2_gs_memory.cpp / ps2_gs_psm*.h 逐 bit 对齐） ---
static const uint kV2BlockC32[4][8] = {
    {  0u,  1u,  4u,  5u, 16u, 17u, 20u, 21u },
    {  2u,  3u,  6u,  7u, 18u, 19u, 22u, 23u },
    {  8u,  9u, 12u, 13u, 24u, 25u, 28u, 29u },
    { 10u, 11u, 14u, 15u, 26u, 27u, 30u, 31u }
};
static const uint kV2BlockZ32[4][8] = {
    { 24u, 25u, 28u, 29u,  8u,  9u, 12u, 13u },
    { 26u, 27u, 30u, 31u, 10u, 11u, 14u, 15u },
    { 16u, 17u, 20u, 21u,  0u,  1u,  4u,  5u },
    { 18u, 19u, 22u, 23u,  2u,  3u,  6u,  7u }
};
static const uint kV2Col32[8][8] = {
    {  0u,  1u,  4u,  5u,  8u,  9u, 12u, 13u },
    {  2u,  3u,  6u,  7u, 10u, 11u, 14u, 15u },
    { 16u, 17u, 20u, 21u, 24u, 25u, 28u, 29u },
    { 18u, 19u, 22u, 23u, 26u, 27u, 30u, 31u },
    { 32u, 33u, 36u, 37u, 40u, 41u, 44u, 45u },
    { 34u, 35u, 38u, 39u, 42u, 43u, 46u, 47u },
    { 48u, 49u, 52u, 53u, 56u, 57u, 60u, 61u },
    { 50u, 51u, 54u, 55u, 58u, 59u, 62u, 63u }
};
static const uint kV2BlockC16[8][4] = {
    {  0u,  2u,  8u, 10u }, {  1u,  3u,  9u, 11u },
    {  4u,  6u, 12u, 14u }, {  5u,  7u, 13u, 15u },
    { 16u, 18u, 24u, 26u }, { 17u, 19u, 25u, 27u },
    { 20u, 22u, 28u, 30u }, { 21u, 23u, 29u, 31u }
};
static const uint kV2BlockC16S[8][4] = {
    {  0u,  2u, 16u, 18u }, {  1u,  3u, 17u, 19u },
    {  8u, 10u, 24u, 26u }, {  9u, 11u, 25u, 27u },
    {  4u,  6u, 20u, 22u }, {  5u,  7u, 21u, 23u },
    { 12u, 14u, 28u, 30u }, { 13u, 15u, 29u, 31u }
};
static const uint kV2Col16[2][16] = {
    { 0u, 2u, 8u, 10u, 16u, 18u, 24u, 26u, 1u, 3u, 9u, 11u, 17u, 19u, 25u, 27u },
    { 4u, 6u, 12u, 14u, 20u, 22u, 28u, 30u, 5u, 7u, 13u, 15u, 21u, 23u, 29u, 31u }
};

uint V2AddrLinearBytes(uint baseBlocks, uint bw64, uint x, uint y, uint bpp)
{
    uint stride = max(bw64, 1u) * 64u;
    return (baseBlocks * 256u + (y * stride + x) * bpp) & (V2_VRAM_BYTES - 1u);
}
// 32-bit 颜色/深度 swizzle（显式 pagesPerRow = max(1u, bw64)，对齐 ps2_gs_psmct32.h / psmz32.h）
uint V2Addr32Swizzle(uint baseBlocks, uint bw64, uint x, uint y, bool isDepth)
{
    uint pagesPerRow = max(1u, bw64);
    uint page = (baseBlocks >> 5u) + (y >> 5u) * pagesPerRow + (x >> 6u);
    uint blk = (baseBlocks & 31u) + (isDepth ? kV2BlockZ32[(y >> 3u) & 3u][(x >> 3u) & 7u]
                                             : kV2BlockC32[(y >> 3u) & 3u][(x >> 3u) & 7u]);
    uint col = kV2Col32[y & 7u][x & 7u];
    uint pixelAddr = (page << 11u) + (blk << 6u) + col;
    return (pixelAddr << 2u) & (V2_VRAM_BYTES - 4u);
}

// 16-bit 颜色 swizzle（pagesPerRow = max(1u, bw64)，对齐 ps2_gs_psmct16.h / psmct16s.h）
uint V2Addr16Swizzle(uint baseBlocks, uint bw64, uint x, uint y, bool is16S)
{
    uint pagesPerRow = max(1u, bw64);
    uint page = (baseBlocks >> 5u) + (y >> 6u) * pagesPerRow + (x >> 6u);
    uint blk = (baseBlocks & 31u) + (is16S ? kV2BlockC16S[(y >> 3u) & 7u][(x >> 4u) & 3u]
                                           : kV2BlockC16[(y >> 3u) & 7u][(x >> 4u) & 3u]);
    uint col = ((y >> 1u) & 3u) * 32u + kV2Col16[y & 1u][x & 15u];
    uint pixelAddr = (page << 12u) + (blk << 7u) + col;
    return (pixelAddr << 1u) & (V2_VRAM_BYTES - 2u);
}

// T8 块内列序闭式映射（16x16 块分 4 列，每列 16x4 像素 = 64B）
uint V2SwizzleCol8(uint x, uint y)
{
    uint col = (y >> 2u) & 3u;
    uint ry  = y & 3u;
    uint rx  = x ^ ((col & 1u) << 2u); // 奇数列翻转 bit2，对齐 ps2_gs_psmt8.h
    uint byteInCol = ((ry & 2u) << 4u) | ((rx & 8u) << 1u) | ((ry & 1u) << 3u) |
                     ((rx & 2u) << 1u) | ((rx & 4u) >> 1u) | (rx & 1u);
    return (col << 6u) + byteInCol;
}

// T8 字节地址（修复 tbw<2 时 bw>>1==0 跨页行回绕：pagesPerRow = max(1u, bw64 >> 1u)）
uint V2AddrT8Swizzle(uint baseBlocks, uint bw64, uint x, uint y)
{
    uint pagesPerRow = max(1u, bw64 >> 1u);
    uint page = (baseBlocks >> 5u) + (y >> 6u) * pagesPerRow + (x >> 7u);
    uint blk = (baseBlocks & 31u) + kV2BlockC32[(y >> 4u) & 3u][(x >> 4u) & 7u];
    uint col = V2SwizzleCol8(x & 15u, y & 15u);
    return ((page << 13u) + (blk << 8u) + col) & (V2_VRAM_BYTES - 1u);
}

// T4 块内列序闭式映射（32x16 块分 4 列，每列 32x4 像素 = 128 nibbles）
uint V2SwizzleCol4(uint x, uint y)
{
    uint col = (y >> 2u) & 3u;
    uint ry  = y & 3u;
    uint rx  = x ^ ((col & 1u) << 3u); // 奇数列翻转 bit3，对齐 ps2_gs_psmt4.h
    uint nibInCol = ((ry & 2u) << 5u) | ((rx & 16u) << 1u) | ((ry & 1u) << 4u) |
                    ((rx & 4u) << 1u) | ((rx & 8u) >> 1u) | (rx & 3u);
    return (col << 7u) + nibInCol;
}

// T4 像素（nibble）地址（修复 tbw<2：pagesPerRow = max(1u, bw64 >> 1u)）
uint V2AddrT4PixelSwizzle(uint baseBlocks, uint bw64, uint x, uint y)
{
    uint pagesPerRow = max(1u, bw64 >> 1u);
    uint page = (baseBlocks >> 5u) + (y >> 7u) * pagesPerRow + (x >> 7u);
    uint blk = (baseBlocks & 31u) + kV2BlockC16[(y >> 4u) & 7u][(x >> 5u) & 3u];
    uint col = V2SwizzleCol4(x & 31u, y & 15u);
    return (page << 14u) + (blk << 9u) + col;
}

// 颜色缓冲地址分派（与 R6-D3 FLAG_SWIZZLE_C16 口径一致）
uint V2AddrColorBytes(uint baseBlocks, uint bw64, uint x, uint y, uint fbPsm, uint flags)
{
    if (fbPsm == V2_PSM_CT16)
        return ((flags & V2_FLAG_SWIZZLE_C16) != 0u) ? V2Addr16Swizzle(baseBlocks, bw64, x, y, false)
                                                     : V2AddrLinearBytes(baseBlocks, bw64, x, y, 2u);
    if (fbPsm == V2_PSM_CT16S)
        return ((flags & V2_FLAG_SWIZZLE_C16) != 0u) ? V2Addr16Swizzle(baseBlocks, bw64, x, y, true)
                                                     : V2AddrLinearBytes(baseBlocks, bw64, x, y, 2u);
    return V2Addr32Swizzle(baseBlocks, bw64, x, y, false);
}

// 深度缓冲地址分派（与 R6-D3 FLAG_SWIZZLE_Z32 口径一致）
uint V2AddrZBytes(uint baseBlocks, uint bw64, uint x, uint y, uint zPsm, uint flags)
{
    if ((zPsm == V2_PSM_Z32 || zPsm == V2_PSM_Z24) && ((flags & V2_FLAG_SWIZZLE_Z32) != 0u))
        return V2Addr32Swizzle(baseBlocks, bw64, x, y, true);
    return V2AddrLinearBytes(baseBlocks, bw64, x, y, V2IsPsm16(zPsm) ? 2u : 4u);
}

uint V2ReadVram16(uint byteAddr)
{
    uint wordVal = g_v2Vram[(byteAddr >> 2u) & V2_VRAM_WORD_MASK];
    uint shift = (byteAddr & 2u) * 8u;
    return (wordVal >> shift) & 0xFFFFu;
}

void V2WriteVram16Atomic(uint byteAddr, uint val16)
{
    uint wordIdx = (byteAddr >> 2u) & V2_VRAM_WORD_MASK;
    uint shift = (byteAddr & 2u) * 8u;
    uint clearMask = ~(0xFFFFu << shift);
    uint prevVal = 0u;
    InterlockedAnd(g_v2Vram[wordIdx], clearMask, prevVal);
    InterlockedOr(g_v2Vram[wordIdx], (val16 & 0xFFFFu) << shift, prevVal);
}

// 纹理寻址裁剪：0=REPEAT, 1=CLAMP, 2=REGION_CLAMP, 3=REGION_REPEAT
uint V2ClampWrapAxis(int coord, uint dim, uint mode, uint minVal, uint maxVal)
{
    if (dim == 0u) return 0u;
    if (mode == 1u) return uint(clamp(coord, 0, int(dim) - 1));
    if (mode == 2u) return uint(clamp(coord, int(minVal), int(maxVal))) % dim;
    if (mode == 3u) return ((uint(coord) & minVal) | maxVal) % dim;
    return uint(coord) % dim;
}

uint2 V2ClampWrap(int2 coord, uint2 dim)
{
    uint wms = g_v2TexClamp.x & 3u;
    uint wmt = (g_v2TexClamp.x >> 2u) & 3u;
    uint minu = g_v2TexClamp.y & 0xFFFFu;
    uint maxu = (g_v2TexClamp.y >> 16u) & 0xFFFFu;
    uint minv = g_v2TexClamp.z & 0xFFFFu;
    uint maxv = (g_v2TexClamp.z >> 16u) & 0xFFFFu;
    return uint2(V2ClampWrapAxis(coord.x, dim.x, wms, minu, maxu),
                 V2ClampWrapAxis(coord.y, dim.y, wmt, minv, maxv));
}