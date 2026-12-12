set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(CMAKE_C_COMPILER "${CMAKE_CURRENT_LIST_DIR}/zig-cc-aarch64.sh")
set(CMAKE_CXX_COMPILER "${CMAKE_CURRENT_LIST_DIR}/zig-cxx-aarch64.sh")
set(CMAKE_EXE_LINKER_FLAGS_INIT "-static")

# The macOS archive tools cannot index Linux ELF objects; use Zig's LLVM tools.
find_program(DOT_STATION_ZIG zig REQUIRED)
foreach(language C CXX)
    set(CMAKE_${language}_ARCHIVE_CREATE "\"${DOT_STATION_ZIG}\" ar qc <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_${language}_ARCHIVE_APPEND "\"${DOT_STATION_ZIG}\" ar q <TARGET> <LINK_FLAGS> <OBJECTS>")
    set(CMAKE_${language}_ARCHIVE_FINISH "\"${DOT_STATION_ZIG}\" ranlib <TARGET>")
endforeach()
