cmake_minimum_required(VERSION 3.15)
project(TallyOverlay C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# sqlite3.c / sqlite3.h (the SQLite amalgamation) must sit next to this file.
# NOTE: shell.c is the sqlite command-line tool and must NOT be compiled here.
if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/sqlite3.c")
  message(FATAL_ERROR "sqlite3.c not found. Copy sqlite3.c and sqlite3.h next to CMakeLists.txt.")
endif()

enable_language(RC)

add_executable(TallyOverlay WIN32 main.cpp sqlite3.c app.rc)
target_include_directories(TallyOverlay PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(TallyOverlay PRIVATE UNICODE _UNICODE SQLITE_THREADSAFE=0 SQLITE_OMIT_LOAD_EXTENSION=1)

if(MSVC)
  target_compile_options(TallyOverlay PRIVATE /utf-8 /W3)
  set_source_files_properties(sqlite3.c PROPERTIES COMPILE_OPTIONS "/w")
  target_link_options(TallyOverlay PRIVATE /MANIFEST:NO)       # the manifest comes from app.rc
  target_link_libraries(TallyOverlay PRIVATE comctl32 shell32 gdi32 user32)
else()
  # MinGW / GCC
  set_source_files_properties(sqlite3.c PROPERTIES COMPILE_OPTIONS "-w")
  target_link_options(TallyOverlay PRIVATE -municode -static -static-libgcc -static-libstdc++)
  target_link_libraries(TallyOverlay PRIVATE comctl32 shell32 gdi32 user32)
endif()
