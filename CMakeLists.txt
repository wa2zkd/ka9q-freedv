cmake_minimum_required(VERSION 3.16)
project(ka9q-freedv VERSION 0.1.0 LANGUAGES C)

include(GNUInstallDirs)
find_package(rade 2.5 CONFIG REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(DEPS REQUIRED IMPORTED_TARGET libevent_extra libevent_core samplerate sndfile)

add_executable(ka9q-freedv src/main.c src/decoder.c src/rtp.c src/service.c)
target_compile_features(ka9q-freedv PRIVATE c_std_11)
target_compile_options(ka9q-freedv PRIVATE -Wall -Wextra -Wpedantic -Wformat=2)
target_compile_definitions(ka9q-freedv PRIVATE
    DEFAULT_WEB_DIR="${CMAKE_INSTALL_FULL_DATADIR}/ka9q-freedv")
target_link_libraries(ka9q-freedv PRIVATE rade::rade PkgConfig::DEPS m)

install(TARGETS ka9q-freedv RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(DIRECTORY web/ DESTINATION ${CMAKE_INSTALL_DATADIR}/ka9q-freedv)
