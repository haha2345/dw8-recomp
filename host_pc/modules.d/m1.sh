# host_pc/modules.d/m1.sh
# Milestone M1 additional runtime sources & ARM64 -ffixed-x28 ABI definition.

MOD_C_SOURCES+=(
    "runtime/win32/seh_unwinder.c"
)

if [[ "$(uname -m)" == "aarch64" || "$(uname -m)" == "arm64" ]]; then
    MOD_CFLAGS="${MOD_CFLAGS} -DDW8_USE_FIXED_X28=1"
    MOD_CXXFLAGS="${MOD_CXXFLAGS} -DDW8_USE_FIXED_X28=1"
fi
