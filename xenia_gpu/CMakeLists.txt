# Xenia modules used by the runtime (BSD license, tools/xenia-canary):
#   base, memory + cpu/mmio_handler, ui + ui/d3d12, gpu + gpu/d3d12 (+ their DXBC shaders)
# Emulator-wide dependencies (kernel, cpu::Processor, Emulator, apu) are replaced by the
# adapter headers in runtime/xenia_shims, which come first in the include path.

set(XE_ROOT ${CMAKE_SOURCE_DIR}/tools/xenia-canary)
set(XE_SRC ${XE_ROOT}/src/xenia)
set(XE_TP ${XE_ROOT}/third_party)
set(XE_SHIMS ${CMAKE_SOURCE_DIR}/runtime/xenia_shims)

# ---------------------------------------------------------------------------
# Third-party
# ---------------------------------------------------------------------------
add_library(xe_fmt STATIC ${XE_TP}/fmt/src/format.cc ${XE_TP}/fmt/src/os.cc)
target_include_directories(xe_fmt PUBLIC ${XE_TP}/fmt/include)

add_library(xe_xxhash STATIC ${XE_TP}/xxhash/xxhash.c)
target_include_directories(xe_xxhash PUBLIC ${XE_TP}/xxhash)

add_library(xe_dxbc STATIC ${XE_TP}/dxbc/DXBCChecksum.cpp)
target_include_directories(xe_dxbc PUBLIC ${XE_TP}/dxbc)

add_library(xe_imgui STATIC
    ${XE_TP}/imgui/imgui.cpp ${XE_TP}/imgui/imgui_demo.cpp ${XE_TP}/imgui/imgui_draw.cpp
    ${XE_TP}/imgui/imgui_tables.cpp ${XE_TP}/imgui/imgui_widgets.cpp)
target_include_directories(xe_imgui PUBLIC ${XE_TP}/imgui PRIVATE ${XE_TP}/stb)
target_compile_definitions(xe_imgui PUBLIC IMGUI_DISABLE_DEFAULT_FONT IMGUI_DISABLE_OBSOLETE_FUNCTIONS IMGUI_USE_STB_SPRINTF)

set(HAVE_SYS_UIO_H_01 0)
set(PROJECT_VERSION_MAJOR 1)
set(PROJECT_VERSION_MINOR 2)
set(PROJECT_VERSION_PATCH 2)
configure_file(${XE_TP}/snappy/snappy-stubs-public.h.in ${CMAKE_CURRENT_BINARY_DIR}/snappy/snappy-stubs-public.h)
add_library(xe_snappy STATIC ${XE_TP}/snappy/snappy.cc ${XE_TP}/snappy/snappy-sinksource.cc ${XE_TP}/snappy/snappy-stubs-internal.cc)
target_include_directories(xe_snappy PUBLIC ${XE_TP}/snappy ${CMAKE_CURRENT_BINARY_DIR}/snappy)

foreach(t xe_fmt xe_xxhash xe_dxbc xe_imgui xe_snappy)
    target_compile_options(${t} PRIVATE -w)
endforeach()

