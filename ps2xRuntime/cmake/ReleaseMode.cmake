include(CheckIPOSupported)

# 从环境变量读取 PS2X_FAST_ITER 默认值（显式 -DPS2X_FAST_ITER=... 优先于环境变量）
set(_ps2x_fast_iter_default OFF)
if(DEFINED ENV{PS2X_FAST_ITER})
    string(TOUPPER "$ENV{PS2X_FAST_ITER}" _ps2x_fast_iter_env)
    if(_ps2x_fast_iter_env STREQUAL "1" OR _ps2x_fast_iter_env STREQUAL "ON" OR
       _ps2x_fast_iter_env STREQUAL "TRUE" OR _ps2x_fast_iter_env STREQUAL "YES")
        set(_ps2x_fast_iter_default ON)
    endif()
endif()

# 默认 OFF，发布基线不受影响；ON 时关闭 /GL、/LTCG 与 IPO，保留 /O2、/Ob2、/fp:precise 与 CPU 基线
option(PS2X_FAST_ITER "Disable LTO (/GL, /LTCG, IPO) in Release builds for fast iteration and sccache" ${_ps2x_fast_iter_default})
option(PS2X_ENABLE_LTO "Link Release targets with interprocedural optimization" ON)

# Fast math: OFF keeps /fp:precise so VU1/EE FP results stay bit-exact (FMA fusion can
# diverge after ~80 boots). ON switches to /fp:fast for graphics-friendly but less precise math.
# NOTE: MSVC /fp:precise already disables cross-expression FMA contraction; if the Release build
# is ever switched to clang-cl, append `-ffp-contract=off` to keep the same precision guarantee.
option(PS2X_FAST_MATH "Enable /fp:fast in Release builds (may break VU1 bit-exact FP)" OFF)

# CPU baseline:
#   sse2  -> 不传 /arch，保持 x64 默认 SSE2 基线（最老机器可跑，无 AVX 要求）
#   avx   -> /arch:AVX（AVX1；不含 AVX2，Sandy Bridge/AVX1 机器可跑）
#   avx2  -> /arch:AVX2（x86-64-v3，Haswell 及以后；老 CPU 会 SIGILL）
# PS2X_AVX2=ON 是历史兼容开关，等价于 PS2X_CPU_BASELINE=avx2。
option(PS2X_AVX2 "Enable /arch:AVX2 (x86-64-v3) in Release builds" OFF)
set(PS2X_CPU_BASELINE "avx" CACHE STRING "Release CPU baseline: sse2 | avx | avx2")
set_property(CACHE PS2X_CPU_BASELINE PROPERTY STRINGS sse2 avx avx2)

check_ipo_supported(RESULT IPO_SUPPORTED OUTPUT IPO_ERROR)

function(EnableFastReleaseMode TargetName)
    # 统一门控 LTO：PS2X_FAST_ITER=ON 或 PS2X_ENABLE_LTO=OFF 均彻底移除 /GL + /LTCG + IPO
    set(_ps2x_use_lto OFF)
    if(PS2X_ENABLE_LTO AND NOT PS2X_FAST_ITER)
        set(_ps2x_use_lto ON)
    endif()

    message("> Enabling optimization for: ${TargetName} (LTO=${_ps2x_use_lto}, FAST_ITER=${PS2X_FAST_ITER})")
    if(MSVC)
        if(PS2X_FAST_MATH)
            set(_ps2x_fp_flag "/fp:fast")
        else()
            set(_ps2x_fp_flag "/fp:precise")
        endif()

        if(PS2X_AVX2 OR PS2X_CPU_BASELINE STREQUAL "avx2")
            set(_ps2x_arch_flag "/arch:AVX2")
        elseif(PS2X_CPU_BASELINE STREQUAL "avx")
            set(_ps2x_arch_flag "/arch:AVX")
        else()
            set(_ps2x_arch_flag "")
        endif()

        set(_ps2x_rel_opts
            /O2 # speed
            /Ob2 # inline aggressively
            /Oi # intrinsics
            /Gy # function-level linking
            /Gw # global data in COMDAT
            /GF # string pooling
            /Zc:inline # remove unreferenced inline
            /DNDEBUG
            /GS- # Disable Buffer Security Check (faster)
            ${_ps2x_fp_flag}
        )
        # 仅在启用 LTO 时附加 /GL，避免阻断 sccache
        if(_ps2x_use_lto)
            list(APPEND _ps2x_rel_opts /GL)
        endif()
        if(NOT _ps2x_arch_flag STREQUAL "")
            list(APPEND _ps2x_rel_opts ${_ps2x_arch_flag})
        endif()
        if(MSVC)
            list(APPEND _ps2x_rel_opts /Qspectre-) # Disable Spectre mitigations (faster), cl.exe only
        endif()

        target_compile_options(${TargetName} PRIVATE
            $<$<CONFIG:Release>:${_ps2x_rel_opts}>
        )

        if(TARGET ${TargetName})
            set(_ps2x_link_opts
                /OPT:REF # remove unreferenced
                /OPT:ICF # fold identical COMDAT
            )
            if(_ps2x_use_lto)
                list(APPEND _ps2x_link_opts /LTCG)
            endif()
            target_link_options(${TargetName} PRIVATE
                $<$<CONFIG:Release>:${_ps2x_link_opts}>
            )
        endif()
    endif()

    # ThinLTO over thousands of generated functions needs many GB per link; iteration builds turn it off.
    if(NOT _ps2x_use_lto)
        return()
    endif()

    if(IPO_SUPPORTED)
        set_property(TARGET ${TargetName} PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
    else()
        message(WARNING "Interprocedural optimization not supported: ${IPO_ERROR}")
    endif()
endfunction()
