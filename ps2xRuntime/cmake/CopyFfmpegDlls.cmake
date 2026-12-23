if(NOT DEFINED source_dir OR source_dir STREQUAL "")
    message(FATAL_ERROR "CopyFfmpegDlls.cmake requires -Dsource_dir=<ffmpeg bin dir>")
endif()

if(NOT DEFINED dest_dir OR dest_dir STREQUAL "")
    message(FATAL_ERROR "CopyFfmpegDlls.cmake requires -Ddest_dir=<target output dir>")
endif()

if(NOT EXISTS "${source_dir}")
    message(FATAL_ERROR
        "FFmpeg runtime DLL directory does not exist: '${source_dir}'. "
        "Rebuild target 'ffmpeg_external' or disable -DPS2X_ENABLE_FFMPEG=OFF.")
endif()

# 逐一强校验 5 个核心 FFmpeg 运行时 DLL，防止缺失单个库导致运行期 0xc0000135 崩溃
set(required_dll_prefixes
    "avcodec"
    "avformat"
    "avutil"
    "swresample"
    "swscale"
)

set(missing_components "")
foreach(prefix IN LISTS required_dll_prefixes)
    file(GLOB matched_dlls "${source_dir}/${prefix}*.dll")
    if(NOT matched_dlls)
        list(APPEND missing_components "${prefix}-*.dll")
    endif()
endforeach()

if(missing_components)
    string(JOIN ", " missing_str ${missing_components})
    message(FATAL_ERROR
        "Missing required FFmpeg runtime DLL(s) in '${source_dir}': ${missing_str}. "
        "Verify the prebuilt archive extracted completely or configure with -DPS2X_ENABLE_FFMPEG=OFF.")
endif()

# 拷贝全部运行时 DLL（含核心 5 库及可能存在的附属共享库如 openh264/zlib）
file(GLOB ffmpeg_runtime_dlls "${source_dir}/*.dll")
file(MAKE_DIRECTORY "${dest_dir}")

foreach(ffmpeg_runtime_dll IN LISTS ffmpeg_runtime_dlls)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${ffmpeg_runtime_dll}" "${dest_dir}"
        RESULT_VARIABLE copy_result
    )
    if(NOT copy_result EQUAL 0)
        message(FATAL_ERROR "Failed to copy '${ffmpeg_runtime_dll}' to '${dest_dir}'")
    endif()
endforeach()

# 若提供 LGPL 许可声明文件，一并拷贝到 exe 同目录以满足动态链接合规要求
if(DEFINED notice_file AND NOT notice_file STREQUAL "" AND EXISTS "${notice_file}")
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different "${notice_file}" "${dest_dir}"
        RESULT_VARIABLE notice_result
    )
    if(NOT notice_result EQUAL 0)
        message(WARNING "Failed to copy LGPL notice '${notice_file}' to '${dest_dir}'")
    endif()
endif()