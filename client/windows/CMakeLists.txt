cmake_minimum_required(VERSION 3.24)

project(fluent_display_windows_client LANGUAGES CXX)

if(NOT WIN32)
  message(FATAL_ERROR "Fluent Display is een Windows-client; deze build vereist Windows.")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Gedeelde, platformonafhankelijk te testen kern: logging, JSON, control-framing,
# RTP-statistieken, H.264/HEVC-depacketizers, begrensde queue en controlclient.
add_library(fluent_core STATIC
  src/common.cpp
  src/protocol.cpp
  src/rtp.cpp
)

target_include_directories(fluent_core PUBLIC src)
target_compile_definitions(fluent_core PUBLIC
  UNICODE
  _UNICODE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  _CRT_SECURE_NO_WARNINGS
)
target_compile_options(fluent_core PRIVATE
  /W4
  /permissive-
  /utf-8
)
target_link_libraries(fluent_core PUBLIC
  ws2_32
  iphlpapi
  advapi32
  user32
)

# Echte Windows-client: Win32 GUI-subsysteem (geen consolevenster).
add_executable(fluent-display WIN32
  src/main.cpp
  src/app.cpp
  src/discovery.cpp
  src/media.cpp
  app.rc
)

target_compile_definitions(fluent-display PRIVATE
  UNICODE
  _UNICODE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  _CRT_SECURE_NO_WARNINGS
)
target_compile_options(fluent-display PRIVATE
  /W4
  /permissive-
  /utf-8
)
target_link_libraries(fluent-display PRIVATE
  fluent_core
  d3d11
  dxgi
  dxguid
  mfplat
  mf
  mfuuid
  ole32
  uuid
  shell32
  user32
  gdi32
  advapi32
  winmm
  dnsapi
  avrt
  d2d1
  dwrite
)
set_target_properties(fluent-display PROPERTIES
  OUTPUT_NAME "fluent-display"
  VS_DEBUGGER_WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}"
)

# Unit tests (console-target): control-framing/JSON en RTP-depacketizers.
add_executable(fluent-display-tests
  tests/test_main.cpp
)
target_compile_definitions(fluent-display-tests PRIVATE
  UNICODE
  _UNICODE
  NOMINMAX
  WIN32_LEAN_AND_MEAN
  _CRT_SECURE_NO_WARNINGS
)
target_compile_options(fluent-display-tests PRIVATE
  /W4
  /permissive-
  /utf-8
)
target_link_libraries(fluent-display-tests PRIVATE
  fluent_core
)

enable_testing()
add_test(NAME fluent-display-unit-tests COMMAND fluent-display-tests)
