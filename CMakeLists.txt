cmake_minimum_required(VERSION 3.21)

# A pre-release suffix (say "-alpha.1"), empty for a release: project(VERSION) takes
# digits only. kVersion, `pvai --version` and the tag v<version> carry both.
set(PVAI_VERSION_SUFFIX "")

project(pvai
    VERSION 0.16.1
    DESCRIPTION "pvai: Claude Code and Codex sessions reachable by voice from the PhiVoice AI app"
    LANGUAGES CXX
)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
include(GNUInstallDirs)

find_package(nlohmann_json REQUIRED)
find_package(OpenSSL 3 REQUIRED)

# Hardening, for what the compiler or the distribution does not switch on by
# itself (the deb and rpm builds get most of it from their own flags). Each flag
# is checked, so that a compiler only gets what it knows.
if(CMAKE_BUILD_TYPE MATCHES "^(Release|RelWithDebInfo)$")
    set(PVAI_HARDENING_DEFAULT ON)
else()
    set(PVAI_HARDENING_DEFAULT OFF)
endif()
option(PVAI_HARDENING "Build with hardening flags" ${PVAI_HARDENING_DEFAULT})

# OpenSSL's error macros put __FILE__ into the program: without the folder it
# was built in, which may hold the builder's name.
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options("-fmacro-prefix-map=${CMAKE_SOURCE_DIR}/=")
endif()
if(PVAI_HARDENING)
    include(CheckCXXCompilerFlag)
    include(CheckCXXSourceCompiles)
    include(CheckLinkerFlag)
    include(CheckPIESupported)
    string(TOUPPER "${CMAKE_BUILD_TYPE}" PVAI_CONFIG)
    set(PVAI_GIVEN_FLAGS "${CMAKE_CXX_FLAGS} ${CMAKE_CXX_FLAGS_${PVAI_CONFIG}}")

    # Windows executables are relocatable without it (the linker's ASLR).
    if(CMAKE_EXE_LINKER_FLAGS MATCHES "(^| )-static")
        # A static link names its kind itself (-static-pie, scripts/linux-static.sh):
        # CMake's -pie after it would make the program dynamic again.
        if(NOT WIN32)
            add_compile_options(-fPIE)
        endif()
    elseif(NOT WIN32)
        check_pie_supported(LANGUAGES CXX)
        if(CMAKE_CXX_LINK_PIE_SUPPORTED)
            set(CMAKE_POSITION_INDEPENDENT_CODE ON)
        endif()
    endif()

    if(NOT PVAI_GIVEN_FLAGS MATCHES "-fstack-protector")
        # On the link line too: MinGW takes its libssp from there.
        set(CMAKE_REQUIRED_LINK_OPTIONS -fstack-protector-strong)
        check_cxx_compiler_flag(-fstack-protector-strong PVAI_HAS_STACK_PROTECTOR)
        unset(CMAKE_REQUIRED_LINK_OPTIONS)
        if(PVAI_HAS_STACK_PROTECTOR)
            add_compile_options(-fstack-protector-strong)
            add_link_options(-fstack-protector-strong)
        endif()
    endif()

    add_compile_definitions(_GLIBCXX_ASSERTIONS) # libstdc++ only

    # Only with optimisation, and not over a level given or built into the compiler.
    # Not on MinGW (not tried there).
    if(NOT MINGW AND NOT PVAI_GIVEN_FLAGS MATCHES "_FORTIFY_SOURCE")
        set(CMAKE_REQUIRED_FLAGS -O2)
        check_cxx_source_compiles("
            #ifdef _FORTIFY_SOURCE
            #error given
            #endif
            int main() { return 0; }" PVAI_NEEDS_FORTIFY)
        unset(CMAKE_REQUIRED_FLAGS)
        if(PVAI_NEEDS_FORTIFY)
            add_compile_definitions($<$<CONFIG:Release,RelWithDebInfo,MinSizeRel>:_FORTIFY_SOURCE=2>)
        endif()
    endif()

    if(NOT APPLE AND NOT WIN32) # ELF: read-only relocations, bound at start; no executable stack
        check_linker_flag(CXX "LINKER:-z,relro,-z,now" PVAI_HAS_RELRO_NOW)
        if(PVAI_HAS_RELRO_NOW)
            add_link_options("LINKER:-z,relro,-z,now")
        endif()
        check_linker_flag(CXX "LINKER:-z,noexecstack" PVAI_HAS_NOEXECSTACK)
        if(PVAI_HAS_NOEXECSTACK)
            add_link_options("LINKER:-z,noexecstack")
        endif()
    endif()
endif()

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
    src/confirm.cpp
    src/claude.cpp
    src/codex_backend.cpp
    src/kimi_backend.cpp
    src/demo_agent.cpp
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
    src/inbox_trust.cpp
    src/pairing.cpp
    src/share.cpp
    src/tls.cpp
    src/transcript.cpp
    src/text.cpp
    src/procctl.cpp
    src/restore.cpp
    src/report.cpp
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
if(APPLE) # the pairing dialog (confirm.cpp)
    target_link_libraries(pvai_core PUBLIC "-framework CoreFoundation")
endif()
if(WIN32)
    # Windows 10 1809 or later: ConPTY and AF_UNIX sockets. Paths, the
    # environment and console text are UTF-8 inside pvai (sys.h).
    target_compile_definitions(pvai_core PUBLIC _WIN32_WINNT=0x0A00 WINVER=0x0A00 UNICODE _UNICODE
                                                WIN32_LEAN_AND_MEAN NOMINMAX)
    target_link_libraries(pvai_core PUBLIC ws2_32 iphlpapi bcrypt advapi32 userenv shell32 ole32 wtsapi32)
    # `stop` with `force` on Windows (procctl.cpp is the POSIX one).
    target_sources(pvai_core PRIVATE src/procctl_win.cpp)
endif()

# Windows packages (scripts/windows-msi.sh): every program linked statically,
# the GCC runtime and winpthread included, so pvai.exe and pvaiw.exe need no
# DLL beside them. OpenSSL then comes as static libraries too
# (OPENSSL_USE_STATIC_LIBS), which want crypt32 for the Windows certificate store.
option(PVAI_STATIC "Windows: link the programs statically (no MinGW DLLs)" OFF)
if(WIN32 AND PVAI_STATIC)
    add_link_options(-static)
    target_link_libraries(pvai_core PUBLIC crypt32)
endif()

add_executable(pvai src/main.cpp)
target_include_directories(pvai PRIVATE third_party/qrcodegen)
target_compile_options(pvai PRIVATE -Wall -Wextra)
target_link_libraries(pvai PRIVATE pvai_core)
if(WIN32)
    # The manifest makes the narrow APIs UTF-8 (src/windows/pvai.manifest).
    enable_language(RC)
    target_sources(pvai PRIVATE src/windows/pvai.rc)
    # pvaiw.exe: the same program without a console window, for the logon
    # task (pvai install-service); it writes the daemon log itself.
    add_executable(pvaiw WIN32 src/main.cpp src/windows/pvai.rc)
    target_include_directories(pvaiw PRIVATE third_party/qrcodegen)
    target_compile_options(pvaiw PRIVATE -Wall -Wextra)
    target_link_libraries(pvaiw PRIVATE pvai_core) # MinGW calls main() in a GUI program too
endif()

install(TARGETS pvai RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES THIRD-PARTY-NOTICES DESTINATION ${CMAKE_INSTALL_DOCDIR})

# Tests: direct access against a real daemon (ctest). Off in the package.
# On Windows off by default until the tests are ported (docs/WINDOWS-PORT.md).
if(WIN32)
    option(BUILD_TESTING "Build the tests" OFF)
endif()
include(CTest)
if(BUILD_TESTING)
    # The test programs ported to Windows so far; the session tests are built on
    # POSIX only (its fake agents are sh scripts; docs/WINDOWS-PORT.md, phase 7).
    # On Windows the tests run their commands in a POSIX sh (MSYS2 or Git).
    set(PVAI_WINDOWS_TESTS pvai-direct-test pvai-agent-test pvai-peers-test pvai-upload-test
                           pvai-appsocket-test pvai-fetch-test pvai-share-test pvai-screen-test
                           pvai-skill-test pvai-mdns-test pvai-service-test pvai-common-test
                           pvai-transcript-test pvai-trust-test pvai-report-test)
    # A test program and its ctest entry: pvai_test(TARGET SOURCE NAME [ARGS...]).
    function(pvai_test name source test)
        if(WIN32 AND NOT name IN_LIST PVAI_WINDOWS_TESTS)
            return()
        endif()
        add_executable(${name} ${source})
        target_include_directories(${name} PRIVATE src)
        target_link_libraries(${name} PRIVATE pvai_core)
        add_test(NAME ${test} COMMAND ${name} ${ARGN})
        # A test that hangs ends here. Far above the slowest runs (about 40 s,
        # the session tests 2 min side by side), for slow or loaded machines.
        set_tests_properties(${test} PROPERTIES TIMEOUT 300)
    endfunction()
    pvai_test(pvai-direct-test tests/direct_test.cpp direct-access $<TARGET_FILE:pvai>)
    pvai_test(pvai-agent-test tests/agent_test.cpp agent-messages $<TARGET_FILE:pvai>)
    pvai_test(pvai-peers-test tests/peers_test.cpp peers $<TARGET_FILE:pvai>)
    # The session tests: one program per topic (tests/session_<topic>_test.cpp, the shared pieces in
    # tests/session_support.h). Each has its own fake HOME, runtime directory, daemon and port, so
    # `ctest -j` runs them side by side; `ctest -L session-<topic>` runs one, `ctest -L session` all.
    function(pvai_session_test topic)
        pvai_test(pvai-session-${topic}-test tests/session_${topic}_test.cpp session-${topic} $<TARGET_FILE:pvai>)
        if(TARGET pvai-session-${topic}-test)
            set_tests_properties(session-${topic} PROPERTIES LABELS "session;session-${topic}" TIMEOUT 900)
        endif()
    endfunction()
    foreach(topic kimi codex terminal undelivered typing stuck turns auth conversations screen)
        pvai_session_test(${topic})
    endforeach()
    # These two need python3 and are skipped without it.
    if(TARGET pvai-session-typing-test AND TARGET pvai-session-stuck-test)
        set_tests_properties(session-typing session-stuck PROPERTIES SKIP_RETURN_CODE 77)
    endif()
    pvai_test(pvai-trust-test tests/trust_test.cpp inbox-trust $<TARGET_FILE:pvai>)
    if(WIN32 AND TARGET pvai-trust-test)
        # FOLDERID_* (claudeConfigFile in the fake claude.exe) live in uuid, oleaut32 is its dependency.
        target_link_libraries(pvai-trust-test PRIVATE uuid oleaut32)
    endif()
    pvai_test(pvai-upload-test tests/upload_test.cpp upload $<TARGET_FILE:pvai>)
    pvai_test(pvai-appsocket-test tests/appsocket_test.cpp app-socket $<TARGET_FILE:pvai>)
    pvai_test(pvai-fetch-test tests/fetch_test.cpp fetch $<TARGET_FILE:pvai>)
    pvai_test(pvai-share-test tests/share_test.cpp share $<TARGET_FILE:pvai>)
    pvai_test(pvai-screen-test tests/screen_test.cpp screen)
    pvai_test(pvai-skill-test tests/skill_test.cpp skill)
    pvai_test(pvai-mdns-test tests/mdns_test.cpp mdns)
    pvai_test(pvai-service-test tests/service_test.cpp service-plist)
    pvai_test(pvai-common-test tests/common_test.cpp common $<TARGET_FILE:pvai>)
    pvai_test(pvai-transcript-test tests/transcript_test.cpp transcript)
    pvai_test(pvai-report-test tests/report_test.cpp report $<TARGET_FILE:pvai>)
    pvai_test(pvai-state-test tests/state_test.cpp state-files $<TARGET_FILE:pvai>)
    pvai_test(pvai-restore-test tests/restore_test.cpp restore $<TARGET_FILE:pvai>)
    if(NOT WIN32)
        pvai_test(pvai-leak-test tests/leak_test.cpp leak $<TARGET_FILE:pvai>)
        pvai_test(pvai-setup-test tests/setup_test.cpp install-progress)
    endif()
    if(WIN32)
        # procctl_win.cpp and `stop` with `force` against a daemon of its own
        # (the force-stop cases of session-terminal need fork and /bin/sh).
        list(APPEND PVAI_WINDOWS_TESTS pvai-procctl-test)
        pvai_test(pvai-procctl-test tests/procctl_win_test.cpp procctl-win $<TARGET_FILE:pvai>)
        # The terminal a restore opens and batch files: hostile names arrive verbatim.
        list(APPEND PVAI_WINDOWS_TESTS pvai-restore-win-test)
        pvai_test(pvai-restore-win-test tests/restore_win_test.cpp restore-win)
        # The PowerShell install script; UTF-8 as in pvai.exe (the manifest).
        list(APPEND PVAI_WINDOWS_TESTS pvai-setup-test)
        pvai_test(pvai-setup-test tests/setup_test.cpp install-progress)
        target_sources(pvai-setup-test PRIVATE src/windows/pvai.rc)
    endif()
endif()

# libFuzzer on what comes from outside (clang only):
#   cmake -B build-fuzz -DCMAKE_CXX_COMPILER=clang++ -DPVAI_FUZZ=ON && cmake --build build-fuzz --target fuzz-pair
# fuzz-pair: a client before login; fuzz-peer-line: a peer's line before its handler;
# fuzz-transcript: Claude Code's transcripts.
option(PVAI_FUZZ "build the libFuzzer targets" OFF)
if(PVAI_FUZZ)
    # A target: pvai_fuzz(NAME SOURCE...), the product files it needs compiled with the sanitizers.
    function(pvai_fuzz name)
        add_executable(${name} ${ARGN} src/common.cpp src/text.cpp src/files.cpp ${CMAKE_CURRENT_BINARY_DIR}/version.cpp)
        target_include_directories(${name} PRIVATE src)
        target_compile_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined -g)
        target_link_options(${name} PRIVATE -fsanitize=fuzzer,address,undefined)
        target_link_libraries(${name} PRIVATE nlohmann_json::nlohmann_json)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_libraries(${name} PRIVATE util)
        endif()
    endfunction()
    pvai_fuzz(fuzz-pair tests/fuzz_pair.cpp src/pairing.cpp)
    pvai_fuzz(fuzz-transcript tests/fuzz_transcript.cpp src/transcript.cpp src/session.cpp) # session.cpp: the mic mark
    pvai_fuzz(fuzz-peer-line tests/fuzz_peer_line.cpp)
endif()
