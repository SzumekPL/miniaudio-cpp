cmake_minimum_required(VERSION 3.24)
project(miniaudio_cpp LANGUAGES C CXX)

include(FetchContent)
# SOURCE_SUBDIR points nowhere on purpose: we need only miniaudio.c and miniaudio.h. Its CMake project also looks for
# SDL2, Vorbis and Opus on the machine, builds the extra nodes and always installs itself.
FetchContent_Declare(miniaudio
    GIT_REPOSITORY https://github.com/mackron/miniaudio.git
    GIT_TAG        0.11.26 # .github/upstream-check.sh reads and bumps this line
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none
)

# C++17 stand-ins for std::expected and std::span (header-only; the header picks std:: when it can).
# SOURCE_SUBDIR points nowhere on purpose: we only need their headers, not their CMake projects.
FetchContent_Declare(tl_expected
    GIT_REPOSITORY https://github.com/TartanLlama/expected.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_Declare(span_lite
    GIT_REPOSITORY https://github.com/martinmoene/span-lite.git
    GIT_TAG        v0.11.0
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  none)
FetchContent_MakeAvailable(miniaudio tl_expected span_lite)

include(GNUInstallDirs)
find_package(Threads REQUIRED)
add_library(miniaudio STATIC ${miniaudio_SOURCE_DIR}/miniaudio.c)
target_include_directories(miniaudio PUBLIC
    $<BUILD_INTERFACE:${miniaudio_SOURCE_DIR}>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/miniaudio_cpp>)
# It loads the sound system's own libraries (ALSA, PulseAudio, WASAPI...) at run time: none is needed to build.
target_link_libraries(miniaudio PUBLIC Threads::Threads ${CMAKE_DL_LIBS} $<$<BOOL:${UNIX}>:m>)

add_library(miniaudio_cpp INTERFACE)
add_library(miniaudio_cpp::miniaudio_cpp ALIAS miniaudio_cpp) # same name as after find_package
target_include_directories(miniaudio_cpp INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${tl_expected_SOURCE_DIR}/include>
    $<BUILD_INTERFACE:${span_lite_SOURCE_DIR}/include>
    # miniaudio_cpp/ first: our miniaudio.h and stand-ins win over other copies in the same prefix
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/miniaudio_cpp>
    $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)
target_link_libraries(miniaudio_cpp INTERFACE miniaudio)
target_compile_features(miniaudio_cpp INTERFACE cxx_std_17)

# cmake --install, then find_package(miniaudio_cpp CONFIG) + miniaudio_cpp::miniaudio_cpp.
install(FILES include/miniaudio.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
# miniaudio.h, the library and the stand-ins in subdirectories, so they never overwrite another
# package's copy of the same files.
install(FILES ${miniaudio_SOURCE_DIR}/miniaudio.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/miniaudio_cpp)
install(FILES ${tl_expected_SOURCE_DIR}/include/tl/expected.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/miniaudio_cpp/tl)
install(FILES ${span_lite_SOURCE_DIR}/include/nonstd/span.hpp DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/miniaudio_cpp/nonstd)
install(TARGETS miniaudio_cpp miniaudio EXPORT miniaudio_cpp-targets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}/miniaudio_cpp)
install(EXPORT miniaudio_cpp-targets NAMESPACE miniaudio_cpp:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/miniaudio_cpp)
install(FILES cmake/miniaudio_cpp-config.cmake DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/miniaudio_cpp)

enable_testing()
add_executable(miniaudio_test test/miniaudio_test.cpp)
target_link_libraries(miniaudio_test PRIVATE miniaudio_cpp)
add_test(NAME miniaudio_test COMMAND miniaudio_test)