# ---------------------------------------------------------------------------
# Xenia sources
# ---------------------------------------------------------------------------
function(xe_sources out dir)
    file(GLOB _all ${dir}/*.cc)
    set(_keep)
    foreach(f ${_all})
        get_filename_component(n ${f} NAME_WE)
        if(n MATCHES "(_main|_test|_demo)$" OR n MATCHES "_(posix|linux|gnulinux|x11|gtk|android|mac|arm64)$")
            continue()
        endif()
        list(APPEND _keep ${f})
    endforeach()
    set(${out} ${_keep} PARENT_SCOPE)
endfunction()

xe_sources(XE_BASE_SRCS ${XE_SRC}/base)
list(FILTER XE_BASE_SRCS EXCLUDE REGEX "(console_app_main|main_init|main_win|console_win)")
xe_sources(XE_UI_SRCS ${XE_SRC}/ui)
list(FILTER XE_UI_SRCS EXCLUDE REGEX "windowed_app_main")
xe_sources(XE_UI_D3D12_SRCS ${XE_SRC}/ui/d3d12)
xe_sources(XE_GPU_SRCS ${XE_SRC}/gpu)
list(FILTER XE_GPU_SRCS EXCLUDE REGEX "(spirv_|trace_viewer|trace_dump|graphics_system\\.cc)")
xe_sources(XE_GPU_D3D12_SRCS ${XE_SRC}/gpu/d3d12)
list(FILTER XE_GPU_D3D12_SRCS EXCLUDE REGEX "(trace_viewer|trace_dump)")

add_library(xenia_gpu STATIC
    ${XE_BASE_SRCS}
    ${XE_SRC}/memory.cc
    ${XE_SRC}/cpu/mmio_handler.cc
    ${XE_UI_SRCS}
    ${XE_UI_D3D12_SRCS}
    ${XE_GPU_SRCS}
    ${XE_GPU_D3D12_SRCS}
)

target_include_directories(xenia_gpu BEFORE PUBLIC ${XE_SHIMS})
target_include_directories(xenia_gpu PUBLIC
    ${XE_ROOT} ${XE_ROOT}/src ${XE_TP}
    ${CMAKE_CURRENT_BINARY_DIR}
)
target_compile_definitions(xenia_gpu PUBLIC
    _CRT_NONSTDC_NO_DEPRECATE _CRT_SECURE_NO_WARNINGS WIN32 _WIN64=1 _AMD64=1 UNICODE _UNICODE
    VULKAN_HPP_NO_TO_STRING USE_CPP17 _LIB NDEBUG _NO_DEBUG_HEAP=1
    XE_OPTION_PROFILING=0 XE_OPTION_PROFILING_UI=0
    _mm_cvtsi64x_si128=_mm_cvtsi64_si128  # MSVC-only alias
)
target_compile_options(xenia_gpu PRIVATE /utf-8 /arch:AVX -w)
target_link_libraries(xenia_gpu PUBLIC xe_fmt xe_xxhash xe_dxbc xe_imgui xe_snappy
    ntdll ws2_32 xinput comctl32 shcore shlwapi dxguid bcrypt dwmapi dxgi winmm d3d12)

# ---------------------------------------------------------------------------
# Internal DXBC shaders (compiled with fxc via Xenia's script into bytecode headers)
# ---------------------------------------------------------------------------
find_program(XE_FXC fxc PATHS "C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64" REQUIRED)
function(xe_dxbc_shaders target shader_dir)
    file(GLOB _sources ${shader_dir}/*.xesl ${shader_dir}/*.hlsl)
    set(_out_dir ${shader_dir}/bytecode/d3d12_5_1)
    set(_outputs)
    foreach(src ${_sources})
        get_filename_component(_name ${src} NAME)
        string(REGEX REPLACE "\\.[^.]+$" "" _base ${_name})
        string(REPLACE "." "_" _id ${_base})
        string(LENGTH ${_id} _len)
        math(EXPR _s "${_len} - 2")
        string(SUBSTRING ${_id} ${_s} 2 _stage)
        if(NOT _stage MATCHES "^(vs|hs|ds|gs|ps|cs)$")
            continue()
        endif()
        set(_out ${_out_dir}/${_id}.h)
        add_custom_command(OUTPUT ${_out}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${_out_dir}
            COMMAND ${CMAKE_COMMAND} -E env "PATH=${CMAKE_CURRENT_SOURCE_DIR}/../tools/fxcbin;$ENV{PATH}"
                    ${Python3_EXECUTABLE} ${XE_ROOT}/tools/build/compile_shader_dxbc.py ${src} ${_out}
            DEPENDS ${src}
            COMMENT "fxc ${_name}")
        list(APPEND _outputs ${_out})
    endforeach()
    add_custom_target(${target}-shaders DEPENDS ${_outputs})
    add_dependencies(xenia_gpu ${target}-shaders)
endfunction()
xe_dxbc_shaders(xe_gpu ${XE_SRC}/gpu/shaders)
xe_dxbc_shaders(xe_ui ${XE_SRC}/ui/shaders)
