# cmake/m1_sources.cmake
# Milestone M1 additional runtime sources & ARM64 -ffixed-x28 ABI definition.

list(APPEND DW8_MOD_RUNTIME_SOURCES
    "${DW8_REPO_ROOT}/runtime/win32/seh_unwinder.c"
)

if(ANDROID OR CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$")
    list(APPEND DW8_MOD_COMPILE_DEFS
        DW8_USE_FIXED_X28=1
    )
endif()
