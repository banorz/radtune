cmake_minimum_required(VERSION 3.10)

# Single source of truth for the version. Passed to the code as RADTUNE_VERSION
# so the banner and --usage text can never drift from the released tag again.
project(RadTune VERSION 1.6.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Sources are UTF-8. Without this MSVC reads them in the system code page, so a
# literal like L"°C" showed up as "Â°C" in the GUI. C/C++ only: rc.exe would
# reject the flag.
if(MSVC)
    add_compile_options("$<$<COMPILE_LANGUAGE:C,CXX>:/utf-8>")
endif()

# Paths to ADLX SDK
set(ADLX_SDK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/adlx_sdk")
set(ADLX_INCLUDE_DIR "${ADLX_SDK_DIR}/SDK/Include")

# Sources
set(SOURCES
    src/main.cpp
    src/ADLXHelper.cpp
    src/WinAPIs.cpp
    src/ProfileParser.cpp
    src/Scheduler.cpp
)

# Header files for better IDE integration
set(HEADERS
    src/ADLXHelper.h
    src/ProfileParser.h
    src/Scheduler.h
)

add_executable(RadTune ${SOURCES} ${HEADERS})

target_compile_definitions(RadTune PRIVATE RADTUNE_VERSION="${PROJECT_VERSION}")

# Include directories
target_include_directories(RadTune PRIVATE 
    "${ADLX_INCLUDE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

# Link libraries
if(WIN32)
    target_link_libraries(RadTune PRIVATE User32)
endif()

# ---------------------------------------------------------------------------
# RadTuneGUI - native Win32 frontend that shells out to RadTune.exe.
# Independent of ADLX (does not include or link the SDK); builds standalone.
# ---------------------------------------------------------------------------
if(WIN32)
    add_executable(RadTuneGUI WIN32
        gui/RadTuneGui.cpp
        gui/RadTuneGui.rc
    )
    target_link_libraries(RadTuneGUI PRIVATE
        User32 Gdi32 Comctl32 Comdlg32 Shell32
    )
    # We embed our own manifest (elevation + Common Controls v6) via the .rc.
    # Stop the linker from also generating one, otherwise the two collide.
    if(MSVC)
        set_target_properties(RadTuneGUI PROPERTIES LINK_FLAGS "/MANIFEST:NO")
    endif()

    # RadTuneTask - windowless launcher the scheduled task runs, so a logon or
    # startup task doesn't flash a console window (RadTune.exe is a console
    # program). Runs RadTune.exe hidden and returns its exit code. No ADLX.
    add_executable(RadTuneTask WIN32 src/TaskLauncher.cpp)

    # RadTuneWatch - the watchdog "-schedule watchdog" runs at logon: applies the
    # scheduled command, then sits in the notification area and re-applies the
    # GPU part when the driver resets the tuning. Shells out to RadTune.exe like
    # the GUI does. No ADLX.
    add_executable(RadTuneWatch WIN32
        src/Watchdog.cpp
        gui/RadTuneWatch.rc
    )
    target_link_libraries(RadTuneWatch PRIVATE User32 Shell32 Advapi32)
endif()
