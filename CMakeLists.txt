# SC4MCP.dll - alternative to SC4MCP.sln. Build with Visual Studio 2022, 32-bit (SimCity 4 is a 32-bit game):
#   cmake -S . -B build -A Win32
#   cmake --build build --config Release
cmake_minimum_required(VERSION 3.22)
project(SC4MCP LANGUAGES C CXX)

if(NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
  message(FATAL_ERROR "SimCity 4 is 32-bit: configure with -A Win32")
endif()

set(CMAKE_CONFIGURATION_TYPES Release CACHE STRING "" FORCE)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(GZCOM ${CMAKE_SOURCE_DIR}/vendor/gzcom-dll/gzcom-dll)
set(QJS ${CMAKE_SOURCE_DIR}/vendor/quickjs-ng)

set(SC4MCP_SOURCES
  src/CodeMode.cpp
  src/HttpServer.cpp
  src/MainThreadQueue.cpp
  src/McpDllDirector.cpp
  src/McpLog.cpp
  src/McpServer.cpp
  src/TickService.cpp
  src/Tools.cpp
  src/ToolsCommon.cpp
  src/ToolsCommands.cpp
  src/ToolsControl.cpp
  src/ToolsDiagnose.cpp
  src/ToolsExtra.cpp
  src/ToolsMore.cpp
  src/Events.cpp
  src/ToolsRead.cpp
  src/ToolsRegion.cpp
)
set(GZCOM_SOURCES
  ${GZCOM}/src/cRZBaseString.cpp
  ${GZCOM}/src/cRZCellMap.cpp
  ${GZCOM}/src/StringResourceManager.cpp
  ${GZCOM}/src/cRZCOMDllDirector.cpp
  ${GZCOM}/src/SC4String.cpp
  ${GZCOM}/src/STLPORTCharString.cpp
)
# QuickJS-ng (code mode). Built here, not with its own CMakeLists, so that it gets the same static runtime.
set(QJS_SOURCES ${QJS}/dtoa.c ${QJS}/libregexp.c ${QJS}/libunicode.c ${QJS}/quickjs.c)
add_library(SC4MCP SHARED ${SC4MCP_SOURCES} ${GZCOM_SOURCES} ${QJS_SOURCES})
target_include_directories(SC4MCP PRIVATE src)
# Third-party headers (gzcom-dll submodule, nlohmann/json) are external: with MSVC, CMake 3.22+ passes them with
# /external:I, and /external:W0 silences their warnings, so /W4 reports only SC4MCP's own code.
target_include_directories(SC4MCP SYSTEM PRIVATE vendor/nlohmann ${GZCOM}/include ${QJS})
target_link_libraries(SC4MCP PRIVATE ws2_32 version)
target_compile_definitions(SC4MCP PRIVATE WIN32 _WINDOWS _USRDLL NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)
target_compile_options(SC4MCP PRIVATE $<$<COMPILE_LANGUAGE:CXX>:/permissive-> /utf-8 /external:W0)
# All warnings for SC4MCP's own code; none for the gzcom-dll submodule, which is not changed here.
set_source_files_properties(${SC4MCP_SOURCES} PROPERTIES COMPILE_OPTIONS $<$<CXX_COMPILER_ID:MSVC>:/W4>)
set_source_files_properties(${GZCOM_SOURCES} PROPERTIES COMPILE_OPTIONS $<$<CXX_COMPILER_ID:MSVC>:/W0>)
set_source_files_properties(${QJS_SOURCES} PROPERTIES COMPILE_OPTIONS "/W0;/experimental:c11atomics" COMPILE_DEFINITIONS "_GNU_SOURCE;_WIN32_WINNT=0x0601")
# Static runtime: players do not need to install the Visual C++ redistributable.
set_property(TARGET SC4MCP PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
