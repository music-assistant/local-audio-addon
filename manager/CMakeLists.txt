cmake_minimum_required(VERSION 3.20)
project(local_audio_manager VERSION 0.1.0 LANGUAGES CXX)
option(LOCAL_AUDIO_BUILD_TESTS "Build manager tests" OFF)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
add_compile_options(-Wall -Wextra)

find_package(Boost CONFIG REQUIRED)
find_package(Threads REQUIRED)
find_package(OpenSSL REQUIRED COMPONENTS Crypto)
find_package(PkgConfig REQUIRED)
pkg_check_modules(PULSE REQUIRED IMPORTED_TARGET libpulse)
pkg_check_modules(MQTT REQUIRED IMPORTED_TARGET libmosquitto)
pkg_check_modules(RELAYS REQUIRED IMPORTED_TARGET libftdi1 libusb-1.0 hidapi-hidraw libcurl)
find_package(nlohmann_json REQUIRED)
find_package(yaml-cpp REQUIRED)
find_package(ZLIB REQUIRED)
find_program(GZIP gzip REQUIRED)

set(LOCAL_AUDIO_WEB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/web-placeholder" CACHE PATH "Static web UI directory to embed")
file(GLOB_RECURSE assets CONFIGURE_DEPENDS "${LOCAL_AUDIO_WEB_DIR}/*")
file(CONFIGURE OUTPUT asset-list.txt CONTENT "${assets}")
add_custom_command(OUTPUT assets.inc
    COMMAND ${CMAKE_COMMAND} -DWEB=${LOCAL_AUDIO_WEB_DIR} -DGZIP=${GZIP} -P ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
    DEPENDS ${assets} asset-list.txt embed.cmake VERBATIM)
add_library(manager STATIC src/config_paths.cpp src/atomic_yaml.cpp src/log_store.cpp
    src/embedded_assets.cpp assets.inc src/http_server.cpp src/web_auth.cpp src/control_socket.cpp
    src/process_supervisor.cpp src/audio_backend.cpp src/audio_pulse.cpp
    src/alsa_capabilities.cpp src/device_store.cpp src/audio_api.cpp
    src/custom_sinks.cpp src/default_pa_parser.cpp src/instances.cpp src/advanced.cpp
    src/trigger_events.cpp src/settings.cpp src/diagnostics.cpp src/hid_buttons.cpp src/mqtt_bridge.cpp
    src/triggers/board.cpp src/triggers/hardware.cpp src/triggers/engine.cpp)
target_include_directories(manager PUBLIC src PRIVATE ${CMAKE_CURRENT_BINARY_DIR})
target_compile_definitions(manager PRIVATE MANAGER_VERSION="${PROJECT_VERSION}")
target_link_libraries(manager PUBLIC Boost::headers Threads::Threads OpenSSL::Crypto
    nlohmann_json::nlohmann_json yaml-cpp::yaml-cpp PkgConfig::PULSE PkgConfig::RELAYS PkgConfig::MQTT)
add_executable(local-audio-manager src/main.cpp)
target_link_libraries(local-audio-manager PRIVATE manager)
install(TARGETS local-audio-manager DESTINATION bin)

if(LOCAL_AUDIO_BUILD_TESTS)
    enable_testing()
    find_package(Catch2 3 REQUIRED)
    add_executable(manager-tests tests/core.cpp tests/http.cpp tests/supervision.cpp tests/audio.cpp
        tests/sinks.cpp tests/triggers.cpp tests/hardware.cpp tests/hid.cpp tests/mqtt.cpp)
    add_dependencies(manager-tests local-audio-manager)
    target_link_libraries(manager-tests PRIVATE manager Catch2::Catch2WithMain ZLIB::ZLIB)
    add_test(NAME manager-tests COMMAND manager-tests)
    # One process runs the whole suite, including real backoff and hotplug timers.
    set_tests_properties(manager-tests PROPERTIES TIMEOUT 60)
endif()
