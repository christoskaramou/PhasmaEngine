cmake_minimum_required(VERSION 3.22)
project(PhasmaMCP CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

message(STATUS "PhasmaMCP = ${CMAKE_CURRENT_SOURCE_DIR}")

# Engine-agnostic MCP server library:
#   - Tool model (Tool.h)        : CallToolResult, Context, ToolDefinition (JSON Schema in/out)
#   - Protocol core (Server)     : transport-agnostic JSON-RPC dispatch (initialize / tools/list / tools/call / ping)
#   - HTTP transport             : httplib-backed, MCP-Protocol-Version header, loopback OAuth shim
#   - Utils.h                    : JSON helpers, Base64, UTF-8 sanitize, RGBA->PNG, path safety

set(PMCP_SOURCES
    "${CMAKE_CURRENT_SOURCE_DIR}/src/Server.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/HttpTransport.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/src/PngWrite.cpp"
)

add_library(PhasmaMCP STATIC ${PMCP_SOURCES})

target_include_directories(PhasmaMCP
    PUBLIC  "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/third_party"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

find_package(Threads REQUIRED)
target_link_libraries(PhasmaMCP PUBLIC Threads::Threads)

if(WIN32)
    target_link_libraries(PhasmaMCP PRIVATE ws2_32)
    target_compile_definitions(PhasmaMCP PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
