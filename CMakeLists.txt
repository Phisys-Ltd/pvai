cmake_minimum_required(VERSION 3.21)

project(pvai
    VERSION 0.9.5
    DESCRIPTION "pvai: Claude Code and Codex sessions reachable by voice from the PhiVoice AI app"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
include(GNUInstallDirs)

find_package(nlohmann_json REQUIRED)
find_package(OpenSSL 3 REQUIRED)

# The daemon's code as one library: a change recompiles its file only, and
# the programs and tests link it instead of compiling their own copies.
# The version is generated into its own file: a release recompiles that one.
configure_file(src/version.cpp.in ${CMAKE_CURRENT_BINARY_DIR}/version.cpp @ONLY)

# The agent skill is embedded: skill_data.cpp is regenerated when SKILL.md changes.
add_custom_command(
    OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/skill_data.cpp
    COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/skills/pvai/SKILL.md
            -DOUT=${CMAKE_CURRENT_BINARY_DIR}/skill_data.cpp -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_skill.cmake
    DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/skills/pvai/SKILL.md ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_skill.cmake
    VERBATIM)

add_library(pvai_core STATIC
    ${CMAKE_CURRENT_BINARY_DIR}/version.cpp
    ${CMAKE_CURRENT_BINARY_DIR}/skill_data.cpp
    src/skill.cpp
    src/codex.cpp
    src/common.cpp
    src/claude.cpp
    src/codex_backend.cpp
    src/kimi_backend.cpp
    src/rpc_backend.cpp
    src/daemon.cpp
    src/session.cpp
    src/run.cpp
    src/screen.cpp
    src/setup.cpp
    src/service.cpp
    src/hook.cpp
    src/mdns.cpp
    src/inbox.cpp
    src/pairing.cpp
    src/share.cpp
    src/tls.cpp
    src/transcript.cpp
    src/text.cpp
    src/files.cpp
    src/sys_win.cpp
    src/process_win.cpp
    src/console_win.cpp
    third_party/qrcodegen/qrcodegen.cpp
)
target_include_directories(pvai_core PUBLIC src PRIVATE third_party/qrcodegen)
target_compile_options(pvai_core PRIVATE -Wall -Wextra)
target_link_libraries(pvai_core PUBLIC nlohmann_json::nlohmann_json OpenSSL::SSL OpenSSL::Crypto)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    target_link_libraries(pvai_core PUBLIC util)
endif()
if(WIN32)
    # Windows 10 1809 or later: ConPTY and AF_UNIX sockets. Paths, the
    # environment and console text are UTF-8 inside pvai (sys.h).
    target_compile_definitions(pvai_core PUBLIC _WIN32_WINNT=0x0A00 WINVER=0x0A00 UNICODE _UNICODE
                                                WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(pvai_core PUBLIC ws2_32 iphlpapi bcrypt advapi32 userenv shell32 ole32)
endif()

add_executable(pvai src/main.cpp)
target_include_directories(pvai PRIVATE third_party/qrcodegen)
target_compile_options(pvai PRIVATE -Wall -Wextra)
target_link_libraries(pvai PRIVATE pvai_core)
if(WIN32)
    # The manifest makes the narrow APIs UTF-8 (src/windows/pvai.manifest).
    enable_language(RC)
    target_sources(pvai PRIVATE src/windows/pvai.rc)
endif()

install(TARGETS pvai RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

# Tests: direct access against a real daemon (ctest). Off in the package.
# On Windows off by default until the tests are ported (docs/WINDOWS-PORT.md).
if(WIN32)
    option(BUILD_TESTING "Build the tests" OFF)
endif()
include(CTest)
if(BUILD_TESTING)
    function(pvai_test name source)
        add_executable(${name} ${source})
        target_include_directories(${name} PRIVATE src)
        target_link_libraries(${name} PRIVATE pvai_core)
    endfunction()
    pvai_test(pvai-direct-test tests/direct_test.cpp)
    add_test(NAME direct-access COMMAND pvai-direct-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-agent-test tests/agent_test.cpp)
    add_test(NAME agent-messages COMMAND pvai-agent-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-peers-test tests/peers_test.cpp)
    add_test(NAME peers COMMAND pvai-peers-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-session-test tests/session_test.cpp)
    add_test(NAME sessions COMMAND pvai-session-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-upload-test tests/upload_test.cpp)
    add_test(NAME upload COMMAND pvai-upload-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-appsocket-test tests/appsocket_test.cpp)
    add_test(NAME app-socket COMMAND pvai-appsocket-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-fetch-test tests/fetch_test.cpp)
    add_test(NAME fetch COMMAND pvai-fetch-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-share-test tests/share_test.cpp)
    add_test(NAME share COMMAND pvai-share-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-screen-test tests/screen_test.cpp)
    add_test(NAME screen COMMAND pvai-screen-test)
    pvai_test(pvai-skill-test tests/skill_test.cpp)
    add_test(NAME skill COMMAND pvai-skill-test)
    pvai_test(pvai-mdns-test tests/mdns_test.cpp)
    add_test(NAME mdns COMMAND pvai-mdns-test)
    pvai_test(pvai-service-test tests/service_test.cpp)
    add_test(NAME service-plist COMMAND pvai-service-test)
    pvai_test(pvai-common-test tests/common_test.cpp)
    add_test(NAME common COMMAND pvai-common-test $<TARGET_FILE:pvai>)
    pvai_test(pvai-transcript-test tests/transcript_test.cpp)
    add_test(NAME transcript COMMAND pvai-transcript-test)
endif()

# libFuzzer on what a client may send before login (clang only):
#   cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DPVAI_FUZZ=ON && cmake --build build-fuzz --target fuzz-pair
option(PVAI_FUZZ "build the libFuzzer targets" OFF)
if(PVAI_FUZZ)
    add_executable(fuzz-pair tests/fuzz_pair.cpp src/common.cpp src/pairing.cpp src/text.cpp src/files.cpp ${CMAKE_CURRENT_BINARY_DIR}/version.cpp)
    target_include_directories(fuzz-pair PRIVATE src)
    target_compile_options(fuzz-pair PRIVATE -fsanitize=fuzzer,address,undefined -g)
    target_link_options(fuzz-pair PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_libraries(fuzz-pair PRIVATE nlohmann_json::nlohmann_json)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(fuzz-pair PRIVATE util)
    endif()
endif()
